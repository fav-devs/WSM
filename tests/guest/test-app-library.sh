#!/bin/sh
# The app library's guest helpers (docs/app-library.md) with mocks for hdiutil, installer, pkgutil, codesign, ditto,
# brew, mas, curl, mdls, sips, osascript and plutil:
#   wsm-lib-inspect.sh  lists what a .dmg/.pkg/.zip/.tar.gz/.app holds without installing, and always detaches
#   wsm-lib-meta.sh     reads Info.plist and finds the update source (App Store, Homebrew cask, Sparkle feed)
#   wsm-lib-pkg.sh      installs a package only with passwordless sudo, reports the apps it created
#   wsm-lib-update.sh   check/apply/rollback per source: backup first, same-developer check, restore on failure
#   sh test-app-library.sh <repo root> <tmp dir>
set -eu
ROOT=$1
T=$2/app-library-test
rm -rf "$T"; mkdir -p "$T/bin" "$T/home" "$T/web" "$T/mas" "$T/brew/cask" "$T/brew/latest" "$T/apps" "$T/icons" "$T/src"
cp "$ROOT"/tests/guest/mock-apps/* "$T/bin/"
cp "$ROOT/tests/guest/mock/plutil" "$T/bin/plutil"
chmod +x "$T/bin"/*
export HOME="$T/home" PATH="$T/bin:$PATH" MOCK_LOG="$T/log" MOCK_WEB="$T/web" MOCK_MAS="$T/mas" MOCK_BREW="$T/brew"
export MOCK_RUNNING="$T/running" WSM_APPS_DIR="$T/apps" WSM_BACKUP_DIR="$T/home/backups" WSM_CASKROOM="$T/Caskroom"
SH=${WSM_TEST_SH:-sh}
A="$ROOT/src/wsm-guest/agent"
fail=0
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
# shellcheck disable=SC2317,SC2329  # called through expect
has() { printf '%s\n' "$1" | grep -qF -- "$2"; }
# shellcheck disable=SC2317,SC2329
field() { printf '%s\n' "$1" | sed -n "s/^$2 //p" | head -n 1; }
# shellcheck disable=SC2317,SC2329
version_of() { plutil -extract CFBundleShortVersionString raw -o - "$1/Contents/Info.plist"; }

# make_app <dir/Name.app> <id> <version> <build> [team] [feed]
make_app() {
    mkdir -p "$1/Contents/MacOS" "$1/Contents/Resources"
    {
        printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0">\n<dict>\n'
        printf '<key>CFBundleIdentifier</key><string>%s</string>\n' "$2"
        printf '<key>CFBundleName</key><string>%s</string>\n' "$(basename "$1" .app)"
        printf '<key>CFBundleShortVersionString</key><string>%s</string>\n' "$3"
        printf '<key>CFBundleVersion</key><string>%s</string>\n' "$4"
        printf '<key>CFBundleIconFile</key><string>AppIcon</string>\n'
        printf '<key>LSMinimumSystemVersion</key><string>13.0</string>\n'
        [ -n "${6:-}" ] && printf '<key>SUFeedURL</key><string>%s</string>\n' "$6"
        printf '</dict>\n</plist>\n'
    } > "$1/Contents/Info.plist"
    echo "icns" > "$1/Contents/Resources/AppIcon.icns"
    echo "binary" > "$1/Contents/MacOS/exe"
    [ -n "${5:-}" ] && echo "$5" > "$1/Contents/team"
    return 0
}

# ------------------------------------------------------------------ inspect
make_app "$T/src/dmg1/Firefox.app" org.mozilla.firefox 128.0 12800 TEAMMOZ
ln -s /Applications "$T/src/dmg1/Applications"
tar -cf "$T/Firefox.dmg" -C "$T/src/dmg1" .
out=$($SH "$A/wsm-lib-inspect.sh" inspect "$T/Firefox.dmg" "$T/icons")
expect "dmg: sha256" [ "$(field "$out" SHA256)" = "$(sha256sum "$T/Firefox.dmg" | cut -d' ' -f1)" ]
expect "dmg: kind" [ "$(field "$out" KIND)" = dmg ]
expect "dmg: the app, not the /Applications link" [ "$(printf '%s\n' "$out" | grep -c '^ITEM')" = 1 ]
expect "dmg: app fields" has "$out" "$(printf 'ITEM\tapp\torg.mozilla.firefox\tFirefox\t128.0\tFirefox.app\t%s/inspect-org.mozilla.firefox.png' "$T/icons")"
expect "dmg: icon converted" [ -f "$T/icons/inspect-org.mozilla.firefox.png" ]
expect "dmg: detached again" grep -q "hdiutil detach" "$T/log"
expect "dmg: no mount left" [ -z "$(find "${TMPDIR:-/tmp}" -maxdepth 1 -name 'wsm-inspect.*' 2>/dev/null)" ]

mkdir -p "$T/src/dmg2"
printf 'Cool Tool\n\n./Applications/Cool Tool.app\n./usr/local/bin/cool\n' > "$T/src/dmg2/Install Cool.pkg"
tar -cf "$T/Cool.dmg" -C "$T/src/dmg2" .
out=$($SH "$A/wsm-lib-inspect.sh" inspect "$T/Cool.dmg" "$T/icons")
expect "dmg with a package: the package and its app" has "$out" "$(printf 'ITEM\tpkg\t-\tCool Tool\t-\tInstall Cool.pkg\t-')"
expect "dmg with a package: payload app" has "$out" "$(printf 'ITEM\tapp\t-\tCool Tool\t-\tInstall Cool.pkg:/Applications/Cool Tool.app\t-')"

(cd "$T/src/dmg1" && zip -qr "$T/Firefox.zip" Firefox.app)
out=$($SH "$A/wsm-lib-inspect.sh" inspect "$T/Firefox.zip" "$T/icons")
expect "zip: kind + app" has "$out" "$(printf 'ITEM\tapp\torg.mozilla.firefox\tFirefox\t128.0\tFirefox.app')"
tar -czf "$T/Firefox.tar.gz" -C "$T/src/dmg1" Firefox.app
out=$($SH "$A/wsm-lib-inspect.sh" inspect "$T/Firefox.tar.gz" "$T/icons")
expect "tar.gz: app" has "$out" "$(printf 'ITEM\tapp\torg.mozilla.firefox\tFirefox\t128.0\tFirefox.app')"
out=$($SH "$A/wsm-lib-inspect.sh" inspect "$T/src/dmg1/Firefox.app" "$T/icons")
expect "app folder" [ "$(field "$out" KIND)" = app ]

set +e
echo junk > "$T/notes.txt"
err=$($SH "$A/wsm-lib-inspect.sh" inspect "$T/notes.txt" "$T/icons" 2>&1 >/dev/null); rc=$?
expect "other files refused" [ "$rc" = 1 ] && has "$err" "ERROR this isn't a Mac app"
cp "$T/Firefox.dmg" "$T/broken.dmg"
err=$($SH "$A/wsm-lib-inspect.sh" inspect "$T/broken.dmg" "$T/icons" 2>&1 >/dev/null); rc=$?
expect "unreadable disk image" [ "$rc" = 1 ] && has "$err" "couldn't be opened"
mkdir -p "$T/src/empty"; echo readme > "$T/src/empty/README"; tar -cf "$T/Empty.dmg" -C "$T/src/empty" .
err=$($SH "$A/wsm-lib-inspect.sh" inspect "$T/Empty.dmg" "$T/icons" 2>&1 >/dev/null); rc=$?
expect "image without apps" [ "$rc" = 1 ] && has "$err" "no Mac app or installer package"
set -e
out=$($SH "$A/wsm-lib-inspect.sh" attach "$T/Firefox.dmg" "$T/mnt")
expect "attach prints the mount" [ "$(field "$out" MOUNT)" = "$T/mnt" ] && [ -d "$T/mnt/Firefox.app" ]
$SH "$A/wsm-lib-inspect.sh" detach "$T/mnt"
expect "detach" [ ! -e "$T/mnt" ]

# ------------------------------------------------------------------ meta: update sources
make_app "$T/apps/Firefox.app" org.mozilla.firefox 128.0 12800 TEAMMOZ
make_app "$T/apps/Xcode.app" com.apple.dt.Xcode 16.0 16A1 TEAMAPPLE
mkdir -p "$T/apps/Xcode.app/Contents/_MASReceipt"; : > "$T/apps/Xcode.app/Contents/_MASReceipt/receipt"; echo 497799835 > "$T/apps/Xcode.app/Contents/adam"
make_app "$T/apps/Cot.app" com.coteditor.CotEditor 4.0 400 TEAMCOT "https://cot.test/appcast.xml"
make_app "$T/apps/Old.app" com.example.old '1.0 "beta"' 1 "" "http://insecure.test/feed"
mkdir -p "$T/Caskroom/firefox/.metadata/128.0/20240101/Casks"
printf '{"token":"firefox","artifacts":[{"app":["Firefox.app"]}]}\n' > "$T/Caskroom/firefox/.metadata/128.0/20240101/Casks/firefox.json"
out=$($SH "$A/wsm-lib-meta.sh" "$T/apps/Firefox.app" "$T/apps/Xcode.app" "$T/apps/Cot.app" "$T/apps/Old.app")
expect "meta: cask found from the Caskroom" has "$out" '"id":"org.mozilla.firefox","name":"Firefox","version":"128.0","build":"12800","min_macos":"13.0","feed":"","team":"TEAMMOZ","source":"cask:firefox"'
expect "meta: App Store id" has "$out" '"source":"mas:497799835"'
expect "meta: Sparkle feed" has "$out" '"source":"sparkle:https://cot.test/appcast.xml"'
expect "meta: http feeds are ignored, quotes escaped" has "$out" '"version":"1.0 \"beta\"","build":"1","min_macos":"13.0","feed":"","team":"","source":""'
expect "meta: valid JSON" sh -c "printf '%s\n' '$(printf '%s' "$out" | sed "s/'/'\\\\''/g")' | python3 -c 'import json,sys; [json.loads(l) for l in sys.stdin]'"

# ------------------------------------------------------------------ pkg
printf 'Cool Tool\nCool Tool.app\n' > "$T/cool.pkg"
out=$($SH "$A/wsm-lib-pkg.sh" install "$T/cool.pkg" --dry-run)
expect "pkg dry run" has "$out" "RESULT ok would install Cool Tool" && [ ! -d "$T/apps/Cool Tool.app" ]
out=$($SH "$A/wsm-lib-pkg.sh" install "$T/cool.pkg")
expect "pkg installs" has "$out" "RESULT ok installed Cool Tool"
expect "pkg reports the new app" has "$out" "APP $T/apps/Cool Tool.app"
set +e
out=$(MOCK_NO_SUDO=1 $SH "$A/wsm-lib-pkg.sh" install "$T/cool.pkg"); rc=$?
expect "pkg without passwordless sudo" [ "$rc" = 1 ] && has "$out" "needs passwordless sudo"
printf 'Bad\nBad.app\nFAIL\n' > "$T/bad.pkg"
out=$($SH "$A/wsm-lib-pkg.sh" install "$T/bad.pkg"); rc=$?
expect "pkg failure reported" [ "$rc" = 1 ] && has "$out" "RESULT fail the installer failed for Bad: installer: Error - the package is damaged"
set -e

# ------------------------------------------------------------------ update: Homebrew cask
echo 128.0 > "$T/brew/cask/firefox"; echo 129.0 > "$T/brew/latest/firefox"
U="$A/wsm-lib-update.sh"
out=$($SH "$U" check --app "$T/apps/Firefox.app" --source cask:firefox)
expect "cask check" [ "$(field "$out" UPDATE)" = yes ] && [ "$(field "$out" LATEST)" = "129.0 -" ] && [ "$(field "$out" CURRENT)" = "128.0 12800" ]
out=$($SH "$U" check --app "$T/apps/Firefox.app" --source cask:firefox --pin 128.5)
expect "pinned below the latest: no update" [ "$(field "$out" UPDATE)" = no ] && has "$out" "REASON pinned to 128.5"
out=$($SH "$U" apply --app "$T/apps/Firefox.app" --source cask:firefox --dry-run)
expect "cask dry run" has "$out" "RESULT ok would update Firefox from 128.0 to 129.0" && [ "$(version_of "$T/apps/Firefox.app")" = 128.0 ]
echo "org.mozilla.firefox|$T/apps/Firefox.app" > "$MOCK_RUNNING"
out=$(MOCK_APP="$T/apps/Firefox.app" $SH "$U" apply --app "$T/apps/Firefox.app" --source cask:firefox)
expect "cask apply" has "$out" "RESULT ok updated Firefox from 128.0 to 129.0" && [ "$(version_of "$T/apps/Firefox.app")" = 129.0 ]
expect "quit first, reopened after" grep -q 'tell application id "org.mozilla.firefox" to quit' "$T/log" && grep -q "open -b org.mozilla.firefox" "$T/log"
expect "backup kept" [ -d "$(field "$out" BACKUP)/Firefox.app" ]
out=$($SH "$U" apply --app "$T/apps/Firefox.app" --source cask:firefox)
expect "nothing to do the second time" has "$out" "RESULT nothing up to date"
out=$($SH "$U" rollback --app "$T/apps/Firefox.app")
expect "rollback" has "$out" "RESULT ok put back Firefox 128.0" && [ "$(version_of "$T/apps/Firefox.app")" = 128.0 ]
set +e
out=$($SH "$U" rollback --app "$T/apps/Firefox.app"); rc=$?
expect "rollback only once" [ "$rc" = 1 ] && has "$out" "no earlier version"
echo 128.0 > "$T/brew/cask/firefox"; touch "$T/brew/fail"
out=$(MOCK_APP="$T/apps/Firefox.app" $SH "$U" apply --app "$T/apps/Firefox.app" --source cask:firefox); rc=$?
expect "failed upgrade: old version kept" [ "$rc" = 1 ] && has "$out" "Firefox 128.0 was kept" && [ "$(version_of "$T/apps/Firefox.app")" = 128.0 ]
rm -f "$T/brew/fail"
out=$($SH "$U" apply --app "$T/apps/Firefox.app" --source 'cask:fire;fox'); rc=$?
expect "bad cask token refused" [ "$rc" = 1 ] && has "$out" "bad cask name"
set -e

# Backups: the two newest are kept.
for v in 1 2 3; do mkdir -p "$WSM_BACKUP_DIR/org.mozilla.firefox/1$v.0-2024010100000$v"; done
echo 128.0 > "$T/brew/cask/firefox"
MOCK_APP="$T/apps/Firefox.app" $SH "$U" apply --app "$T/apps/Firefox.app" --source cask:firefox >/dev/null
expect "old backups pruned" [ "$(find "$WSM_BACKUP_DIR/org.mozilla.firefox" -mindepth 1 -maxdepth 1 | wc -l)" = 2 ]

# ------------------------------------------------------------------ update: App Store
printf '497799835 Xcode (16.0 -> 16.1)\n' > "$T/mas/outdated"; echo 16.1 > "$T/mas/to"
out=$($SH "$U" check --app "$T/apps/Xcode.app" --source mas:497799835)
expect "mas check" [ "$(field "$out" UPDATE)" = yes ] && [ "$(field "$out" LATEST)" = "16.1 -" ]
out=$(MOCK_APP="$T/apps/Xcode.app" $SH "$U" apply --app "$T/apps/Xcode.app" --source mas:497799835)
expect "mas apply" has "$out" "RESULT ok updated Xcode from 16.0 to 16.1"

# ------------------------------------------------------------------ update: Sparkle
make_app "$T/src/cot5/CotEditor.app" com.coteditor.CotEditor 5.0 500 TEAMCOT
tar -cf "$T/web/cot.test_CotEditor_5.0.dmg" -C "$T/src/cot5" .
cat > "$T/web/cot.test_appcast.xml" <<'XML'
<?xml version="1.0" encoding="utf-8"?>
<rss version="2.0" xmlns:sparkle="http://www.andymatuschak.org/xml-namespaces/sparkle">
<channel><title>CotEditor</title>
  <item><title>4.5</title><enclosure url="https://cot.test/CotEditor_4.5.dmg" sparkle:version="450" sparkle:shortVersionString="4.5" type="application/octet-stream"/></item>
  <item><title>5.0</title>
    <sparkle:version>500</sparkle:version><sparkle:shortVersionString>5.0</sparkle:shortVersionString>
    <sparkle:minimumSystemVersion>14.0</sparkle:minimumSystemVersion>
    <enclosure url="https://cot.test/CotEditor_5.0.dmg?a=1&amp;b=2" type="application/octet-stream"/>
  </item>
  <item><title>6.0 beta</title><sparkle:channel>beta</sparkle:channel><enclosure url='https://cot.test/CotEditor_6.dmg' sparkle:version='600' sparkle:shortVersionString='6.0b1'/></item>
  <item><title>7.0</title><sparkle:minimumSystemVersion>99.0</sparkle:minimumSystemVersion><enclosure url="https://cot.test/CotEditor_7.dmg" sparkle:version="700" sparkle:shortVersionString="7.0"/></item>
</channel></rss>
XML
cp "$T/web/cot.test_CotEditor_5.0.dmg" "$T/web/cot.test_CotEditor_5.0.dmg?a=1&b=2"
out=$($SH "$U" check --app "$T/apps/Cot.app" --source sparkle:)
expect "sparkle: newest item for this macOS, betas skipped" [ "$(field "$out" LATEST)" = "5.0 500" ] && [ "$(field "$out" UPDATE)" = yes ]
expect "sparkle: &amp; in the url" [ "$(field "$out" DOWNLOAD)" = "https://cot.test/CotEditor_5.0.dmg?a=1&b=2" ]
out=$($SH "$U" apply --app "$T/apps/Cot.app" --source sparkle:https://cot.test/appcast.xml)
expect "sparkle apply" has "$out" "RESULT ok updated Cot from 4.0 to 5.0" && [ "$(version_of "$T/apps/Cot.app")" = 5.0 ]
expect "sparkle: image detached" [ "$(grep -c 'hdiutil detach' "$T/log")" -ge 3 ]
# A different developer's build is refused, and the installed app is kept.
$SH "$U" rollback --app "$T/apps/Cot.app" >/dev/null
echo OTHERTEAM > "$T/src/cot5/CotEditor.app/Contents/team"
tar -cf "$T/web/cot.test_CotEditor_5.0.dmg?a=1&b=2" -C "$T/src/cot5" .
set +e
out=$($SH "$U" apply --app "$T/apps/Cot.app" --source sparkle:); rc=$?
expect "different Team ID refused" [ "$rc" = 1 ] && has "$out" "signed by a different developer" && [ "$(version_of "$T/apps/Cot.app")" = 4.0 ]
echo TEAMCOT > "$T/src/cot5/CotEditor.app/Contents/team"; : > "$T/src/cot5/CotEditor.app/Contents/badsig"
tar -cf "$T/web/cot.test_CotEditor_5.0.dmg?a=1&b=2" -C "$T/src/cot5" .
out=$($SH "$U" apply --app "$T/apps/Cot.app" --source sparkle:); rc=$?
expect "broken signature refused" [ "$rc" = 1 ] && has "$out" "code signature is not valid" && [ "$(version_of "$T/apps/Cot.app")" = 4.0 ]
out=$($SH "$U" check --app "$T/apps/Old.app" --source sparkle:)
expect "no https feed: unknown" [ "$(field "$out" UPDATE)" = unknown ]
set -e

# ------------------------------------------------------------------ update: a download URL
make_app "$T/src/tool2/Tool.app" com.example.tool 2.0 2 TEAMT
(cd "$T/src/tool2" && zip -qr "$T/web/tool.test_Tool.zip" Tool.app)
make_app "$T/apps/Tool.app" com.example.tool 1.0 1 TEAMT
sum=$(sha256sum "$T/web/tool.test_Tool.zip" | cut -d' ' -f1)
out=$($SH "$U" check --app "$T/apps/Tool.app" --source url:https://tool.test/Tool.zip --sha "$sum")
expect "url: same download, no update" [ "$(field "$out" UPDATE)" = no ]
out=$($SH "$U" apply --app "$T/apps/Tool.app" --source url:https://tool.test/Tool.zip --sha 0000)
expect "url: changed download installs the newer version" has "$out" "RESULT ok updated Tool from 1.0 to 2.0" && [ "$(field "$out" SHA256)" = "$sum" ]
out=$($SH "$U" apply --app "$T/apps/Tool.app" --source url:https://tool.test/Tool.zip --sha 0000)
expect "url: same version again: nothing" has "$out" "RESULT nothing the download holds no newer version"
out=$($SH "$U" check --app "$T/apps/Tool.app" --source url:http://tool.test/Tool.zip)
expect "url: http refused" has "$out" "UPDATE unknown"
out=$($SH "$U" check --app "$T/apps/Tool.app" --source builtin:/Applications/Tool.app)
expect "builtin: no update source" [ "$(field "$out" UPDATE)" = no ]

[ "$fail" = 0 ] && echo "app library: all passed"
exit "$fail"
