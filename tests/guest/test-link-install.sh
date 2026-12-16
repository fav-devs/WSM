#!/bin/sh
# install-link-router.sh with a fake app (mock/WSMLinkRouter keeps LaunchServices state in files):
# saves the previous defaults once, makes the router the default, is idempotent, and --uninstall
# puts the previous apps back.
#   sh test-link-install.sh <repo root> <tmp dir>
set -eu
ROOT=$1
T=$2/link-install-test
rm -rf "$T"; mkdir -p "$T/build/WSM Link Router.app/Contents/MacOS" "$T/home" "$T/bin"
cp "$ROOT/tests/guest/mock/WSMLinkRouter" "$T/build/WSM Link Router.app/Contents/MacOS/WSMLinkRouter"
cp "$ROOT/tests/guest/mock/plutil" "$T/bin/plutil"
# shellcheck disable=SC2016  # the mock expands these itself
printf '#!/bin/sh\necho "lsregister $*" >> "$MOCK_LS/lsregister.log"\n' > "$T/bin/lsregister"
chmod +x "$T/bin/lsregister" "$T/bin/plutil"
export HOME="$T/home" MOCK_LS="$T/ls" PATH="$T/bin:$PATH"
export WSM_SUPPORT_DIR="$T/home/support" WSM_LINK_APPS_DIR="$T/home/Applications" WSM_LSREGISTER="$T/bin/lsregister"
I="$ROOT/src/wsm-guest-agent/link_router/install-link-router.sh"
fail=0
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
refuse() { d=$1; shift; if "$@"; then echo "not ok - $d"; fail=1; else echo "ok - $d"; fi; }
# shellcheck disable=SC2329  # called through expect
is() { [ "$(cat "$MOCK_LS/$1" 2>/dev/null)" = "$2" ]; }
# shellcheck disable=SC2329
contains() { printf '%s' "$1" | grep -qF -- "$2"; }
saved() { plutil -extract "$1" raw -o - "$WSM_SUPPORT_DIR/link-handlers.json"; }

mkdir -p "$MOCK_LS"
echo com.google.Chrome > "$MOCK_LS/http"
echo com.google.Chrome > "$MOCK_LS/https"
echo com.microsoft.Outlook > "$MOCK_LS/mailto"
echo com.google.Chrome > "$MOCK_LS/public.html"

refuse "unknown scheme refused" sh "$I" --install --from "$T/build" --schemes "http ftp"
out=$(sh "$I" --install --from "$T/build" --dry-run)
expect "dry run changes nothing" is http com.google.Chrome
expect "dry run shows the saved handlers" contains "$out" '"mailto": "com.microsoft.Outlook"'
expect "dry run installs nothing" [ ! -e "$T/home/Applications" ]

expect "install" sh "$I" --install --from "$T/build"
expect "app copied" [ -x "$T/home/Applications/WSM Link Router.app/Contents/MacOS/WSMLinkRouter" ]
expect "registered" grep -q "lsregister -f" "$MOCK_LS/lsregister.log"
for k in http https mailto tel public.html public.xhtml; do expect "$k -> router" is "$k" com.wsm.linkrouter; done
expect "saved http" [ "$(saved http)" = com.google.Chrome ]
expect "saved mailto" [ "$(saved mailto)" = com.microsoft.Outlook ]
refuse "nothing saved for tel (there was no handler)" saved tel
expect "example rules installed" [ -f "$WSM_SUPPORT_DIR/link-rules.json" ]

# Second install: the router is the default now; the saved apps must not become the router.
echo '{"rules":[]}' > "$WSM_SUPPORT_DIR/link-rules.json"
expect "install again" sh "$I" --install --from "$T/build"
expect "saved http kept" [ "$(saved http)" = com.google.Chrome ]
expect "user rules kept" grep -q '"rules":\[\]' "$WSM_SUPPORT_DIR/link-rules.json"
out=$(sh "$I" --status)
expect "status shows router + saved" contains "$out" "http -> com.wsm.linkrouter (router); saved: com.google.Chrome"

# The user picked another app for mailto meanwhile: uninstall leaves that choice alone.
echo com.apple.mail > "$MOCK_LS/mailto"
expect "uninstall" sh "$I" --uninstall
expect "http restored" is http com.google.Chrome
expect "html restored" is public.html com.google.Chrome
expect "mailto: user's later choice kept" is mailto com.apple.mail
expect "tel: Apple default" is tel com.apple.FaceTime
expect "xhtml: Apple default" is public.xhtml com.apple.Safari
expect "app removed" [ ! -e "$T/home/Applications/WSM Link Router.app" ]
expect "unregistered" grep -q "lsregister -u" "$MOCK_LS/lsregister.log"
expect "uninstall twice is fine" sh "$I" --uninstall

# --plist: no LaunchServices calls, the preferences file is written instead.
echo com.google.Chrome > "$MOCK_LS/http"
expect "install --plist" sh "$I" --install --plist --from "$T/build" --schemes "http https"
expect "plist got http" grep -qx "http=com.wsm.linkrouter" "$MOCK_LS/plist.log"
expect "plist got html" grep -qx "public.html=com.wsm.linkrouter" "$MOCK_LS/plist.log"
expect "no live call for http" is http com.google.Chrome
exit $fail
