# Networking: NAT, port forwards and a LAN address for the Mac

By default the Mac sits behind QEMU's user-mode NAT: it can reach the internet and your LAN, nothing
can reach it except what WSM forwards (`ssh` on 127.0.0.1:2222, the agent, file sharing). That is
the safe default and it needs no administrator rights. This page covers what to do when you want more.

Files & Network > Network in the Manager (Ctrl+K "network"), or `wsm net ...` on the command line, controls everything below.

![Manager > Files & Network > Network](media/networking/network-nat-light.png)

## Which option should I use?

Ranked for a Windows PC without a custom-signed kernel driver of our own. "Admin" means a one-time
elevated step that you run yourself; WSM never elevates.

| # | Option | Mac gets a LAN IP | Works over Wi-Fi | Needs | Status |
|---|---|---|---|---|---|
| 1 | **NAT + port forwards** (default) | no (reachable through the PC's IP and the forwarded ports) | yes | nothing | implemented, live changes via QMP |
| 2 | **LAN address via Npcap + `wsm-netbridge`** | yes (own DHCP lease) | Ethernet: yes. Wi-Fi: yes through MAC translation, IPv4 only | Npcap (signed by the Nmap project, installed once as admin) | implemented; not yet exercised against a real adapter, see "Tested" |
| 3 | QEMU `-netdev tap` + OpenVPN TAP-Windows adapter + a Windows bridge | yes | no (Windows' bridge does not carry Wi-Fi reliably) | TAP driver install and bridge setup, admin | not built in; QEMU supports it (`-netdev tap` is in this build) if you set it up by hand |
| 4 | Windows ICS / WinNAT in front of a TAP adapter | no (a second NAT, 192.168.137.x) | yes | admin, and it fights Hyper-V/WSL/VPN adapters | not worth it: it adds a second NAT layer and still isn't LAN-visible |
| 5 | Hyper-V external vSwitch | - | - | - | unusable: QEMU on WHPX cannot attach to a Hyper-V vSwitch |

Why not "QEMU talks to Npcap directly"? This QEMU 11.1 build has the netdev backends
`socket, stream, dgram, hubport, tap, user`: no pcap backend, and no vmnet (that is macOS-only).
So WSM runs its own small user-space forwarder, `wsm-netbridge.exe`, between QEMU's `dgram`
netdev (UDP on 127.0.0.1) and the adapter through Npcap. WSM ships no driver of its own.

### What works on this PC

`Get-NetAdapter` here shows **Wi-Fi (Intel AC 8260) up**, Ethernet 2 (Intel I219-V) **unplugged**, plus
Hyper-V, VirtualBox host-only, Bluetooth and Tailscale adapters (none of which can carry the Mac).

* **NAT + forwards: works.** Use this first.
* **LAN address over Wi-Fi: possible, with limits.** Wi-Fi access points accept frames only from the
  associated station's MAC, so the bridge sends the Mac's traffic with the PC's MAC and swaps it back
  on the way in (what VirtualBox does for Wi-Fi). IPv4 only. Routers with *client isolation* or *AP
  isolation*, hotel/guest networks and some enterprise Wi-Fi will not pass it. This PC cannot reach the
  Mac's LAN address from Windows itself (use `ssh wsm` or a forward from the PC).
* **LAN address over Ethernet:** the cleanest case (the Mac keeps its own MAC and shows up as its own
  host), once the cable is plugged in.
* Bridging to Hyper-V, VirtualBox, Bluetooth or Tailscale adapters is refused by WSM: they are not
  your real network.

## How "LAN address" is built

The NAT card (`net0`, PCI slot 3, `vm.toml [network]`) is never touched, because WSM's SSH, agent and
WebDAV file sharing depend on it. Choosing LAN address **adds a second card** and leaves the first as is:

```
macOS en0  virtio-net  slot 3  -netdev user,id=net0 ...                 (WSM's control path, unchanged)
macOS en1  virtio-net  slot 9  -netdev dgram,id=lan0 <-UDP-> wsm-netbridge <-Npcap-> PC adapter
```

The extra arguments are written to `vm.toml` `extra_args` only while the mode is *LAN address* and
removed again for NAT (`RuntimeHost::apply_profile`). If bridging cannot work at start (Npcap
missing, adapter gone, adapter not bridgeable) the Mac simply starts in NAT mode and Settings says why.
A dead bridge process never stops the Mac from starting: the UDP netdev does not need a peer.

Mode changes are saved at once and take effect at the Mac's **next start**. WSM never restarts the
Mac by itself: when a restart is pending, Settings shows "Restart macOS to apply".

## One-time setup for LAN address (you run it, as administrator)

```powershell
# Preview, no changes, no admin needed:
powershell -ExecutionPolicy Bypass -File scripts\Install-NetworkBridge.ps1 -DryRun -AllowFirewall
# Then in an elevated PowerShell (Run as administrator):
powershell -ExecutionPolicy Bypass -File scripts\Install-NetworkBridge.ps1 -AllowFirewall
```

What it does: opens the Npcap download page (the free edition has no silent installer, so you run it
yourself, defaults are fine) and, with `-AllowFirewall`, adds one inbound allow rule for WSM's
`qemu-system-x86_64.exe` on **Private** networks only. It creates no adapter or bridge and changes
no existing setting. It stops if it is not elevated.

Then in WSM: Files & Network > Network > **LAN address**, pick the adapter, **Restart macOS**. Optionally,
inside the Mac (it gives the LAN card DHCP, puts it first in the service order, and sets the Bonjour name):

```sh
scp src/wsm-guest/provision/wsm-network-setup.sh wsm:/tmp/
ssh wsm 'bash /tmp/wsm-network-setup.sh --hostname wsm-mac --enable ssh'      # add --dry-run to preview
```

The Mac is then `wsm-mac.local` on the LAN, advertises Bonjour/AirPlay services through
mDNSResponder, and can run SMB, Tailscale, LocalSend and dev servers that other devices reach directly.

## Port forwards (NAT mode and LAN mode)

Files & Network > Network > Port forwards, or:

```
wsm net forward list
wsm net forward add 8080:80 --label "dev server"     # this PC only:   127.0.0.1:8080 -> Mac :80
wsm net forward add lan:3000:3000                    # whole network:  <PC ip>:3000   -> Mac :3000
wsm net forward add udp/5353:5353
wsm net forward remove 8080
```

* Applied to the running Mac at once through QMP (`hostfwd_add net0 ...`, `hostfwd_remove net0 ...`),
  and replayed after every start. Stored in `runtime\config\network.json`.
* `lan:` binds 0.0.0.0, so Windows Firewall will ask to allow QEMU the first time (allow it on
  *private* networks) or run the setup script with `-AllowFirewall`.
* WSM's own ports (SSH forward, 17421, 17422, 4445, VNC) and duplicates are refused.
* **mDNS/Bonjour in NAT mode** is not reflected: other devices cannot discover the Mac by name behind
  NAT. LAN address mode gives real Bonjour; with NAT use the forwards and the PC's IP.


## Loopback ports: Mac dev tools that listen on localhost

Many Mac tools listen on `127.0.0.1` or `[::1]` only and print a `localhost:PORT` address you open on the
PC: `eas login`, Vite and Next.js dev servers, OAuth callbacks, the macbuild dashboard. QEMU's NAT forwards
reach the Mac's `10.0.2.15` address, so they can never see those listeners. WSM handles it itself:

* While the Mac runs, a small root helper there (`wsm_netwatch`, run by the daemon over one SSH connection) is told by the kernel's network-statistics channel (what `nettop` reads) when a TCP socket starts or stops listening, and pushes `LISTEN`/`UNLISTEN` lines to the PC. Nothing polls: a new listener is reported within ~30 ms of `listen()` and the daemon opens
  one `ssh -L` tunnel per port, so `http://localhost:PORT` on the PC reaches the Mac's listener (IPv4 or
  IPv6 loopback). The tunnel closes when the listener goes away. `wsm net loopback` lists them. The helper is part of the guest payload: the daemon runs `~/bin/wsmg netwatch` (which adds `sudo -n`; see docs/guest-bundle.md); an older payload without that subcommand is run directly from `~/bin/wsm_netwatch`. Every tunnel change is also pushed on `GET /api/events` (`state` events carry `loopback:[{port,state,note}]`); without it the daemon takes one `lsof` listing per connection (retried once a minute) and says nothing more is pushed. The helper ends by itself when the SSH connection closes.
* Only ports 1024 and up, not WSM's own, at most 24 at a time. Wildcard listeners (`*:PORT`) are tunnelled too (the helper reports them as scope `any`), except for macOS's own services (ControlCenter, rapportd, sharingd, Bonjour, Screen Sharing...) and WSM's own processes; a NAT forward still works as well.
* **Windows reserves port ranges** (`netsh interface ipv4 show excludedportrange protocol=tcp`; Hyper-V,
  WSL and Docker take 49xxx blocks). No program on the PC can listen on a reserved port, and `eas login` picks
  random ports in that range. Those show as *blocked*. For a browser redirect that cannot reach the Mac, copy the
  address the browser could not open and run `wsm net replay "<url>"` (`POST /api/net/replay`): the request is
  made from inside the Mac against `[::1]` and then `127.0.0.1`. Only localhost, 127.0.0.1, [::1] and 10.0.2.15
  addresses are accepted.
* Everything on the Mac's loopback becomes reachable from the PC's `127.0.0.1`; a file named
  `runtimeconfig
etwork-loopback-off` turns the tunnels off.

## Status and testing

`wsm net status` (or the Connection card) shows the mode in use, the Mac's NAT address, LAN
address and hardware address, gateway, DNS and Bonjour name, read-only over `ssh wsm`.
`wsm net test` (the **Test connection** button) pings the router and 1.1.1.1, resolves example.com
and fetches a page over HTTPS, all from inside the Mac; nothing is changed there.

## Troubleshooting

* **Mac has no LAN address:** Npcap installed? Adapter connected? `wsm net status`; check the bridge
  counters in Settings (frames out/in). On Wi-Fi look for AP/client isolation in the router.
* **Other devices cannot reach the Mac in NAT mode:** expected; add a forward (`lan:`), and allow QEMU in
  Windows Firewall.
* **The PC cannot reach the Mac's LAN address:** a limit of bridging over a single adapter. Use `ssh wsm`.
* **IPv6 on the LAN:** not carried (Wi-Fi translation is IPv4/ARP only; on Ethernet it passes).
* **Back out completely:** choose NAT and restart macOS; the extra card disappears from `vm.toml`.
  Uninstall Npcap from Apps if you no longer want it.

## Which NIC model does macOS 26 accept?

WSM keeps `virtio-net-pci`, which already works with this runtime. This QEMU build also offers
`e1000-82545em`, `e1000e`, `vmxnet3`, `igb`, `rtl8139` and `virtio-net`; whether macOS 26 ships
a driver for each was not tested here and nothing in WSM depends on it.

## Tested vs not

Tested: the pure logic (config parsing, forward rules and QMP strings, mode state machine,
adapter classification, MAC translation of ARP/DHCP/IPv4/mDNS frames; `tests/wsm_net_tests.cpp`),
that QEMU 11.1 on this PC accepts the `dgram` netdev with `virtio-net-pci` and exchanges
Ethernet frames with a loopback peer (scratch QEMU instance, no disk), that `hostfwd_add/remove`
through QMP behave as the code expects (recorded replies are in the tests), the daemon, CLI and
`wsm-netbridge` compile with MSVC, the UI flows against the mock (`tools/ui-mock`, since removed with the web Manager; the mock daemon is now `tools/mock-wsmd`).

Not tested: `wsm-netbridge` against a real adapter (Npcap is not installed on the development PC),
a real Mac on a LAN address, Wi-Fi MAC translation with a real access point, the live daemon
endpoints (the installed WSM was not replaced), `wsm-network-setup.sh` inside macOS.

## Wake on connect

A phone or another PC can open a port on the Mac while the Mac is frozen or off. `runtime\config\wake-ports` holds
lines `listen:target [Mac app]`, for example `3776:3775 T3 Code (Beta)`: `wsmd` listens on 127.0.0.1:`listen` (point
`tailscale serve` there), resumes a frozen Mac or starts a stopped one, opens the app if nothing answers behind the
forward `target`, and then passes the connection through. A browser that arrives meanwhile gets a "Waking the Mac" page that
reloads by itself. Any request or traffic keeps the Mac counted as in use for 10 minutes, so the idle freeze never
cuts a boot or a connected phone short.
