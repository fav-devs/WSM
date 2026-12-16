#!/bin/bash
# wsm-network-setup: run INSIDE macOS (over `ssh wsm`) after choosing "LAN address" in WSM.
# Idempotent. Changes only networking: DHCP on the LAN card, service order, the Mac's
# Bonjour name, and (optionally) sharing. Run with --dry-run to see what it would do.
#
#   scp wsm-network-setup.sh wsm:/tmp/ && ssh wsm 'bash /tmp/wsm-network-setup.sh --hostname wsm-mac'
#
# Options:
#   --lan-mac MAC     MAC of the LAN card (default: WSM's NAT card MAC with the last byte +1)
#   --hostname NAME   Bonjour/computer name, reachable as NAME.local (default: leave as is)
#   --prefer-nat      keep the NAT card first (the Mac's internet then goes through Windows)
#   --enable LIST     comma list of: ssh, smb  (Remote Login, File Sharing)
#   --dry-run
set -u
DRY=0; HOSTNAME_NEW=""; PREFER_NAT=0; ENABLE=""; LAN_MAC=""
while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run) DRY=1 ;;
    --prefer-nat) PREFER_NAT=1 ;;
    --hostname) HOSTNAME_NEW="${2:-}"; shift ;;
    --enable) ENABLE="${2:-}"; shift ;;
    --lan-mac) LAN_MAC="${2:-}"; shift ;;
    -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac; shift
done
run() { if [ "$DRY" = 1 ]; then echo "[dry-run] $*"; else echo "+ $*"; "$@"; fi; }

# Hardware port name + device pairs: "Ethernet Adapter (en1)" etc.
list_ports() { networksetup -listallhardwareports | awk '/Hardware Port:/{p=substr($0,16)} /Device:/{print p "|" $2}'; }
mac_of() { ifconfig "$1" 2>/dev/null | awk '/ether/{print $2; exit}'; }

if [ -z "$LAN_MAC" ]; then
  nat_mac=$(mac_of en0)
  [ -n "$nat_mac" ] || { echo "Can't read en0's MAC." >&2; exit 1; }
  last=$(( 0x${nat_mac##*:} ))
  LAN_MAC=$(printf '%s:%02x' "${nat_mac%:*}" $(( (last + 1) & 255 )))
fi
echo "LAN card MAC: $LAN_MAC"

LAN_DEV=""; LAN_SVC=""; NAT_SVC=""
while IFS='|' read -r svc dev; do
  m=$(mac_of "$dev")
  [ "$dev" = en0 ] && NAT_SVC="$svc"
  [ "$m" = "$LAN_MAC" ] && { LAN_DEV="$dev"; LAN_SVC="$svc"; }
done < <(list_ports)

if [ -z "$LAN_DEV" ]; then
  echo "The LAN card isn't present. In WSM choose Settings > Network > LAN address, restart macOS, then run this again." >&2
  exit 3
fi
echo "LAN card: $LAN_SVC ($LAN_DEV)"

# 1. DHCP on the LAN card (the router gives the Mac its address)
run sudo -n networksetup -setdhcp "$LAN_SVC"
run sudo -n networksetup -setv6off "$LAN_SVC"          # IPv4 only: the Wi-Fi bridge can't carry IPv6

# 2. Service order: LAN first, so the internet goes through the router; NAT stays for WSM itself
if [ "$PREFER_NAT" = 0 ] && [ -n "$NAT_SVC" ]; then
  order=("$LAN_SVC" "$NAT_SVC")
  while IFS= read -r l; do
    s=$(echo "$l" | sed -E 's/^\([0-9*]+\) //')
    case "$s" in "$LAN_SVC"|"$NAT_SVC"|"An asterisk"*|"") ;; *) order+=("$s") ;; esac
  done < <(networksetup -listnetworkserviceorder | grep -E '^\([0-9*]+\) ')
  run sudo -n networksetup -ordernetworkservices "${order[@]}"
fi

# 3. Bonjour name: NAME.local answers on the LAN through mDNSResponder (already on)
if [ -n "$HOSTNAME_NEW" ]; then
  case "$HOSTNAME_NEW" in *[!A-Za-z0-9-]*|"") echo "Hostname: letters, digits and - only." >&2; exit 2 ;; esac
  run sudo -n scutil --set ComputerName "$HOSTNAME_NEW"
  run sudo -n scutil --set LocalHostName "$HOSTNAME_NEW"
  run sudo -n scutil --set HostName "$HOSTNAME_NEW"
  run sudo -n dscacheutil -flushcache
fi

# 4. Optional sharing
IFS=',' read -ra items <<< "$ENABLE"
for it in "${items[@]:-}"; do
  case "$it" in
    ssh) run sudo -n systemsetup -setremotelogin on ;;
    smb) run sudo -n launchctl enable system/com.apple.smbd
         run sudo -n launchctl load -w /System/Library/LaunchDaemons/com.apple.smbd.plist
         echo "Choose the folders to share in System Settings > General > Sharing > File Sharing." ;;
    "") ;;
    *) echo "unknown --enable item: $it" >&2 ;;
  esac
done

# Report
echo; echo "== Result"
sleep 2
echo "LAN address : $(ipconfig getifaddr "$LAN_DEV" 2>/dev/null || echo 'none yet (wait a few seconds, or check the router)')"
echo "Default route: $(route -n get default 2>/dev/null | awk '/interface:/{print $2}')"
echo "Bonjour name: $(scutil --get LocalHostName 2>/dev/null).local"
echo "Firewall    : $(/usr/libexec/ApplicationFirewall/socketfilterfw --getglobalstate 2>/dev/null)"
