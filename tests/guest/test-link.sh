#!/bin/sh
# End to end through the bridge binary (built with -DWSM_TEST_WITH_LINK -DWSM_TEST_HOOKS, so
# nothing is opened: OPENURL/route record "<bundle>\t<url>" in $WSM_TEST_OPENURL_LOG).
#   sh test-link.sh <bridge binary> <tmp dir>
set -eu
B=$1
T=$2/link-test
rm -rf "$T"; mkdir -p "$T/support"
export WSM_SUPPORT_DIR="$T/support"
export WSM_TEST_OPENURL_LOG="$T/opened"
fail=0
expect() { d=$1; shift; if "$@"; then echo "ok - $d"; else echo "not ok - $d"; fail=1; fi; }
refuse() { d=$1; shift; if "$@"; then echo "not ok - $d"; fail=1; else echo "ok - $d"; fi; }
b64() { printf '%s' "$1" | base64 | tr -d '\n'; }
# shellcheck disable=SC2329  # called through expect
starts() { case "$1" in "$2"*) return 0 ;; *) return 1 ;; esac; }
# shellcheck disable=SC2329
opened_last() { [ -f "$T/opened" ] && [ "$(tail -n 1 "$T/opened")" = "$1" ]; }
queued() { find "$T/support/outbox" -maxdepth 1 -name '*-U.line' | wc -l | tr -d ' '; }

# No host seen yet: links stay in the Mac.
out=$("$B" route --dry-run https://example.com/ 2>/dev/null)
expect "no host -> mac" starts "$out" "mac	com.apple.Safari	no Windows host connected"
# A drain marks the host as present.
"$B" drain >/dev/null
out=$("$B" route --dry-run https://example.com/ 2>/dev/null)
expect "host seen -> windows" starts "$out" "windows	default"
expect "dry run queued nothing" [ "$(queued)" = 0 ]
"$B" route https://example.com/ >/dev/null 2>&1
expect "route queued a U line" [ "$(queued)" = 1 ]
out=$("$B" drain)
expect "U line carries the URL" [ "$out" = "U $(b64 https://example.com/)" ]

# OPENURL: allowed scheme opens in the Mac and arms the loop guard.
printf 'OPENURL %s\nPING\n' "$(b64 'HTTPS://Example.com')" | "$B" bridge >"$T/bridge.out" 2>"$T/bridge.err"
expect "OPENURL opened with the Mac browser" opened_last "com.apple.Safari	HTTPS://Example.com"
expect "bridge still answers" grep -qx PONG "$T/bridge.out"
expect "log has no full URL" sh -c "! grep -q 'Example.com/' '$T/bridge.err'"
out=$("$B" route --dry-run https://example.com/ 2>/dev/null)
expect "same URL bounces back -> loop guard keeps it in the Mac" starts "$out" "mac	com.apple.Safari	just arrived from Windows"
out=$("$B" route --dry-run https://other.example/ 2>/dev/null)
expect "other URL still goes to Windows" starts "$out" "windows"
"$B" route https://example.com/ >/dev/null 2>&1
expect "guarded URL opened in the Mac, not queued" [ "$(queued)" = 0 ]

# OPENURL refusals: scheme outside the allow-list, bad base64, embedded NUL.
: > "$T/opened"
refuse "file: refused" "$B" cmd OPENURL "$(b64 file:///etc/passwd)"
refuse "javascript: refused" "$B" cmd OPENURL "$(b64 'javascript:alert(1)')"
refuse "bad base64 refused" "$B" cmd OPENURL '***'
refuse "NUL inside refused" "$B" cmd OPENURL "$(printf 'https://a\000b' | base64 | tr -d '\n')"
expect "nothing opened" [ ! -s "$T/opened" ]
expect "tel: allowed" "$B" cmd OPENURL "$(b64 tel:+15555550100)"
expect "tel: to FaceTime" opened_last "com.apple.FaceTime	tel:+15555550100"
expect "system settings link allowed" "$B" cmd OPENURL "$(b64 x-apple.systempreferences:com.apple.preference.security)"
expect "system settings with the default app" opened_last "-	x-apple.systempreferences:com.apple.preference.security"

# Rules: an app: rule applies to OPENURL too; a broken rules file falls back to defaults.
cat > "$T/support/link-rules.json" <<'JSON'
{ "rules": [ { "host": "*.example.net", "action": "app:org.mozilla.firefox" },
             { "scheme": "mailto", "action": "mac" } ] }
JSON
"$B" cmd OPENURL "$(b64 https://www.example.net/x)" 2>/dev/null
expect "app rule used for OPENURL" opened_last "org.mozilla.firefox	https://www.example.net/x"
out=$("$B" route --dry-run mailto:a@example.com 2>/dev/null)
expect "mailto rule -> Mail" starts "$out" "mac	com.apple.mail	rule 2"
printf '{ "rules": [ ' > "$T/support/link-rules.json"
out=$("$B" route --dry-run https://www.example.net/ 2>"$T/err")
expect "broken rules -> defaults" starts "$out" "windows	default"
expect "broken rules reported" grep -q 'link-rules.json ignored' "$T/err"

# The Windows side's rule shape ({"match", "target"}; plain host = host and subdomains) works too.
cat > "$T/support/link-rules.json" <<'JSON'
{ "rules": [ { "match": "github.com", "target": "mac" }, { "match": "=exact.example", "target": "mac" } ],
  "default": "windows" }
JSON
out=$("$B" route --dry-run https://gist.github.com/x 2>/dev/null)
expect "match/target rule, subdomain" starts "$out" "mac	com.apple.Safari	rule 1"
out=$("$B" route --dry-run https://www.exact.example/ 2>/dev/null)
expect "=host rule: subdomain not matched" starts "$out" "windows	default"
long="https://long.example/$(python3 -c 'print("a" * 2100)')"
out=$("$B" route --dry-run "$long" 2>/dev/null)
expect "URL over 2048 characters stays in the Mac" starts "$out" "mac	com.apple.Safari	longer than Windows accepts"
rm -f "$T/support/link-rules.json"

# pump (the host's window reporter): OPENURL from the host-commands file runs in a detached
# child, so pump itself returns at once and its stdout carries only event lines.
export WSM_HOST_COMMANDS="$T/host-commands"
: > "$T/opened"
printf 'OPENURL %s\n' "$(b64 https://pumped.example/p)" >> "$T/host-commands"
out=$("$B" pump)
expect "pump prints no command output" [ -z "$out" ]
i=0
while [ $i -lt 50 ] && ! opened_last "com.apple.Safari	https://pumped.example/p"; do
    sleep 0.1; i=$((i + 1))
done
expect "OPENURL from host-commands opened" opened_last "com.apple.Safari	https://pumped.example/p"
"$B" pump >/dev/null
sleep 0.3
expect "OPENURL from host-commands opened once" [ "$(grep -c pumped "$T/opened")" = 1 ]

# emit-url
expect "emit-url queues" "$B" emit-url "https://emit.example/?a=1"
refuse "emit-url refuses a URL with spaces" "$B" emit-url "https://a b"
refuse "route without URL is a usage error" "$B" route
exit $fail
