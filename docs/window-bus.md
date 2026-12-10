# Window pictures over the WSM bus (no ssh tunnel)

Status: **draft, tested on Linux only.** Nothing here has run on a Mac or on Windows. The host and guest cores are
covered by `tests/bus/wsm_window_bus_guest_tests.cpp`, which passes under ASan/UBSan and TSan. The Windows code
passes a MinGW syntax check. The Mac relay passes a Linux syntax check only (no macOS SDK here).

## Why

In window mode, `wsm_winshot` (the guest helper) captures each Mac window and the host draws it in a Windows window
([window-mode-resize.md](window-mode-resize.md)). Until now every picture crossed an ssh tunnel:

- helper → loopback TCP → sshd (encrypt) → virtual NIC → QEMU → ssh.exe (decrypt) → loopback TCP → wsmd.

That costs a copy at every hop, encryption of pixels that never leave the PC, and an ssh process to manage. LZ4
(PROTO 3) shrank the bytes but not the path.

The [WSM bus](wsm-bus.md) already gives the Mac and wsmd shared memory with doorbells. This channel puts the same
winshot byte stream into a bus ring, so pictures go:

- helper → loopback TCP → **wsm-winbus** → shared memory → wsmd.

There is no encryption, no network stack between the two machines, and no ssh process.

## Design: a transport swap, nothing else

The channel carries the **existing** wsm_winshot serve protocol (`winshot_protocol.hpp`) byte for byte:

- frames (formats 0–4, LZ4 included);
- `HELLO`, `STAT` and `PLACE` answers;
- the host's command lines (`PROTO`, `SUB`, `FULL`, `PLACE`, `TYPE`, `STATS`…).

So:

- the helper is **unchanged**. A small relay, `wsm-winbus`, opens the bus channel and connects to the helper's
  usual `127.0.0.1:4445`;
- the host's `FrameDecoder`, slots, PLACE handling and stats are **unchanged**. `WinshotClient` gets one more way
  to read and write the same bytes.

This keeps the risk small. Once the path has been measured, a later step can have the helper write into the ring
directly, which saves the loopback hop.

### Contract (the shared headers)

- `wsm_bus_proto.h`: new class `WSMBUS_CLASS_WINDOW = 7`. This is the only change to the shared enum; it adds a value.
- `wsm_bus_devices.h`: new `wsmbus_window_desc` (descriptor), `wsmbus_window_open` (OPEN params), and two frame
  types:

| Frame | Direction | aux | Payload | Meaning |
|---|---|---|---|---|
| `WIN_RESET` | h2g | session | none | A new host session begins. The relay drops any older helper connection. |
| `WIN_BYTES` | h2g | session | command bytes | Written to the helper. The first bytes of a session open the connection. |
| `WIN_BYTES` | g2h | session | helper output | Fed to the host's FrameDecoder. |
| `WIN_RESET` | g2h | session | none | The relay's helper connection for that session ended, or could not open. |

- A frame whose `aux` is not the receiver's current session is stale and is skipped. That is how a new session
  never sees half a picture from the old one.
- **Both directions are reliable.** Producers wait for room and never drop, because a partial frame (format 2/4)
  needs its base. A picture larger than the ring simply goes through in pieces.
- Rings: 64 KiB h2g, 16 MiB g2h. The channel is announced last, so on a BAR1 that is full after audio and camera
  the announcement fails and ssh is used.

### Host (wsmd)

- `include/wsm/devices/window/window_link.hpp`: `window::Link`, portable C++ (no Windows API).
  - The bus thread calls `attach` (on OPEN), `detach` (on CLOSE) and `on_data` (doorbell for this channel).
  - `WinshotClient` calls `begin()` for a session, then `read()` and `write()`.
  - The rings are only touched under the link's mutex, so `detach()` never races a reader.
- `devices/device_host.cpp`: `Kind::Window`. It announces "WSM Windows" whenever the bus is up, unless
  `WSM_WINDOW_BUS=0`. On OPEN it attaches the link; on CLOSE (and when the bus goes down) it detaches it.
  - The Devices status shows `windows (bus): open, N sessions, M MB from the Mac`.
- `winshot_client.cpp`: the per-connection code moved into `session(in)`; `send_line` goes through `out_`.
  `run()` tries, in order:
  1. **Bus**, when the window channel is open. On the first look it waits up to 1.5 s for the relay.
  2. **ssh**, as before.

  Three bus sessions in a row without a `HELLO` give ssh one round, then the bus is tried again.
  `WSM_WINSHOT_BUS=0` forces ssh. The status line says `via=bus` or `via=ssh`.

### Guest (Mac)

- `src/wsm-guest-agent/window/wsm_winbus_core.c`: the relay without the Mac parts (C11, POSIX threads and sockets).
  - The **up** thread is the only g2h producer. It reads the helper's socket into `WIN_BYTES`, and it sends every
    `WIN_RESET`.
  - The **down** side is the only h2g consumer. It starts sessions, connects on a session's first bytes, and writes
    commands to its own `dup` of the socket, so it never touches the g2h ring.
  - Keeping one producer per ring avoids a three-way wait. See the comment at the top of the file.
  - The connection is lazy (made on the first bytes, not at OPEN). While the host still uses ssh, the relay does not
    take the helper's single client slot.
- `wsm_winbus_mac.c`: the `wsm-winbus` binary (libwsmbus).
  - `wsm-winbus run [--port 4445]` waits for the bus and the device, opens the channel, and relays it. It reopens
    the channel after a close and backs off when there is no bus.
  - `wsm-winbus status` prints one line.
- `com.wsm.winbus.plist`: a LaunchAgent in the Aqua session, like `com.wsm.winshot`. Turn it on with
  `wsmg agents enable winbus`.
- `bus/kext/WsmBusPCI.cpp`: `userClassAllowed` now accepts `WSMBUS_CLASS_WINDOW`, so a user process may open it. It
  is **not** root-only: window pictures are what the logged-in user already sees.
- `wsmbusctl list` names the class `window`.
- Build: `build-all.sh` target `wsm-winbus`. The guest bundle now carries `window/*` and `wsm_bus_devices.h`.

## Files

- **Contract:** `src/wsm-runtime/include/wsm/bus/wsm_bus_proto.h`, `wsm_bus_devices.h`.
- **Host:** `include/wsm/devices/window/window_link.hpp` (new), `src/devices/device_host.cpp`,
  `include/wsm/winshot_client.hpp`, `src/winshot_client.cpp`.
- **Guest:** `src/wsm-guest-agent/window/` (new: `wsm_winbus_core.{c,h}`, `wsm_winbus_mac.c`,
  `com.wsm.winbus.plist`), `bus/kext/WsmBusPCI.cpp`, `bus/wsmbusctl.c`, `build-all.sh`, `src/wsm-guest/wsmg/wsmg`
  (agent `winbus`), `scripts/build-guest-bundle.py`.
- **Tests:** `tests/bus/wsm_window_bus_guest_tests.cpp` (new), `tests/bus/run.sh`.

## Tests (Linux: `sh tests/bus/run.sh`)

`wsm_window_bus_guest_tests` wires the host `Link` to the guest relay over real rings. A socketpair and a fake
helper stand in for `wsm_winshot`. It checks:

- a whole session (HELLO, 8 pictures of 300 KiB each through a 64 KiB ring, PING/PONG) arrives in order with
  correct pixels, using reads smaller than a ring frame;
- when the helper hangs up, the host read returns −1 and writes are refused; the next session reconnects;
- a new session replaces an open one: the old stream's bytes never reach the new decoder;
- when the helper is not running, the session ends within a second instead of hanging;
- the host link alone skips stale and unknown frames, reads a large frame in pieces, and `detach()` wakes a waiting
  reader;
- host commands larger than the h2g ring go through while the guest drains.

The test was run 25 times under TSan with no races and no failures.

## How to try it on the PC (not done here: no VM)

1. Rebuild wsmd. Rebuild WsmBus.kext with the new class gate, then reinstall it (as in [wsm-bus.md](wsm-bus.md)).
2. In the guest, run `wsmg build` (or `build-all.sh --only wsm-winbus`), then
   `wsmg agents enable winbus`. Keep `winshot` enabled: the relay talks to it.
3. Start window mode. `logs\window-stream.log` must say `winshot: connecting through the WSM bus (no ssh tunnel)`,
   followed by the helper's `HELLO`. `wsm window-stats` lines must say `via=bus`.
4. Compare with `set WSM_WINSHOT_BUS=0` (ssh), using the same drag test as in
   [window-mode-resize.md](window-mode-resize.md#how-to-verify-on-the-pc). `transfer` and fps are the numbers to
   watch.
5. Fallback. Run `wsmg agents disable winbus` while windows are open. Within a few seconds the host must go back to
   ssh (`connection lost, retrying`, then the ssh path).

## Known limits / next steps

- **Loopback hop in the guest.** The helper still writes to TCP and the relay copies the bytes. The next step is for
  `wsm_winshot` to write straight into the ring (`wsm_winbus_core` would become its transport).
- **No switch while ssh is connected.** A session that started over ssh stays on ssh until it drops. The bus is then
  preferred.
- **Up-side waits poll.** When g2h is full, the relay's up thread sleeps 0.5 ms and retries. The down thread owns
  `wsmbus_client_wait`, and two waiters on one channel would steal each other's wakeups.
- **One process-wide link** (`window::link()`): wsmd runs one VM, and one `WinshotClient` uses it.
