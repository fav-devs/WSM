# Rules for AI agents working in this repository

## One unified, centralized system: `wsmg`

All communication with the Mac goes through **`wsmg`**, the one multi-call tool in the guest payload
(`src/wsm-guest/wsmg/wsmg`, see `docs/guest-bundle.md`), and through the one compiled program with the macOS
permissions, **`wsm-agent`** (`wsmg agent MODE ...`). There is one entry point, one set of permissions and one
versioned payload.

- Every script, helper, daemon, CLI verb or tool that talks to the Mac must be a `wsmg` subcommand (or a
  `wsm-agent` mode that `wsmg` dispatches to). The Windows side calls `wsmg <subcommand>` over the existing
  exec/agent channel; it does not copy loose scripts into the guest or run its own ssh/osascript/CGEvent paths.
- Do not add a new standalone Mac helper, a separately signed binary with its own permission identity, a new
  LaunchAgent/LaunchDaemon outside the payload, or a one-off script that is run in the guest directly. Add a
  subcommand to `wsmg` or a mode to `wsm-agent` instead, ship it in the payload, and document it.
- New guest code is installed by the payload (`wsmg install`), not by hand-copying files into the Mac.
- Keep one set of TCC permissions: grants belong to `wsm-agent`, not to each new helper.

### Exceptions

An exception to the above is allowed only when it is a **must** (the thing cannot work through `wsmg` /
`wsm-agent`, for example code that has to run before the payload exists, such as first boot). Before adding one,
**stop and ask the user**, say why it is unavoidable, and wait for a yes. Do not decide it yourself. If the user
agrees, record the exception and the reason in `docs/guest-bundle.md`.

Approved exceptions:

- **macOS 27 first boot** (approved by the user): the macOS 27 build's `data` step (`wsmg macos27 build data`)
  writes a few files to 27's `/Library/WSM` and installs the `com.wsm.firstlogin` LaunchDaemon there, because 27 has
  no payload when it first starts. This is the same pattern as the 26 first-boot staging. See `docs/macos27.md` and
  `docs/guest-bundle.md`.

## Other standing rules

- Do not push to `main`; work on branches. Ask before posting issues or comments upstream.
- Never bypass UAC or elevate silently; the user runs admin steps.
- Never print or commit secrets (`api-token`, passwords, keys).
- Keep commits small, and end commit messages with the attribution line the tooling gives you.
