#!/bin/bash
# Builds macOS 27 next to macOS 26 on the same disk, run as root inside WSM's macOS 26 runtime.
# It is WSM's script around Liberator's kit (nullmoth, PolyForm Noncommercial 1.0.0): the kit is
# downloaded here from its official release, checked against its published SHA-256 and used as
# it is. The host (wsmd, macos27_build.hpp) runs the steps in order, reboots where needed and reads
# the "WSM27-BUILD:" lines. Every step can be run again: a finished step reports OK and does
# nothing. Uses only the base system (curl, diskutil, plutil, pkgutil, hdiutil).
#
#   wsmg macos27 build <step>     (sudo bash wsm27-build.sh <step>)
#     space        enough free space for 27 in 26's APFS container (35 GB, Liberator's laydown)
#     prepare      format the empty work disk (WSMWork), mount OpenCore's partition
#     sip          relax SIP in 26's OpenCore config (Liberator needs it), says REBOOT if changed
#     fetch        download + check Liberator and its kit                       (background)
#     collections  build macOS 27's kernel collections (downloads the 27.2 KDK)  (background)
#     stage        stage 27's OpenCore config next to 26's (EFI/OC-27-staged)
#     laydown      put macOS 27 on its own volume group (downloads the IPSW)     (background)
#     install      install the kit's system part into 27                        (background)
#     fixconfig    the changes WSM's virtual GPU needs in the staged config
#     data         WSM user, SSH key, auto-login, Metal path and start-up helpers in 27
#     activate     make 27's OpenCore config the active one (26's is kept as EFI/OC-26)
#     status STEP  RUNNING / OK / FAIL for a background step, with the last log lines
#     log STEP     the step's whole log
#     ipsw         is the restore image from Windows' Downloads folder wanted? (exit 10: yes)
set -u
STEP=${1:-}; ARG=${2:-}
W=/Volumes/WSMWork
S=$W/wsm27            # state: <step>.log, <step>.exit
KIT=$W/kit/v3-kit
GG=$W/gg/nullmoth-golden-gate.sh
KC=$W/kc
KCWORK=$W/kcwork
LAY=$W/laydown
KDK=${WSM27_KDK:-$W/kdk27/KDK.pkg/Payload/System/Library/Extensions}
ESP=${WSM27_ESP:-/Volumes/OPENCORE}     # overrides: tests only
SYS27="/Volumes/macOS 27"
DATA27="/Volumes/macOS 27 - Data"
HERE=$(cd "$(dirname "$0")" && pwd)
# wsm-offline-setup.sh: next to this script (an older copy made by hand) or in the payload's provision folder.
OFFLINE=$HERE/wsm-offline-setup.sh; [ -f "$OFFLINE" ] || OFFLINE=$HERE/../provision/wsm-offline-setup.sh

# Liberator v3.0.0-beta.8 (tested with WSM 2026-12-08). Pinned: a newer kit has to be tested first.
REL=https://github.com/nullmoth/liberator/releases/download/v3.0.0-beta.8
ZIP=Liberator-Mac-0.8.0.zip
ZIP_SHA=eef056757a083b0414ccc760191db43ebfd8215dab2d5140c9f29b2e48ef7ddf
TGZ=nullmoth-v3-kit-3.0.0-beta.8.tar.gz
TGZ_SHA=1ed23f809342f9e12dc7b97962e69814a01265dd1a0b0eb9af52c269c3aee887
KDK_DMG=Kernel_Debug_Kit_27.2_build_26B123.dmg
KDK_SHA=c582c072188a15d8dbe0b878ab84563af8fb2baa25da2ea9565140de3df2228c
CSR_A03=AwoAAA==      # csr-active-config 0x00000A03, little-endian, base64

say() { echo "WSM27-BUILD: $*"; }
ok() { say "OK $STEP${1:+ $1}"; exit 0; }
die() { say "FAIL $STEP $*"; exit 1; }
sha() { shasum -a 256 "$1" 2>/dev/null | awk '{print $1}'; }

[ "$(id -u)" = 0 ] || die "needs root"

mount_esp() {
    # A step that runs right after a restart can beat macOS to the disk: keep trying for a while.
    local d n
    for n in $(seq 1 "${WSM27_ESP_TRIES:-45}"); do
        [ -d "$ESP/EFI" ] && break
        d=$(diskutil list | awk '/OPENCORE/ {print $NF; exit}')
        [ -n "$d" ] && diskutil mount "$d" >/dev/null 2>&1
        [ -d "$ESP/EFI" ] && break
        sleep 2
    done
    [ -d "$ESP/EFI/OC" ] || [ -d "$ESP/EFI" ]
}

# Background steps: run "$@" detached with a log, so a dropped SSH connection doesn't stop them;
# the host asks for "status <step>" until it reads OK or FAIL.
background() {
    mkdir -p "$S"
    if [ -f "$S/$STEP.exit" ] && [ "$(cat "$S/$STEP.exit")" = 0 ]; then ok "already done"; fi
    if [ -f "$S/$STEP.pid" ] && kill -0 "$(cat "$S/$STEP.pid")" 2>/dev/null; then say "RUNNING $STEP"; exit 0; fi
    rm -f "$S/$STEP.exit"
    # Fully detached from the SSH channel (or SSH would wait for it), and deaf to its hang-up.
    # The inner subshell keeps a step's "set -e" stop from skipping the line that saves its code (#222).
    ( trap '' HUP; cd /tmp; ( "$@" ) > "$S/$STEP.log" 2>&1; echo $? > "$S/$STEP.exit" ) > /dev/null 2>&1 < /dev/null &
    echo $! > "$S/$STEP.pid"
    disown 2>/dev/null || true
    say "STARTED $STEP"
    exit 0
}

# Kernel.Add index of a bundle in an OpenCore config, or nothing.
kext_index() {
    local i=0 bp
    while bp=$(plutil -extract "Kernel.Add.$i.BundlePath" raw -o - "$1" 2>/dev/null); do
        [ "$bp" = "$2" ] && { echo $i; return 0; }
        i=$((i + 1))
    done
    return 1
}

do_fetch() {
    set -e
    mkdir -p "$W/dl"; cd "$W/dl"
    for f in "$ZIP:$ZIP_SHA" "$TGZ:$TGZ_SHA"; do
        n=${f%%:*}; want=${f##*:}
        [ "$(sha "$n")" = "$want" ] && continue
        echo "downloading $n"
        curl -fL --retry 5 --retry-delay 10 -C - -o "$n" "$REL/$n" || curl -fL --retry 5 -o "$n" "$REL/$n"
        got=$(sha "$n"); [ "$got" = "$want" ] || { echo "SHA-256 mismatch for $n: $got"; rm -f "$n"; exit 3; }
    done
    if [ ! -x "$KIT/laydown/lay-down-27.sh" ]; then
        rm -rf "$W/kit"; mkdir -p "$W/kit"
        tar -xzf "$TGZ" -C "$W/kit"
        chown -R root:wheel "$W/kit"
    fi
    if [ ! -f "$GG" ]; then
        rm -rf "$W/gg" "$W/dl/zip"; mkdir -p "$W/gg"
        ditto -x -k "$ZIP" "$W/dl/zip"
        cp "$W/dl/zip/Liberator.app/Contents/Resources/nullmoth-golden-gate.sh" "$GG"
        chown root:wheel "$GG"; chmod 755 "$GG"
    fi
    [ -f "$KIT/system/install-system.sh" ] && [ -f "$GG" ]
}

do_collections() {
    set -e
    mkdir -p -m 700 "$KC" "$KCWORK"
    # Liberator refuses an output folder any of whose parents others can write: the work disk's root
    # comes out 775 on some PCs (#222). mkdir -m doesn't change folders a past run made.
    chown root:wheel "$W" 2>/dev/null || true
    chmod 755 "$W"
    chmod 700 "$KC" "$KCWORK"
    bash "$KIT/laydown/make-kernel-collections.sh" --out "$KC" --work "$KCWORK" --apply
    # The KDK it downloaded also has the three Apple graphics kexts 27's boot needs (fixconfig).
    dmg=$(ls "$KCWORK"/$KDK_DMG 2>/dev/null | head -1)
    [ -n "$dmg" ] || { echo "no KDK in $KCWORK"; exit 4; }
    got=$(sha "$dmg"); [ "$got" = "$KDK_SHA" ] || { echo "KDK SHA-256 mismatch: $got"; exit 3; }
    if [ ! -d "$KDK" ]; then
        out=$(hdiutil attach -readonly -nobrowse -noautoopen "$dmg")
        m=$(echo "$out" | tail -1 | awk -F'\t' '{print $NF}')
        rm -rf "$W/kdk27"
        pkgutil --expand-full "$m/KernelDebugKit.pkg" "$W/kdk27" >/dev/null
        hdiutil detach "$m" -quiet || true
    fi
    [ -d "$KDK/IOAcceleratorFamily2.kext" ]
}

# The restore image, downloaded here rather than by the kit: the kit asks Apple's server once and, when
# that one request gets no answer (a short network drop in the VM), stops with "Apple's server does not
# offer" it. This carries on from the bytes it has and only gives up after 30 minutes without any.
# The kit then finds the file and checks its SHA-256 before it uses it (and deletes a wrong one).
IPSW_NAME=UniversalMac_27.2_26B123_Restore.ipsw
IPSW_URL=https://updates.cdn-apple.com/2026FallFCS/c9671975-52db-4fb5-9af2-00217169ba8d/$IPSW_NAME
IPSW_SIZE=25595669503
fsize() { stat -f %z "$1" 2>/dev/null || echo 0; }
get_ipsw() {
    local f=$LAY/$IPSW_NAME given=$W/ipsw-from-windows/$IPSW_NAME have before code rc quiet=0 refused=0 last="no answer"
    ( umask 077; mkdir -p "$LAY" ) || return 1
    chmod 700 "$LAY"
    # One the user downloaded with a browser, which WSM copied from Windows' Downloads folder.
    if [ "$(fsize "$given")" = "$IPSW_SIZE" ] && [ "$(fsize "$f")" != "$IPSW_SIZE" ]; then
        mv -f "$given" "$f" && chown root:wheel "$f" && chmod 600 "$f" && echo "using the restore image from Windows"
    fi
    while have=$(fsize "$f"); [ "$have" -lt "$IPSW_SIZE" ]; do
        before=$have
        echo "downloading macOS 27: $((have / 1000000000)) of 25 GB"
        ( while sleep 30; do echo "downloading macOS 27: $(($(fsize "$f") / 1000000000)) of 25 GB"; done ) & local watch=$!
        code=$(curl -sS -f -L -C - --proto =https --proto-redir =https --connect-timeout 30 --speed-limit 1024 --speed-time 120 \
                    -o "$f" -w '%{http_code}' "$IPSW_URL" 2>"$S/ipsw.err"); rc=$?
        kill $watch 2>/dev/null; wait $watch 2>/dev/null
        [ "$(fsize "$f")" -ge "$IPSW_SIZE" ] && continue
        last="curl $rc: $(tail -1 "$S/ipsw.err" | cut -c1-120)"
        echo "the download paused ($last)"
        # Really gone or refused, not a dropped connection.
        case "$code" in 403|404|410) refused=$((refused + 1)); [ "$refused" -ge 5 ] && break;; esac
        if [ "$(fsize "$f")" -gt "$before" ]; then quiet=0; else quiet=$((quiet + 1)); fi
        [ "$quiet" -ge 30 ] && break
        sleep "${WSM27_RETRY:-60}"
    done
    [ "$(fsize "$f")" -ge "$IPSW_SIZE" ] && return 0
    echo "macOS 27 couldn't be downloaded from Apple ($last). Check the internet connection, VPN or DNS filter, or"
    echo "download $IPSW_URL with your browser into Windows' Downloads folder. Then choose Try again."
    return 1
}

do_laydown() {
    get_ipsw || exit 5
    bash "$KIT/laydown/lay-down-27.sh" --work "$LAY" --kernel-collections "$KC" --user wsm --enable-ssh --apply
}

do_install() {
    set -e
    diskutil enableOwnership "$SYS27" >/dev/null
    diskutil enableOwnership "$DATA27" >/dev/null
    bash "$KIT/system/install-system.sh" --payload "$KIT/system" --system "$SYS27" --data "$DATA27" --esp "$ESP" --apply
}

# Right after a restart SSH answers before macOS mounts the work disk, and a step found none of its
# files ("run collections first" after a pause). Wait for it, and mount it if macOS didn't.
# Checked by the mount, not the folder: an empty /Volumes/WSMWork left behind isn't the disk (#222).
work_mounted() { mount | grep -q " on $W ("; }
if ! work_mounted && diskutil info WSMWork >/dev/null 2>&1; then
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30; do
        work_mounted && break
        diskutil mount WSMWork >/dev/null 2>&1 || true
        sleep 2
    done
fi

# The laydown leaves macOS 27's volumes unmounted, and a restart does too: the later steps mount them.
case "$STEP" in
laydown|install|fixconfig|data|activate)
    for v in "macOS 27" "macOS 27 - Data"; do
        [ -d "/Volumes/$v" ] || diskutil mount "$v" >/dev/null 2>&1 || true
    done ;;
esac

case "$STEP" in
space)
    # WSM: checked before anything else (the host's preflight). Liberator's laydown adds 27's two
    # volumes to the APFS container 26 runs from and stops without 35 GB unallocated there
    # (NEED_CONTAINER_GB), but only after hours of fetch and collections. df's available space on
    # an APFS volume is its container's free space.
    free=$(df -Pk / | awk 'NR==2 {print int($4 / 1048576)}')
    [ "${free:-0}" -ge "${WSM27_NEED_GB:-35}" ] ||
        die "macOS 26's disk has ${free:-0} GB free; macOS 27 is put next to it and needs ${WSM27_NEED_GB:-35} GB there (45 or more is better). Free space in macOS or make its disk bigger first."
    ok "$free GB free"
    ;;
prepare)
    ver=$(sw_vers -productVersion)
    case "$ver" in 26.*) ;; *) die "run from macOS 26 (this is $ver)";; esac
    mount_esp || die "OpenCore's partition (OPENCORE) isn't there"
    if [ ! -d "$W" ]; then
        # The work disk: a whole disk of at least 100 GB with nothing on it. Never by number:
        # numbers shift when disks are added.
        disk=
        for d in $(diskutil list | awk '/^\/dev\/disk[0-9]+ \(.*physical\)/ {sub("/dev/","",$1); print $1}'); do
            bytes=$(diskutil info "$d" | awk -F'[(]' '/Disk Size/ {split($2,a," "); print a[1]; exit}')
            parts=$(diskutil list "$d" | awk 'NR>2 && $1 ~ /^[0-9]+:$/' | wc -l | tr -d ' ')
            [ "${bytes:-0}" -ge 100000000000 ] && [ "$parts" -le 1 ] || continue
            diskutil list "$d" | grep -qE "Apple_APFS|EFI EFI|Microsoft" && continue
            disk=$d
        done
        [ -n "$disk" ] || die "WSM's empty work disk wasn't found"
        diskutil eraseDisk APFS WSMWork GPT "$disk" >/dev/null || die "couldn't format the work disk $disk"
    fi
    [ -d "$W" ] || die "the work disk didn't mount"
    mkdir -p "$S"
    free=$(df -g "$W" | awk 'NR==2 {print $4}')
    [ "${free:-0}" -ge 60 ] || die "the work disk has only ${free} GB free"
    ok "work=$W"
    ;;
sip)
    mount_esp || die "OpenCore's partition isn't there"
    C=$ESP/EFI/OC/config.plist
    K=NVRAM.Add.7C436110-AB2A-4BBB-A880-FE41995C9F82.csr-active-config
    cur=$(plutil -extract "$K" raw -o - "$C" 2>/dev/null)
    if [ "$cur" = "$CSR_A03" ]; then
        # In effect once the running macOS started with it (NVRAM holds what OpenCore set).
        nvram csr-active-config 2>/dev/null | grep -q '%03%0a%00%00' && ok
        ok "REBOOT"
    fi
    [ -f "$ESP/EFI/OC/config.plist.wsm26-orig" ] || cp "$C" "$ESP/EFI/OC/config.plist.wsm26-orig"
    plutil -replace "$K" -data "$CSR_A03" "$C" || die "couldn't change csr-active-config"
    plutil -lint "$C" >/dev/null || { cp "$ESP/EFI/OC/config.plist.wsm26-orig" "$C"; die "the changed config didn't check out"; }
    ok "REBOOT"
    ;;
fetch) [ -d "$W" ] || die "no work disk"; background do_fetch ;;
collections) [ -x "$KIT/laydown/make-kernel-collections.sh" ] || die "run fetch first"; background do_collections ;;
laydown)
    [ -d "$KC" ] && [ -n "$(ls "$KC" 2>/dev/null)" ] || die "run collections first"
    [ -d "$DATA27/private/var" ] && [ -f "$SYS27/System/Library/CoreServices/SystemVersion.plist" ] &&
        [ -f "$S/laydown.exit" ] && [ "$(cat "$S/laydown.exit")" = 0 ] && ok "already done"
    background do_laydown
    ;;
install)
    [ -d "$DATA27/private/var" ] || die "macOS 27's volumes aren't there (laydown)"
    mount_esp || die "OpenCore's partition isn't there"
    background do_install
    ;;
stage)
    mount_esp || die "OpenCore's partition isn't there"
    [ -f "$ESP/EFI/OC-27-staged/config.plist" ] && ok "already staged"
    [ -f "$ESP/EFI/OC-26/config.plist" ] && ok "already active"
    mkdir -p "$S"
    (cd /tmp; bash "$GG" stage --root "$ESP" --kit "$KIT") > "$S/stage.log" 2>&1 || die "golden-gate stage failed: $(tail -3 "$S/stage.log" | tr '\n' ' ')"
    [ -f "$ESP/EFI/OC-27-staged/config.plist" ] || die "golden-gate stage left no EFI/OC-27-staged"
    ok
    ;;
fixconfig)
    mount_esp || die "OpenCore's partition isn't there"
    C=$ESP/EFI/OC-27-staged/config.plist
    [ -f "$C" ] || { [ -f "$ESP/EFI/OC-26/config.plist" ] && ok "already active"; die "nothing staged"; }
    [ -f "$C.wsm-orig" ] || cp "$C" "$C.wsm-orig"
    # NVRM is the NVIDIA driver: there is no NVIDIA card in the VM.
    i=$(kext_index "$C" NVRM.kext) && plutil -replace "Kernel.Add.$i.Enabled" -bool false "$C"
    # WSM's virtual GPU driver: the kit capped it at 26.99.99 (it only knows NVIDIA).
    for k in Graft.kext ReimsGraphics.kext RgfxGate.kext; do
        i=$(kext_index "$C" $k) || die "$k is missing from the staged config"
        plutil -replace "Kernel.Add.$i.MaxKernel" -string 99.99.99 "$C"
    done
    # 27's kernelmanagerd crashes under the translator, so kexts from the system collection never
    # register; ReimsGraphics waits on these three Apple kexts: OpenCore injects them from the KDK.
    if ! kext_index "$C" AppleGraphicsDeviceControl.kext >/dev/null; then
        [ -d "$KDK" ] || die "the 27.2 KDK isn't expanded (collections)"
        for n in AppleGPUWrangler IOAcceleratorFamily2 AppleGraphicsDeviceControl; do
            src=$(find "$KDK" -maxdepth 5 -type d -name "$n.kext" | head -1)
            [ -n "$src" ] || die "$n.kext isn't in the KDK"
            rm -rf "$ESP/EFI/OC-27-staged/Kexts/$n.kext"
            cp -R "$src" "$ESP/EFI/OC-27-staged/Kexts/" || die "couldn't copy $n.kext (OpenCore's partition full?)"
            plutil -insert Kernel.Add.0 -xml "<dict><key>Arch</key><string>x86_64</string><key>BundlePath</key><string>$n.kext</string><key>Comment</key><string>WSM: macOS 27 graphics (KDK 26B123)</string><key>Enabled</key><true/><key>ExecutablePath</key><string>Contents/MacOS/$n</string><key>MaxKernel</key><string></string><key>MinKernel</key><string>27.0.0</string><key>PlistPath</key><string>Contents/Info.plist</string></dict>" "$C" ||
                die "couldn't add $n.kext"
        done
        [ "$(kext_index "$C" AppleGraphicsDeviceControl.kext)" = 0 ] && [ "$(kext_index "$C" AppleGPUWrangler.kext)" = 2 ] ||
            die "the Apple graphics kexts landed in the wrong order"
    fi
    # The translator's hang watchdog restarts slow (disk-bound) first boots: off.
    BA=NVRAM.Add.7C436110-AB2A-4BBB-A880-FE41995C9F82.boot-args
    args=$(plutil -extract "$BA" raw -o - "$C")
    case " $args " in *" a2x_hangwd=0 "*) ;; *) args="$args a2x_hangwd=0";; esac
    # Liberator's bring-up switches print every kernel and PCI message on the screen, 0.3-0.7 s a line
    # in a VM: the kernel took ~4 min to find its disk. Without them it boots quietly (Apple logo).
    args=$(printf '%s\n' $args | grep -v -x -E -- '-v|a2x_conlive=[0-9]+|pci_log=[0-9a-fx]+|pci_log_mode=[0-9a-fx]+' | tr '\n' ' ' | sed 's/ *$//')
    plutil -replace "$BA" -string "$args" "$C"
    # The kernel keeps the IOKit root busy until kernelmanagerd checks in. 27's kernelmanagerd is
    # arm64e and crashes under the translator, so it never does, and WindowServer's IOKitWaitQuiet
    # waited its full 240 s at every boot. Darwin 27.2 x86_64 (xnu-13432.41.4): StartIOKitMatching's
    # adjustBusy(1) and iokitDaemonLaunched's adjustBusy(-1) on the root become adjustBusy(0).
    # Desktop 336 s -> ~60 s on an SSD. Each Find occurs once in the kernel.
    if ! plutil -extract Kernel.Patch xml1 -o - "$C" | grep -q "WSM: IOKit root"; then
        n=$(plutil -extract Kernel.Patch raw -o - "$C" 2>/dev/null || echo 0)
        for p in "StartIOKitMatching adjustBusy 1 -> 0|SIuAMAYAAL4BAAAASIPECFtd/+A=|SIuAMAYAAL4AAAAASIPECFtd/+A=" \
                 "iokitDaemonLaunched adjustBusy -1 -> 0|SIsHvv//////kDAGAAA=|SIsHvgAAAAD/kDAGAAA="; do
            IFS='|' read -r what find repl <<< "$p"
            plutil -insert "Kernel.Patch.$n" -xml "<dict><key>Arch</key><string>x86_64</string><key>Base</key><string></string><key>Comment</key><string>WSM: IOKit root not held for kernelmanagerd ($what)</string><key>Count</key><integer>1</integer><key>Enabled</key><true/><key>Find</key><data>$find</data><key>Identifier</key><string>kernel</string><key>Limit</key><integer>0</integer><key>Mask</key><data></data><key>MaxKernel</key><string>27.99.99</string><key>MinKernel</key><string>27.0.0</string><key>Replace</key><data>$repl</data><key>ReplaceMask</key><data></data><key>Skip</key><integer>0</integer></dict>" "$C" ||
                die "couldn't add the IOKit root patch"
            n=$((n + 1))
        done
    fi
    # Start 27 with no picker. This config names itself WSM27: 26's boot entry is hidden for it
    # alone (activate), so 27 is the first entry and boots by itself, while 26's own config
    # (opencore-recovery.qcow2, kept by WSM for Recovery) still sees and starts 26.
    plutil -replace Misc.Boot.ShowPicker -bool false "$C"
    plutil -replace Misc.Boot.InstanceIdentifier -string WSM27 "$C"
    plutil -lint "$C" >/dev/null || { cp "$C.wsm-orig" "$C"; die "the changed config didn't check out"; }
    ok
    ;;
data)
    [ -d "$DATA27/private/var" ] || die "macOS 27's Data volume isn't mounted"
    P=$(mktemp -d)
    : > "$P/password"                      # lay-down carried WSM's user and password over
    cp /Users/wsm/.ssh/authorized_keys "$P/" 2>/dev/null || die "no SSH key to carry over"
    cp /private/etc/kcpassword "$P/kcpassword" 2>/dev/null || die "auto-login isn't set up in 26"
    WSM_DATA_VOLUME="$DATA27" sh "$OFFLINE" "$P" > "$S/data.log" 2>&1 || { rm -rf "$P"; die "offline setup failed: $(tail -2 "$S/data.log" | tr '\n' ' ')"; }
    rm -rf "$P"
    # Liberator's WindowServer gate: the "apple" path starts it on WSM's Metal driver (any
    # IOAccelerator), not only on NVIDIA.
    mkdir -p "$DATA27/Library/NullMoth/bringup"
    echo apple > "$DATA27/Library/NullMoth/bringup/graphics-path"; chmod 644 "$DATA27/Library/NullMoth/bringup/graphics-path"
    # First login watchdog and the performance profile (run in 27 by the host after first boot).
    mkdir -p "$DATA27/Library/WSM"
    for f in first-login-watchdog.sh wsm27-tune.sh wsm27-remove-26.sh; do
        cp "$HERE/$f" "$DATA27/Library/WSM/$f" && chmod 755 "$DATA27/Library/WSM/$f"
    done
    cp "$HERE/com.wsm.firstlogin.plist" "$DATA27/Library/LaunchDaemons/com.wsm.firstlogin.plist"
    chown root:wheel "$DATA27/Library/LaunchDaemons/com.wsm.firstlogin.plist"; chmod 644 "$DATA27/Library/LaunchDaemons/com.wsm.firstlogin.plist"
    ok
    ;;
activate)
    mount_esp || die "OpenCore's partition isn't there"
    [ -f "$ESP/EFI/OC-26/config.plist" ] && ok "already active"
    C=$ESP/EFI/OC-27-staged/config.plist
    i=$(kext_index "$C" NVRM.kext) && [ "$(plutil -extract "Kernel.Add.$i.Enabled" raw -o - "$C")" = true ] && die "run fixconfig first"
    (cd /tmp; bash "$GG" activate --confirm --root "$ESP" --kit "$KIT") > "$S/activate.log" 2>&1 || die "golden-gate activate failed: $(tail -3 "$S/activate.log" | tr '\n' ' ')"
    [ -f "$ESP/EFI/OC-26/config.plist" ] || die "activate kept no EFI/OC-26"
    # Both systems start from the one Preboot volume, so bless/efi-boot-device can't pick 27, and
    # OpenCore's first entry is 26. Hide 26 from the WSM27 config only (OpenCore .contentVisibility
    # with an instance list); nothing else changes for 26.
    g=$(diskutil info / | awk -F': *' '/APFS Volume Group/ {print $2; exit}')
    CS=/System/Volumes/Preboot/$g/System/Library/CoreServices
    [ -n "$g" ] && [ -f "$CS/boot.efi" ] || die "26's boot folder in Preboot wasn't found"
    printf 'WSM27:Disabled' > "$CS/.contentVisibility" || die "couldn't hide 26 from 27's config"
    ok
    ;;
status)
    STEP=$ARG
    [ -f "$S/$STEP.exit" ] || {
        if [ -f "$S/$STEP.pid" ] && kill -0 "$(cat "$S/$STEP.pid")" 2>/dev/null; then
            say "RUNNING $STEP $(grep -v PROGRESS "$S/$STEP.log" 2>/dev/null | tail -1 | cut -c1-160)"
        else
            say "FAIL $STEP stopped without a result (macOS restarted?)"
        fi
        exit 0
    }
    rc=$(cat "$S/$STEP.exit")
    [ "$rc" = 0 ] && say "OK $STEP" || say "FAIL $STEP exit $rc: $(grep -v PROGRESS "$S/$STEP.log" | tail -3 | tr '\n' ' ' | cut -c1-460)"
    ;;
log) cat "$S/$ARG.log" 2>/dev/null ;;
ipsw)
    # Asked by WSM before laydown, when Windows' Downloads folder has the restore image. Exit 10: it is
    # wanted, and the folder it is copied into is ready (get_ipsw takes it from there).
    [ -d "$W" ] || die "the work disk isn't mounted"
    in=$W/ipsw-from-windows
    [ "$(fsize "$LAY/$IPSW_NAME")" = "$IPSW_SIZE" ] && ok "already there"
    [ "$(fsize "$in/$IPSW_NAME")" = "$IPSW_SIZE" ] && ok "already copied"
    mkdir -p "$in" && chown wsm "$in" || die "couldn't make the folder for the restore image"
    say "WANTED $STEP"; exit 10
    ;;
*) sed -n 2,27p "$0"; exit 2 ;;
esac
