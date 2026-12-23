#!/bin/sh
# Runs in Tahoe Recovery. A failed package/copy must never be treated as a staged installer.
set -eu
target=${1:?target volume}
package=${2:-/Volumes/Installer/InstallAssistant.pkg}
# Devices of the volumes with this name. diskutil can wrap names and sizes in invisible marks
# (U+2068, U+2069), which hid them from a plain match.
volume_devices() {
    diskutil list 2>/dev/null | LC_ALL=C awk -v name="$1" '
        { gsub(/\342\201[\250\251]/, ""); n = $0
          sub(/^ *[0-9]+: +/, "", n); sub(/^(APFS Volume|Apple_HFS) +/, "", n)
          if (n != $0 && sub(/ +[0-9.]+ [KMGT]?B +disk[0-9s]+ *$/, "", n) && n == name) print $NF }'
}
# startosinstall that refused the no-copy app can leave the installer disk unmounted, so the
# copy that follows found no package (issue #151, at 42 %): mount it again by its name.
if [ ! -f "$package" ] && [ "$package" = /Volumes/Installer/InstallAssistant.pkg ]; then
    dev=$(volume_devices Installer | head -n 1)
    if [ -n "$dev" ]; then diskutil mount "$dev" >/dev/null 2>&1 || true; fi
    # Still missing on 0.2.6 (#151): the disk can come back as "Installer 1", or startosinstall can
    # take the package's name away while the no-copy app's SharedSupport.dmg, a hard link to the
    # same bytes, stays. Any full-size copy of those bytes outside the target will do.
    for c in /Volumes/*/InstallAssistant.pkg /Volumes/*/Applications/Install\ macOS*.app/Contents/SharedSupport/SharedSupport.dmg; do
        [ -f "$c" ] || continue
        case "$c" in "$target"/*) continue;; esac
        [ "$(stat -f %z "$c")" -gt 10000000000 ] || continue
        echo "Installer package found again at $c"
        package=$c
        break
    done
fi
# The same refusal can unmount the target disk too (#259, at 69 %): mount it again by its name.
if [ ! -d "$target" ]; then
    volume_devices "${target##*/}" | while read -r dev; do
        diskutil mount "$dev" >/dev/null 2>&1 || true
        if [ -d "$target" ]; then echo "Target volume mounted again from $dev"; break; fi
    done
fi
if [ ! -d "$target" ]; then
    echo "Missing target volume: $target" >&2
    ls -d /Volumes/* >&2 2>/dev/null || true
    diskutil list 2>/dev/null | grep -E 'Installer|Apple_HFS|APFS Volume' >&2 || true
    exit 1
fi
if [ ! -f "$package" ]; then
    echo "Missing installer package: $package" >&2
    ls -d /Volumes/* >&2 2>/dev/null || true
    diskutil list 2>/dev/null | grep -E 'Installer|Apple_HFS|APFS Volume' >&2 || true
    exit 1
fi
size=$(stat -f %z "$package")
[ "$size" -gt 0 ] || exit 1
marker="$target/Applications/.wsm-install-assistant-incomplete"
app=
find_app() {
    app=
    for a in "$target"/Applications/Install\ macOS*.app; do
        if [ -x "$a/Contents/Resources/startosinstall" ]; then app=$a; fi
    done
}
complete() {
    [ -n "$app" ] && [ -f "$app/Contents/SharedSupport/SharedSupport.dmg" ] &&
        [ "$(stat -f %z "$app/Contents/SharedSupport/SharedSupport.dmg")" = "$size" ]
}
find_app
# Older builds can leave Apple's copy running after PackageKit has returned an
# error. Wait for that exact source/destination before inspecting or reusing it;
# never start a second writer or kill unrelated package work.
if [ -n "$app" ]; then
    legacy_copy="/bin/cp -fc $package ${target}Applications/${app##*/}/Contents/SharedSupport/SharedSupport.dmg"
    direct_copy="/bin/cp -fc $package $app/Contents/SharedSupport/SharedSupport.dmg"
    waited=0
    while ps -axww -o command= | grep -Fqx -e "$legacy_copy" -e "$direct_copy"; do
        [ "$waited" -lt 7200 ] || { echo 'The earlier installer copy is still running; its data is preserved' >&2; exit 1; }
        [ "$waited" -ne 0 ] || echo 'Waiting for the previous Apple installer copy; keeping its progress'
        sleep 5
        waited=$((waited+5))
    done
fi
if [ ! -e "$marker" ] && complete; then echo "$app" > /tmp/wsm-installer-app; echo 'Verified existing installer; reusing it'; exit 0; fi
# No-copy staging: the Install app goes on the installer disk itself and its SharedSupport.dmg
# is a hard link to the package (Apple's own postinstall links on one device; PackageKit runs it
# from a sandbox copy, so it copies instead and fails within seconds on the nearly full disk).
# The disk is attached snapshot=on: nothing reaches the image file. Any doubt: normal copy.
fast_stage() {
    src=${package%/*}
    [ -z "${WSM_STAGE_COPY:-}" ] && [ -n "$src" ] && [ "$src" != "$target" ] || return 1
    free=$(df -k "$src" | awk 'NR==2 {print $4}')
    [ -n "$free" ] && [ "$free" -lt 1048576 ] || return 1
    fa="$src/Applications"
    fl="${src}Applications"
    if [ -e "$fl" ] && [ ! -L "$fl" ]; then return 1; fi
    rm -rf "$fa" && mkdir -p "$fa" && ln -sfn "$fa" "$fl" || return 1
    CM_BUILD=CM_BUILD installer -pkg "$package" -target "$src" >/dev/null 2>&1 || true
    rm -f "$fl"
    fapp=
    for a in "$fa"/Install\ macOS*.app; do
        if [ -x "$a/Contents/Resources/startosinstall" ]; then fapp=$a; fi
    done
    fs="$fapp/Contents/SharedSupport"
    if [ -n "$fapp" ] && mkdir -p "$fs" && rm -f "$fs/SharedSupport.dmg" && ln "$package" "$fs/SharedSupport.dmg" &&
        [ "$(stat -f %i "$package")" = "$(stat -f %i "$fs/SharedSupport.dmg")" ]; then
        chmod -R 755 "$fapp"
        echo "$fapp" > /tmp/wsm-installer-app
        return 0
    fi
    rm -rf "$fa"
    return 1
}
if fast_stage; then echo 'Installer app staged on the installer disk; nothing copied'; exit 0; fi
rm -f /tmp/wsm-installer-app
mkdir -p "$target/Applications"
touch "$marker"
link="${target}Applications"
created=0
temporary=
cleanup() {
    [ -z "$temporary" ] || rm -f "$temporary"
    [ "$created" = 0 ] || rm -f "$link"
}
trap cleanup 0
trap 'exit 1' 1 2 15
if [ -e "$link" ] || [ -L "$link" ]; then
    [ -L "$link" ] && [ "$(readlink "$link")" = "$target/Applications" ] || {
        echo 'An existing installer support path cannot safely be replaced' >&2; exit 1;
    }
else
    ln -s "$target/Applications" "$link"
    created=1
fi
# Apple's postinstall uses cp -fc to place the package in SharedSupport. Copying
# directly from Recovery's other volume can exceed PackageKit's script deadline,
# which reports failure while its orphaned copy continues. Stage on the target
# APFS volume first, outside PackageKit, so postinstall can use a fast APFS clone.
local_package="$target/.wsm-InstallAssistant.pkg"
if [ ! -f "$local_package" ] || [ "$(stat -f %z "$local_package")" != "$size" ]; then
    temporary="$local_package.wsm-part"
    if complete; then
        # Preserve a completed copy from an earlier PackageKit timeout.
        cp -c "$app/Contents/SharedSupport/SharedSupport.dmg" "$temporary"
    else
        echo 'Preparing a local installer copy before running the Apple package'
        cp "$package" "$temporary"
    fi
    [ "$(stat -f %z "$temporary")" = "$size" ] || { echo 'Local installer copy is incomplete' >&2; exit 1; }
    mv -f "$temporary" "$local_package"
    temporary=
fi
CM_BUILD=CM_BUILD installer -pkg "$local_package" -target "$target"
find_app
[ -n "$app" ] || { echo 'The package did not create a usable Install macOS app' >&2; exit 1; }
if ! complete; then
    shared="$app/Contents/SharedSupport"
    mkdir -p "$shared"
    temporary="$shared/SharedSupport.dmg.wsm-part"
    cp "$package" "$temporary"
    [ "$(stat -f %z "$temporary")" = "$size" ] || { echo 'Installer copy is incomplete' >&2; exit 1; }
    mv -f "$temporary" "$shared/SharedSupport.dmg"
    temporary=
fi
chmod -R 755 "$app"
complete || { echo 'Staged installer verification failed' >&2; exit 1; }
rm -f "$marker"
rm -f "$local_package"
echo "$app" > /tmp/wsm-installer-app
echo 'Installer app and full SharedSupport image verified'
