# Faster local EAS builds: archive and runtime-version caches, `.easignore` generator

A local EAS build (`eas build --local`, run in the Mac guest by MacBuild) does two slow things before the
native build starts:

1. **"Compressing project files"**: about 45 s on a monorepo with 12.9k tracked files and a 141 MB git pack.
2. **`expo-updates runtimeversion:resolve`**: about 10–15 s with `runtimeVersion: { policy: "fingerprint" }`.

eas-cli runs these two steps one after the other. The tools in [`src/wsm-guest/eas/`](../src/wsm-guest/eas)
shorten both. They also generate a safe `.easignore` for one app of a workspace. They ship in the guest
payload and run as `wsmg eas ...`.

| Piece | What it does | On |
|---|---|---|
| [`wsm-eas-preload.cjs`](../src/wsm-guest/eas/wsm-eas-preload.cjs) | Loaded into eas-cli with `NODE_OPTIONS=--require=...`. Wraps two eas-cli functions; eas-cli's files are not edited | `WSM_EAS_ARCHIVE_CACHE=1`, `WSM_EAS_RV_CACHE=1` |
| [`lib/archive.cjs`](../src/wsm-guest/eas/lib/archive.cjs) | Builds the project archive incrementally (below) | with the preload |
| [`lib/runtime.cjs`](../src/wsm-guest/eas/lib/runtime.cjs) | Caches `runtimeversion:resolve` (below) | with the preload |
| [`lib/easignore.cjs`](../src/wsm-guest/eas/lib/easignore.cjs) | `.easignore` from the workspace graph, with dry run and checks | `wsmg eas easignore` |
| [`wsm-eas.cjs`](../src/wsm-guest/eas/wsm-eas.cjs) | Command line: `env`, `easignore`, `archive`, `bench`, `rv-inputs`, `timings`, `cache` | `wsmg eas` |

Everything targets eas-cli 28 (checked against 28.3.1) and needs Node 18 or later. With any other eas-cli
major version the preload does nothing and says so. `WSM_EAS_ANY_VERSION=1` overrides that; rerun the
equivalence tests against that version first (see [Tests](#tests)).

## Turning it on in MacBuild

MacBuild lives outside this repository (`~/.macbuild/bin/macbuild`), so its change is the snippet below. Put it
where MacBuild starts `eas build --local`, after `EAS_LOCAL_BUILD_WORKINGDIR` is set:

```sh
# WSM pre-stage caches (docs/eas-prestage.md): preload + both caches, only if the payload is installed
if command -v wsmg >/dev/null 2>&1 && wsmg eas env >/dev/null 2>&1; then
    eval "$(wsmg eas env --shell)"            # NODE_OPTIONS, WSM_EAS_ARCHIVE_CACHE=1, WSM_EAS_RV_CACHE=1
    # export WSM_EAS_ARCHIVE_OVERLAP=1        # optional: archive in the background during runtimeversion (below)
    # export WSM_EAS_RV_CACHE=verify          # first week: run expo-updates every time, log whether the cache agreed
fi
```

`wsmg eas env` prints:

```
NODE_OPTIONS=--require="/Users/me/Library/Application Support/WSM/guest/0.3.0/src/wsm-guest/eas/wsm-eas-preload.cjs"
WSM_EAS_ARCHIVE_CACHE=1
WSM_EAS_RV_CACHE=1
```

The path is in double quotes because it has a space; that is Node's syntax for quoting inside `NODE_OPTIONS`.
Other options already in `NODE_OPTIONS` are kept, and running `env` twice does not add the preload twice.

The preload removes itself from `NODE_OPTIONS` as soon as it loads. So the build plugin, Gradle, Xcode and the
expo CLIs started by eas-cli do not load it. `--fast`, the fixed work directory and the pinned plugin path are
not affected. If anything goes wrong inside a cache, eas-cli's own code runs instead. The reason is logged as
`[wsm-eas] archive cache not used (...)` or `runtimeversion cache not used (...)`.

To turn it off, unset the variables, or set `WSM_EAS_ARCHIVE_CACHE=0` or `WSM_EAS_RV_CACHE=0`.

## What eas-cli puts in the archive (eas-cli 28)

From `build/utils/repository.js` and `vcs/clients/git.js`, with `requireCommit: false` (the default):

1. `git clone --no-checkout --no-hardlinks --depth 1 file://<repo root>`. The root is `git rev-parse
   --show-toplevel`, which is the real path (`/private/var/...` for `/var/...` on macOS, and the target of a
   symlinked project directory), and on Windows the URL is `file:///C:/...`. The URL becomes the clone's
   `remote.origin.url`, so the cache clones from the same one. The clone has no working tree and no index, so
   only its `.git` reaches the archive.
2. `fs.cp(<repo root>, <clone>)` with eas-cli's `Ignore` as the filter. `.git` and `node_modules` are always
   skipped. Then every `.gitignore` applies, or only `.easignore` if that file exists.
3. `tar.create({ gzip: true, portable: true, prefix: "project" })` of the result. The build plugin then copies
   it, runs `tar -zxf --strip-components 1`, and runs `chmod -R u+rwX` (`@expo/build-tools`,
   `common/projectSources.js`).

Some consequences:

- **Untracked files that are not ignored are packed in git mode too.** Step 2 copies the working tree, not
  git's index. So `EAS_NO_VCS=1` does not add untracked files on eas-cli 28 (the tests check this against
  eas-cli 28.3.1).
- What `EAS_NO_VCS=1` changes is that there is no step 1: no clone and no `.git` in the archive. That is the
  ~16 s it saved. It also drops the commit hash from the build metadata. And it changes how
  `isFileIgnoredAsync` decides whether `ios/`/`android/` are ignored, which eas-cli uses to choose between the
  managed and generic workflow. Leave it off; the archive cache below makes step 1 free when HEAD has not moved.
- A tracked file that a `.gitignore` matches is **not** packed (step 2 filters the working tree). It is only in
  `.git`.
- A `dir/` rule leaves an empty `dir` behind: the `ignore` package does not match the directory itself without
  its trailing slash, so `fs.cp` creates it and then skips its contents.

Measured on a synthetic monorepo with 13.6k tracked files, a 107 MB pack and 213 MB in the archive, on a
4-core Linux container. These are not Mac guest numbers:

| Step | Time |
|---|---|
| eas-cli 28.3.1 `makeProjectTarballAsync`, git mode | 12.1 s |
| same, `EAS_NO_VCS=1` | 8.2 s |
| `git clone --no-checkout --depth 1` alone | 1.2 s (`.git` = 108 MB, then tar+gzip of it ≈ 3 s) |

## The archive cache

The preload replaces `makeProjectTarballAsync` with a version that produces the same archive contents:

- **`.git` part** (git mode only, and only when `.easignore` does not ignore `.git`). It is cloned with the same
  command, once per key, and kept as a ready gzip member. The key is made of: HEAD, the HEAD ref, the root path,
  the git version, and the git config of every scope. A new commit means one new clone; the clone runs while
  the working tree is being walked.
- **Working-tree part.** It is walked like `fs.cp`, with **eas-cli's own `Ignore` object**, so the file set is
  exactly eas-cli's. Sorted entries are cut into chunks (about 64 entries each, or 16 MB; each file of 8 MB or
  more gets a chunk of its own). Cuts fall at path-hash boundaries, so adding or removing a file moves only the
  cuts next to it.
- **Chunk keys.** Each chunk is one gzip member, cached under the hash of its entries' path, type, mode, size,
  mtime, ctime, inode and link target. A changed, added or removed file rebuilds only its chunk. Chunks of
  already-compressed files (`.pack`, images, video, archives) are stored without compression.
- **Assembly.** The archive is the members concatenated, plus a final member with the tar end blocks. gzip
  readers treat concatenated members as one stream: `tar -zxf` (bsdtar and GNU tar), `gzip -d`, and Node's
  zlib. If no member changed, the previous archive is handed out as a hard link. The build plugin deletes its
  copy afterwards, and the cache keeps its own.
- **Exit.** The preload prints `✔ Compressed project files 790ms (140 MB) [wsm-eas cache]` and a
  `[wsm-eas] archive ...` line with the breakdown.

Same repository as the table above, same machine (`wsmg eas bench`):

| Run | Time | |
|---|---|---|
| eas-cli 28.3.1 | 12.1 s | 212.6 MB |
| cache, cold (empty cache) | 2.9 s | gzip level 1, 4 chunks at a time, packs stored |
| cache, warm (nothing changed) | 0.37 s | 221/221 chunks reused, `.git` cached |
| cache, one file changed | 0.66 s | 220/221 chunks reused |
| with the generated `.easignore` (below): eas-cli / cache cold / warm | 9.2 s / 2.1 s / 0.27 s | 161 MB |
| plus `--exclude-git`: eas-cli / cache cold / warm | 7.5 s / 2.0 s / 0.31 s | 55 MB |

A warm run still walks and `lstat`s every file the archive holds (about 0.3 s for 13.6k files here). That is
what makes it safe without trusting git: untracked files count too.

Run the same comparison on the real repository in the guest; this changes nothing in the repository:

```sh
wsmg eas bench --root ~/code/monorepo                  # eas-cli vs cold vs warm, throw-away cache
wsmg eas bench --root ~/code/monorepo --touch apps/mobile/App.tsx   # also: after touching one file's mtime
```

### Overlap (optional)

eas-cli builds the archive, *then* resolves the runtime version. The two steps are independent. With
`WSM_EAS_ARCHIVE_OVERLAP=1`, and only when `--local` is on the eas command line, the preload returns the
archive's path at once, finishes the archive in the background, and makes `runLocalBuildAsync` wait for it
before the build plugin starts. On a cache miss, this hides the shorter of the two steps.

### Not cached (eas-cli's own code runs)

- `requireCommit: true` in `eas.json`. The archive is then a checkout of HEAD; this could be cached per HEAD,
  but it is not implemented.
- A path that is not a file, directory or symbolic link (a socket, a FIFO). eas-cli fails on these too.
- A file that changes size while it is being archived. That is an error here and eas-cli runs instead.

### Where it differs from eas-cli's archive

- File mtimes are the source files' mtimes. eas-cli's are the time of its copy.
- Tar headers are ustar with pax records for long or non-ASCII names, and the gzip stream has several members.
  Both extract the same with `tar -zxf`. The tests compare extracted trees, not bytes.
- Files whose mtime or ctime is within 2 s of the scan go into the archive but not into the cache
  (`WSM_EAS_RACY_MS`). Without this, a file written twice within the same timestamp tick could be served stale
  later.

### Limits of a stat-based key

A chunk is reused when size, mtime, ctime and inode are all unchanged. User tools cannot set ctime. So a stale
chunk needs a content change that keeps the size and happens when the guest clock has gone backwards to the
exact same nanosecond. `WSM_EAS_ARCHIVE_CACHE=verify` keys chunks on file contents instead (every file is
read, nothing is compressed again). Use it to rule this out.

The cache holds the same bytes as the archive, including untracked `.env` files, which eas-cli packs too. It is
created owner-only (`0700`) under `~/Library/Caches/WSM/eas-prestage/p-<hash of root>/`. It keeps the members
of the last three archives and removes the rest after each new archive. `wsmg eas cache --clear` empties it.

## The runtime-version cache

The preload wraps eas-cli's `expoUpdatesCommandAsync`, only for `runtimeversion:resolve`. The key holds what
the command reads, as far as it can be named:

- the arguments (platform, workflow, `--debug`), the working directory and project directory, the Node version,
  and the expo-updates, `@expo/fingerprint` and expo versions;
- `app.json`, `app.config.{js,ts,mjs,cjs}` and the local files those import (followed recursively),
  `package.json`, every `.env*` in the app directory, `.fingerprintignore`, and `fingerprint.config.*`
  (contents);
- the workspace root's `package.json`, lockfiles (pnpm, yarn, npm, bun), `pnpm-workspace.yaml`, `.npmrc`,
  `.yarnrc.yml` and `.pnpmfile.cjs` (contents);
- install markers: `node_modules/.modules.yaml`, `.package-lock.json`, `.yarn-state.yml`, `.yarn-integrity`,
  `.pnpm/lock.yaml`, and `node_modules` itself (lstat data);
- every environment variable, keyed with an HMAC under a random per-machine salt. The cache stores no values,
  and no plain hashes of them. Variables that change on every run are left out: `PWD`, `SHLVL`, terminal and
  ssh session variables, `XPC_*`, `NODE_OPTIONS`, `WSM_EAS_*` and similar. `WSM_EAS_RV_ENV_IGNORE=A,B,PREFIX_*`
  adds more.

For a fingerprint result, every `file` and `dir` source the fingerprint lists must also be unchanged. Those
sources are the app's files, `patches/`, and each autolinked module's directory, such as
`node_modules/expo-constants/ios`. Unchanged means the same lstat data for the file, or for every path under
the directory. Symbolic links (pnpm's `node_modules/<pkg>`) are followed. The output is not cached when a
source changed while the command ran, or when it is not JSON.

A miss says why: `[wsm-eas] runtimeversion:resolve --platform ios --workflow managed: ran (changed: app:app.json) in 12.4s`.

Checked with eas-cli 28.3.1 and expo-updates from expo 54, on a minimal app with `policy: "fingerprint"`:

| Run | Time |
|---|---|
| no entry | 693 ms (the command itself) |
| same inputs | 16–20 ms |
| `app.json` edited | ran again, new runtime version |
| a podspec under `node_modules/expo-constants/ios` touched | ran again (`fingerprint source changed`) |
| `WSM_EAS_RV_CACHE=verify` | ran, "cache agreed" |

### What this cache cannot see (so it is not safe in these cases)

- **An app config that reads anything else.** `app.config.js` is a program. If it reads a file other than the
  ones listed (other than through a static `require`/`import` of a relative path), the clock, the network,
  `git`, or an environment variable on the ignore list, the cache can return an old answer. Dynamic `require`
  with a computed path is not followed.
- **`contents` sources of a fingerprint** (the evaluated expo config, the autolinking config, package.json
  scripts). They are covered only through the inputs above: config files, lockfile, install markers. If
  `node_modules` was changed without an install (a hand edit in a package that is not an autolinked native
  module, or a `patch-package` patch applied by hand), only the `dir` sources would show it.
- **Non-fingerprint policies** (`appVersion`, `nativeVersion`, `sdkVersion`, a fixed string) depend only on
  the config, and the key covers that. They are fast anyway; the savings are small.

Run it in verify mode first (`WSM_EAS_RV_CACHE=verify`). The command runs every time and the log says whether
the cache agreed. `wsmg eas timings` lists any `VERIFY MISMATCH`.

## The `.easignore` generator

```sh
wsmg eas easignore --app apps/mobile                 # dry run: what is kept, what is excluded, file counts
wsmg eas easignore --app apps/mobile --write         # writes <repo root>/.easignore if every check passes
wsmg eas easignore --app apps/mobile --check         # CI: exit 1 if .easignore is missing or out of date
```

Options: `--exclude-git`, `--exclude RULE` (repeatable), `--keep PATH` (repeatable), `--force-exclude NAME`,
`--json`, `--verbose` (lists every dropped file), `--eas-cli DIR`.

It reads the workspace from `pnpm-workspace.yaml`, or from `workspaces` in `package.json` (npm, yarn, bun).
From the app's package it follows `dependencies`, `devDependencies`, `peerDependencies` and
`optionalDependencies`, through workspace packages. `file:`, `link:` and `portal:` paths count too. Then:

- **Kept**: the app, every workspace package it needs, every root file, and every top-level directory that is
  not in the doc list (`scripts/`, `patches/`, `.yarn/`, `.husky/`, ...).
- **Kept whole**: a workspace package with `preinstall`/`install`/`postinstall`/`prepare` scripts, or with a
  `bin`. The install in the build would run its scripts or link its bin. Their own dependencies are kept too.
  `--force-exclude NAME` overrides this.
- **Excluded**:
  - the contents of the other workspace packages, but not their `package.json`
    (`/apps/web/*` + `!/apps/web/package.json`). A frozen-lockfile install
    (`pnpm install --frozen-lockfile`, `yarn --immutable`, `npm ci`, `bun install --frozen-lockfile`) still
    finds every workspace project the lockfile names;
  - the top-level `docs`, `doc`, `documentation`, `design`, `designs`, `media`, `screenshots`, `.github`,
    `.vscode`, `.idea` and `.devcontainer` directories, when no workspace package is inside them;
  - `*.psd *.sketch *.fig *.xd *.ai *.mov *.key *.prproj *.aep` outside kept packages;
  - `/.git` with `--exclude-git` only. Do this when nothing in the build runs `git`: an `app.config.js`
    reading the commit, Sentry or Crashlytics upload scripts, an Xcode build phase. `@expo/build-tools` itself
    does not need it for a local build. eas-cli still clones; it only leaves `.git` out of the archive.
- **First section**: while `.easignore` exists, eas-cli reads no `.gitignore`. So the file starts with every
  `.gitignore` in the repository, rewritten as root-relative rules. `ios/` in `apps/mobile/.gitignore` becomes
  `/apps/mobile/**/ios/`; `/out` becomes `/apps/mobile/out`; negations stay.

Checks. If any fails, nothing is written and the exit code is 1:

1. Imports. The source and config files of the app and of every kept package are scanned for `import`,
   `require`, `import()` and `export ... from`. Two cases are a problem:
   - a bare import of an excluded workspace package (it worked through hoisting, without being declared);
   - a relative import, or a relative path in `metro.config.js`, `babel.config.js`, `tsconfig*.json` or
     `app.config.*`, that reaches into an excluded directory.

   The fix is to declare the dependency, or to pass `--keep DIR`.
2. With eas-cli's matcher. eas-cli is found on `PATH` or given with `--eas-cli`; this check is skipped, and
   `--write` refused, without it. The file set eas-cli would copy is computed today (from the `.gitignore`
   files) and with the new `.easignore`, using eas-cli's own `ignore` package and mapping rules. Then:
   - the new set must be a subset of today's;
   - nothing under a kept package may be dropped;
   - every dropped path must be explained by one of the rules above;
   - every `package.json` must stay.

The dry run prints the counts:

```
eas-cli would copy 9091 files instead of 13647 (4556 files, 59.2 MB fewer):
    1555  package: apps/web
    1500  doc: docs
    1504  package: packages/web-only
       1  doc: design
       1  doc: media
```

What the import check cannot see:
- paths built at run time (`path.join(__dirname, '..', '..', name)`);
- Podfile or Gradle scripts that reach into another package (`require_relative '../../packages/x/...'`);
- babel or metro resolver configuration computed in code;
- shell scripts that read `docs/`.

Use `--keep` for those. Regenerate after changing workspace dependencies. `--check` in CI catches a stale file.

## Measuring from build logs

```sh
wsmg eas timings build-ios.log build-ios-2.log       # durations from saved MacBuild/eas output
wsmg eas timings                                     # the cache's own record (timings.jsonl)
wsmg eas timings --json build.log
```

It reads eas-cli's `Compressed project files 45s (139 MB)` line, whether eas-cli or the cache printed it, and
the `[wsm-eas]` lines (archive breakdown, runtime-version hit or miss and why, fallbacks). ANSI colours and
timestamp prefixes are ignored. It ends with medians per step. A before/after comparison is the same command
run on logs from before and after turning the caches on.

`wsmg eas rv-inputs --project apps/mobile --platform ios` prints the runtime-version key inputs by name. Use it
to see why a run missed.

## Settings

| Variable | Default | Meaning |
|---|---|---|
| `WSM_EAS_ARCHIVE_CACHE` | off | `1` on, `verify` keys chunks on contents |
| `WSM_EAS_RV_CACHE` | off | `1` on, `verify` always runs and compares |
| `WSM_EAS_ARCHIVE_OVERLAP` | off | archive in the background (with `--local` only) |
| `WSM_EAS_GZIP_LEVEL` | 1 with `--local`, else 6 | gzip level of compressible chunks |
| `WSM_EAS_CONCURRENCY` | 4 | chunks compressed at once |
| `WSM_EAS_RACY_MS` | 2000 | files changed this recently are archived but not cached |
| `WSM_EAS_RV_ENV_IGNORE` | | more environment variables to leave out of the runtime-version key |
| `WSM_EAS_CACHE_DIR` | `~/Library/Caches/WSM/eas-prestage` | cache location |
| `WSM_EAS_QUIET` | off | no `[wsm-eas]` lines |
| `WSM_EAS_ANY_VERSION` | off | hook eas-cli majors other than 28 |
| `WSM_NODE` | `node` | the node `wsmg eas` runs |

## Tests

`node tests/guest/eas/test_eas_prestage.cjs <repo root> <tmp dir>` (part of `tests/guest/run-all.sh`) builds
fixture repositories with [`tests/guest/eas/make-fixture.cjs`](../tests/guest/eas/make-fixture.cjs). The
fixtures are pnpm, npm and bun workspaces with untracked, ignored, tracked-but-ignored, symlinked, executable,
non-ASCII, long-path and empty-directory entries, and a nested `.gitignore` with a negation. The tests check:

- **Offline** (97 checks):
  - the tar writer, read back with the system `tar` exactly as `@expo/build-tools` unpacks;
  - multi-member gzip;
  - chunk reuse after edits, additions and deletions; a new commit; verify mode; the racy window; garbage
    collection;
  - the runtime-version cache: env, config, imports, lockfile, fingerprint sources (also through a symlink),
    verify, no stored secrets;
  - the `.easignore` generator for pnpm, npm and bun: closure, kept-whole packages, rule rewriting, import
    and path problems, `--keep`;
  - the preload hooks through a fake eas-cli: fallback on `requireCommit`, the version guard, `NODE_OPTIONS`
    cleanup, loading from a path with a space, overlap;
  - the log parser.
- **With `EAS_CLI_DIR=<eas-cli package dir>`** (16 more checks, run with eas-cli 28.3.1 and 28.2.0, also from a
  temp directory behind a symlink as on macOS):
  - the extracted archive equals eas-cli's own in git and NoVcs mode: files, modes, links, contents, the
    `.git` facts and file list;
  - a generated `.easignore` passes the matcher checks, and eas-cli's own archive with it drops only the
    planned paths and adds none;
  - the cached archive still equals eas-cli's with the `.easignore`;
  - `--exclude-git` works;
  - the preload inside the real eas-cli gives the same contents.

File names are compared in NFC: macOS tar (libarchive) extracts names, and symlink targets, in NFD, which APFS
also finds by their NFC name. eas-cli's archive and the cache's are extracted the same way, so this affects only the
comparison with the working tree. On Windows the suite is skipped (it tests macOS guest code: symlinks, executable
bits); `WSM_EAS_TEST_WIN32=1` runs it anyway, with `--force-local` for GNU tar, which otherwise reads `C:` in
`-f C:\...` as a remote host.

Not tested here:
- a build on the Mac guest itself: all the timings above come from a Linux container;
- MacBuild's own scripts, which are not in this repository.

Run `wsmg eas bench` and `wsmg eas timings` in the guest for the real numbers.
