# Branding

## Name

The project is called **WSM**, short for **Windows Subsystem for macOS**. Use "WSM" in running text after the
first mention. Write it in capitals; do not write "Wsm" or "W.S.M.".

- Executables and folders keep their current names (`wsmd.exe`, `wsm.exe`, `WsmManager.exe`, `runtime\config`).
- Mac-side names are `wsmg`, WSM Companion, WSM Link Router, WSM Speakers / WSM Microphone.
- Do not use Apple or Microsoft logos, or present WSM as made or endorsed by either company. "macOS", "Mac" and
  "Xcode" are Apple's marks; "Windows" is Microsoft's. Use them only to describe what WSM works with.
- Credit the upstream projects by name: reims-vgpu, metal2vulkan, QEMU, OpenCore, EDK2, and mxhm11cr/WSM as the
  project this one started from ([NOTICE](../NOTICE), [THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md)).

## Logo and assets

| Asset | Path |
|---|---|
| App icon, PNG sizes 16-1024 | `assets/brand/wsm-<size>.png` |
| Vector logo | `assets/brand/wsm-logo.svg` |
| Windows icon | `assets/brand/wsm.ico` |
| Tray icons | `assets/brand/wsm-tray*.png`, `wsm-tray.svg` |
| README badges | `assets/branding/*-badge.svg` |
| Social preview (1280x640) | [`docs/media/social-preview.png`](media/social-preview.png) (logo plus text set in Inter, SIL Open Font License) |

The logo is two stacked windows on a blue tile: a Mac window in front of a Windows window. Keep it on its tile;
do not recolour, stretch or add effects. Logo explorations are in `docs/media/logo-*.png` for reference only.

## Naming collision risk (for the owner)

This repository and its upstream, [mxhm11cr/WSM](https://github.com/mxhm11cr/WSM), use the same name, the same
logo family and, today, the same release identifiers. That causes real confusion:

- Users cannot tell which project an issue, download or screenshot belongs to.
- The built-in updater used to read upstream's releases. It now follows `fav-devs/WSM` (winget id `fav-devs.WSM`),
  so the first release here must be published on this repository (and a winget manifest under that id, if wanted).
- **The installer uses the upstream `AppId`** and `AppPublisher=mxhm11cr` (`packaging/wsm-setup.iss`). Installing one
  project's installer over the other replaces it.
- Both start at version 0.2.6, so version numbers alone do not say which build someone runs.

Whatever the name, these identifiers should become this project's own before its first release (a code and
packaging change, not part of this documentation pass).

## Alternative names (owner decision; nothing has been renamed)

Keeping **WSM** is reasonable: the code, the CLI (`wsm`), paths and docs all use it, and renaming costs a lot. If
the owner wants a distinct name, these avoid Apple and Microsoft marks. Search trademarks, GitHub, winget and the
Microsoft Store before choosing; that search was not done here.

1. **Keep WSM, distinguish everything else.** Use the WSM name with this repository's own installer `AppId`,
   publisher, winget id, update channel, version line (for example start at 0.3.0) and a one-line note
   "started from mxhm11cr/WSM" in the README. Lowest cost; the collision remains in search results and conversation.
2. **Seam.** It names what the project is about: the seam where Windows and macOS meet (windows, files, links,
   devices). It is short, works as a command (`seam`), and does not imply a product of Apple or Microsoft. Risk: a
   common English word, likely used by other software.
3. **Tandem.** Two systems working side by side, which describes per-app windows well, and a CLI name that reads
   naturally (`tandem open Safari`). Risk: crowded; several existing products use it.

A note on the long name: "Windows Subsystem for ..." echoes Microsoft's WSL and WSA naming. That makes the
purpose obvious, but it can read as a Microsoft product. If the owner renames, consider dropping the long form too.

## GitHub repository checklist (owner TODO)

- [ ] **Description:** "Mac apps in their own windows on Windows: a background macOS runtime with a native Manager,
      Explorer and Start menu integration, snapshots and a declarative wsm.toml."
- [ ] **Website:** leave empty, or point it to the README.
- [ ] **Topics:** `macos`, `macos-vm`, `windows`, `windows-11`, `virtualization`, `qemu`, `whpx`, `opencore`,
      `vulkan`, `winui3`, `dotnet`, `cpp`. Avoid `hackintosh`: it suggests Apple hardware emulation for its own sake.
- [ ] **Social preview:** Settings > General > Social preview: upload `docs/media/social-preview.png`.
- [ ] **Releases:** tags `vX.Y.Z`, title "WSM X.Y.Z", asset `WSM-Setup-X.Y.Z.exe` plus SHA-256. Choose a version line
      that cannot be mistaken for upstream's (for example start at 0.3.0). Update the installer `AppId` and publisher
      first (see above). The updater already reads this repository's latest release.
- [ ] **Discussions:** enable for questions and show-and-tell; keep Issues for reproducible bugs.
- [ ] **Issue templates:** `.github/ISSUE_TEMPLATE` now points to this repository's SUPPORT.md and security advisories.
      Decide whether to keep the upstream Discord link in `config.yml`, SUPPORT.md and the README, or create a server.
- [ ] **Security:** Settings > Code security > enable **Private vulnerability reporting**, which SECURITY.md relies on.
- [ ] **CODEOWNERS:** `.github/CODEOWNERS` still names `@mxhm11cr`; replace it with this repository's maintainers.
- [ ] **Default branch:** `main` is still upstream's 0.2.6 release. Decide whether `feature/all` becomes `main` (or is
      merged into it) before the first release, and update the CI trigger (`.github/workflows/ci.yml` runs on `main`).
- [ ] **Branch protection** on the default branch: require the CI checks and a review.

## Detach from the upstream fork network (owner TODO)

GitHub shows this repository as "forked from mxhm11cr/WSM". Only GitHub Support can remove that link; there is no
setting for it. Steps:

1. Make sure you no longer need pull requests between the two repositories. After detaching, you cannot open pull
   requests to or from the upstream repository, and its forks stop appearing in this repository's network graph.
2. Note anything that refers to the fork relationship (contributors' forks of this repository stay with it).
3. Open <https://support.github.com/contact> while signed in as an owner or admin of `fav-devs/WSM`.
4. Choose the request about forks: "Detach a fork" / "leave the fork network" (GitHub's support assistant may offer
   to do it directly). Name the repository: `fav-devs/WSM`.
5. Use a short reason, for example: "This repository has become an independent project with its own releases;
   please detach it from the mxhm11cr/WSM fork network. We keep all attributions and license notices."
6. When GitHub confirms, check that the repository page no longer shows "forked from", then update the repository
   description and topics if needed.

Detaching changes nothing in the code or history, and it does not change the license obligations: the Apache-2.0
NOTICE and the attributions to mxhm11cr/WSM and every third-party project stay.
