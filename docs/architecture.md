# Architecture

How WSM is put together: the processes on Windows, the virtual machine, the channels between them, where state
lives, and what is trusted. Feature pages go deeper; this page links to them.

```mermaid
flowchart TB
  subgraph Host["Windows (the user's account, no administrator rights needed)"]
    direction TB
    Manager["WsmManager.exe -> bin\winui\WsmManagerWinUI.exe<br/>WinUI 3 Manager"]
    CLI["wsm.exe (CLI, wsm mcp)<br/>wsmlaunch.exe (shortcuts, Add to WSM)"]
    Wsmd["wsmd.exe<br/>daemon, HTTP API 127.0.0.1:17421<br/>compositor, tray, hotkeys, streamer"]
    Dav["WebDAV share 127.0.0.1:17422<br/>(inside wsmd)"]
    Wsmfs["wsmfs.exe<br/>WSM Mac in Explorer"]
    Bridge["wsm-netbridge.exe<br/>(bridged mode only, Npcap)"]
    ReimsCtl["reims-ctl.exe<br/>VM owner"]
  end
  subgraph Qemu["qemu-system-x86_64.exe + WHPX"]
    direction TB
    Vgpu["reims-vgpu (Metal -> Vulkan)"]
    Devs["wsm-bus-pci, wsm-fs-pci<br/>(shared memory)"]
    Ports["user-mode NAT: SSH fwd, VNC :5915, QMP unix sockets"]
    subgraph Guest["macOS 26 guest"]
      Sshd["sshd (runtime account wsm)"]
      Helpers["wsm_winshot, wsm_apps, wsm-guest-agent<br/>Link Router, Companion (wsmg payload)"]
      Kexts["WsmBus.kext, WsmFsClient.kext"]
    end
  end
  Manager -->|HTTP| Wsmd
  CLI -->|HTTP| Wsmd
  Wsmd --> ReimsCtl --> Qemu
  Wsmd -->|"SSH (key auth)"| Sshd
  Wsmd -->|"ssh -L to :4445"| Helpers
  Wsmd -->|QMP, VNC| Ports
  Wsmd --> Devs --> Kexts
  Wsmfs -->|SFTP over SSH| Sshd
  Guest -->|"10.0.2.2:17422 + token"| Dav
  Bridge --- Qemu
```

## Host processes

| Process | Source | Role |
|---|---|---|
| `wsmd.exe` | `src/wsm-runtime/src/wsmd.cpp` | The daemon. Starts, pauses and stops the VM through `reims-ctl`. Serves the HTTP API. Runs the window streamer and the compositor (`src/wsm-compositor`: one Windows window per Mac window), the tray icon, global hotkeys, the WebDAV share, the app library jobs, snapshots, networking and the guest payload updater. |
| `WsmManager.exe` | `src/wsm-runtime` (launcher), `src/wsm-manager-winui` | Starts the Manager, `bin\winui\WsmManagerWinUI.exe`: a WinUI 3 app (.NET 9, Windows App SDK 1.7, Windows Community Toolkit) that talks to `wsmd` over HTTP. Password calls go through `wsm_manager_bridge.dll` (DPAPI), never over HTTP. |
| `wsm.exe` | `src/wsm-runtime/src/wsm_cli.cpp` | The command line: `wsm` (macOS shell), `wsm config`, `wsm desktop`, `wsm session`, `wsm snapshot`, `wsm net`, `wsm mcp`, ... ([mac-shell.md](mac-shell.md), [agents.md](agents.md)). |
| `wsmlaunch.exe` | `src/wsm-runtime` | Target of Start menu and taskbar shortcuts. Opens a Mac app, resuming the VM if needed. `--install` handles "Add to WSM" from Explorer ([app-library.md](app-library.md)). |
| `wsmfs.exe` | `src/wsm-files` | Mac home folder in Explorer via the Cloud Files API and SFTP ([mac-files.md](mac-files.md)). |
| `wsm-netbridge.exe` | `src/wsm-runtime` | Only in bridged networking: forwards frames between QEMU and a PC adapter through Npcap ([networking.md](networking.md)). |
| `reims-ctl.exe`, `reims-util.exe` | upstream (reims) | Own the VM definition (`vm.toml`), download macOS, build the OpenCore image, start QEMU. |
| `qemu-system-x86_64.exe` | upstream QEMU with reims-vgpu | The VM, accelerated by WHPX (TCG on Windows on ARM64). |

## Ports and sockets

Every listener WSM opens binds to the loopback address. Nothing is reachable from the network unless you add
a `lan:` port forward or turn on bridged mode.

| Port / socket | Bound to | Owner | Who uses it | Protection |
|---|---|---|---|---|
| TCP **17421** | `127.0.0.1` | `wsmd` | Manager, `wsm.exe`, `wsmlaunch.exe`, scripts | Loopback only. Requests carrying a web `Origin` other than localhost are refused (`local_origin` in `wsmd.cpp`) so a web page cannot drive it. No token: any program running on the PC can call it. |
| TCP **17422** | `127.0.0.1` | `wsmd` (`WebDavServer`) | macOS, at `http://10.0.2.2:17422/<token>/` through QEMU's NAT, mounted at `~/Windows` | A 32-hex-digit random token made once per PC (`runtime\config\share-token`). Off when `runtime\config\share-off` exists. Legacy path; the native shared folder is the faster route. |
| TCP **2222** (default) | `127.0.0.1` | QEMU host forward to the Mac's port 22 | `wsmd`, `wsmfs`, `wsm.exe`, `ssh wsm` | SSH key authentication with a per-PC ed25519 key. The port is `ssh_port` in `vm.toml`; if something else listens on 2222, WSM moves it to a free port (`ssh_port.hpp`). Clones get their own port. |
| TCP **5915** (VNC display `:15`) | `127.0.0.1` | QEMU | `wsmd` (Desktop mode framebuffer, fallback capture) | Loopback only. |
| `wsm-in.sock`, `qmp.sock` (Unix sockets in the VM folder) | file system | QEMU | `wsmd` (input events, pause/resume, screendump, port forwards) | File-system permissions of the WSM folder. |
| TCP **4445** inside the Mac | the Mac's loopback | `wsm_winshot serve` | `wsmd`, through an `ssh -L` tunnel | Reachable only through SSH. |
| Shared memory BARs | PCI devices in QEMU | `wsm-bus-pci`, `wsm-fs-pci` | WsmBus.kext (devices, memory balloon), WsmFsClient.kext | No network at all; only the VM and its host process. Bus memory is a named Windows section that `wsmd` maps too. |

`net_config.hpp` refuses port forwards that would collide with these ports.

## Where state lives

The WSM folder is the install directory (by default `%LOCALAPPDATA%\Programs\WSM`, chosen in the installer).

| Path | Contents |
|---|---|
| `bin\` | `wsmd.exe`, `wsm.exe`, `wsmlaunch.exe`, `WsmManager.exe`, `wsm_manager_bridge.dll`, `winui\` (the Manager, self-contained) |
| `runtime\reims-ctl\vms\wsm-default\` | The Mac: `vm.toml`, `disk.qcow2` (restore points live inside it), `OVMF_VARS.fd`, `opencore.qcow2`, QMP sockets |
| `runtime\config\` | WSM's settings. `wsm.toml` and `wsmfile-journal.json` ([wsmfile.md](wsmfile.md)); `apps.json`, `app-library.json`, `hidden-apps.txt` ([app-library.md](app-library.md)); `link-rules.json`, `notifications.json`; `hotkeys.json`, `desktop-hotkey`, `desktop-options.json`; `host-usage`, `resource-profiles.json`; `network.json`; `devices.json`, `usb-choices.json`; `full-session.json`; marker files such as `share-off`, `auto-start`, `no-autopause`, `idle-shutdown`, `companion-off` |
| `runtime\config\guest\` | The runtime's SSH key (`id_ed25519`, restricted to your Windows account) and the runtime account's password (used for macOS auto-login) |
| `logs\` | `runtime.log`, `window-stream.log`, `provision.log`, `agent-activity.jsonl` (agent calls; typed text is never logged) |
| `guest\` | The guest payload (`wsm-guest.json`, `wsm-guest-<ver>.zip`) installed into macOS by `wsmd` |

## Guest components

| Component | Where in macOS | Role |
|---|---|---|
| Runtime account `wsm` | `/Users/wsm`, signed in at boot | Runs the Mac apps shown on Windows. Created at first boot ([unattended-setup.md](unattended-setup.md)). |
| `wsmg` and the payload | `~/Library/Application Support/WSM/guest/<ver>`, `~/bin/wsmg` | One multi-call tool and one versioned payload with `current`/`previous` for rollback ([guest-bundle.md](guest-bundle.md)). |
| `wsm_winshot` | LaunchAgent in the Aqua session | Per-window capture, text input and Accessibility window placement ([per-window-capture.md](per-window-capture.md), [window-resize.md](window-resize.md)). |
| `wsm_apps`, `wsm-guest-agent` | LaunchAgents | Running apps, menu bar, drags, clipboard, notifications and links as line protocol to the host ([guest-host-protocol.md](guest-host-protocol.md)). |
| WSM Link Router, WSM Companion | apps in the payload | Link handoff ([link-router.md](link-router.md)); a menu-bar view of Windows ([companion.md](companion.md)). |
| WsmBus.kext, WSM Audio plug-in | loaded through OpenCore, SIP on | Shared-memory channels for devices ([wsm-bus.md](wsm-bus.md), [virtual-devices.md](virtual-devices.md)), and the memory balloon. |
| `wsm-memd` | root LaunchDaemon, installed by `wsmg memory` | Adaptive memory: reads macOS's memory use once a second and sets the balloon so macOS keeps what it uses plus headroom ([adaptive-memory.md](adaptive-memory.md)). |
| WsmFsClient.kext | loaded through OpenCore, manual install | The native shared folders at `/Volumes/Windows` ([native-storage.md](native-storage.md)). |

## Security model

**Trusted:** your Windows account and everything running in it; the macOS guest's runtime account, which WSM
controls over SSH. **Not trusted:** web pages in any browser on the PC, other machines on the network, and data
coming from the Mac (lines from the guest are parsed with limits; links and launch requests are checked against
allowlists before Windows acts on them).

- **Loopback only.** The daemon, the WebDAV share, the SSH forward and VNC bind to `127.0.0.1`. The Mac is behind
  QEMU's NAT unless you choose bridged mode or add a `lan:` forward.
- **Browsers are kept out.** The daemon sends `Access-Control-Allow-Origin: *` for local tools, so it refuses any
  request whose `Origin` is a web site. The `/api/config/*` and `/api/library/*` endpoints check this too.
- **Local programs are trusted.** The HTTP API has no token. Any program running on the PC can call it, as it could
  run `wsm.exe`. Treat the PC as the security boundary.
- **Keys and passwords.** WSM logs in to macOS with an SSH key made on your PC; it is never shipped and its file is
  restricted to your Windows account. The runtime account's password is stored in `runtime\config\guest\password`,
  because macOS auto-login needs it. The full-session password is encrypted with DPAPI and can only be revealed by the
  Manager, never through the HTTP API. The WebDAV token is in `runtime\config\share-token`.
- **No secrets in configuration.** `wsm.toml` rejects any key that looks like a password, token, secret or private
  key, and any PEM block ([wsmfile.md](wsmfile.md)).
- **`sudo -n` only.** First-boot provisioning gives the runtime account passwordless sudo
  (`/etc/sudoers.d/<user>`). Guest scripts call `sudo -n` (non-interactive), so they fail cleanly instead of
  prompting, and never type a password into `sudo`.
- **Privacy grants.** Screen Recording, Accessibility and Full Disk Access go only to WSM's own helpers, signed with a
  stable identity, during one boot with SIP relaxed, then restored ([unattended-grants.md](unattended-grants.md)).
- **Agents.** `wsm mcp` tools sit behind switches in the Manager. Power and snapshot tools are off by default, and
  every call is logged ([agents.md](agents.md)).
- **No telemetry.** WSM sends nothing about you or your PC anywhere. Its own network traffic is the macOS download
  from Apple during setup, a daily update check against GitHub, and the app downloads you configure.

## Further reading

- [guest-host-protocol.md](guest-host-protocol.md): the line protocol between guest helpers and `wsmd`.
- [wsm-bus.md](wsm-bus.md): the shared-memory transport.
- [native-storage.md](native-storage.md): why the shared folder is a kext plus a shared-memory device.
- [windows-integration-roadmap.md](windows-integration-roadmap.md): every integration item and its state.
