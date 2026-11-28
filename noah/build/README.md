# Sunshine-NOAH Windows build and switch pipeline

Builds any git ref of the fork on the gaming PC into a portable directory, and
runs that build in place of stock Sunshine, with the same config and pairings.
It can switch back to stock at any time. Owner: the build agent (see
[../COORDINATION.md](../COORDINATION.md)).

## Recovery: get stock Sunshine running again

From NOAH:

```sh
noah/build/pc.sh switch stock
```

On the PC (elevated PowerShell, or `fleet ssh gamingpc-windows -- '<this>'`):

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File D:\sunshine-noah\bin\switch.ps1 stock
```

The same, without the scripts (if `D:\sunshine-noah\bin` is broken):

```powershell
Stop-Service SunshineNoahService -ErrorAction SilentlyContinue; Start-Service SunshineService
```

A reboot also restores stock: `SunshineService` stays Automatic and
`SunshineNoahService` is Manual (demand start).

`switch.ps1 stock` stops the fork service, waits until no `sunshine.exe` runs,
starts `SunshineService` and waits until `http://127.0.0.1:47989/serverinfo` answers
from `C:\Program Files\Sunshine\sunshine.exe`. If the stock service is unhealthy,
it restarts it once. Exit codes: 0 means OK, 1 means the switch failed and stock
was restored, and 2 means stock is not healthy, so look at the PC. Every step is
logged in `D:\sunshine-noah\switch.log`.

To remove the fork entirely:

```powershell
Stop-Service SunshineNoahService; sc.exe delete SunshineNoahService
Get-NetFirewallRule -Group Sunshine-NOAH | Remove-NetFirewallRule
```

Then delete `D:\sunshine-noah`, but remove each `builds\<id>\config` junction
first (`cmd /c rmdir D:\sunshine-noah\builds\<id>\config`). It points at the stock
config, and a recursive delete in Windows PowerShell 5.1 can follow it.

## Layout on the PC

| Path | What |
| --- | --- |
| `D:\msys64` | MSYS2, UCRT64 toolchain |
| `D:\sunshine-noah\tools\node-v26.13.1-win-x64` | native Node.js, used for the web UI |
| `D:\sunshine-noah\bin` | the scripts from this directory, copied by `pc.sh` |
| `D:\sunshine-noah\src` | git clone: fork as `origin`, `SunshineStream/Sunshine` as `upstream` (tags) |
| `D:\sunshine-noah\cmake-build-release` | CMake/Ninja build tree, reused between refs |
| `D:\sunshine-noah\ccache` | compiler cache shared by all refs |
| `D:\sunshine-noah\builds\<build-id>` | portable builds; `<build-id>` is the 10-character SHA (Release) |
| `D:\sunshine-noah\logs\build-*.log` | full transcript of every build |
| `D:\sunshine-noah\switch.log` | every switch, with timestamps and agent |
| `D:\sunshine-noah\locks` | shared locks (`service`, `cpu-heavy`) |
| `D:\sunshine-noah\toolchain\packages.txt` | `pacman -Q` after setup |
| `D:\sunshine-noah\stock-config-backup-20261128` | backup of the stock config (do not modify) |

A build directory has the same layout as upstream's portable ZIP:

- `sunshine.exe`, `zlib1.dll`
- `tools\sunshinesvc.exe`, `tools\dxgi-info.exe`, `tools\audio-info.exe`
- `assets\` (shaders, web UI, `apps.json` template)
- `scripts\`
- `build-info.json`
- `config\`, a junction to `C:\Program Files\Sunshine\config`

## Prerequisites

- NOAH: daFleet access to the PC (`fleet ssh gamingpc-windows`, `ssh gamingpc-wsl`)
  and `scp` with the pinned fleet config (`~/.config/dafleet/ssh_config`, host
  `fleet-gamingpc-windows`).
- The PC on and in Windows: `gamingpc status`; hold it on with `mb hold 8h`.
- The toolchain, installed once with `noah/build/pc.sh setup` (idempotent):
  - MSYS2 installer `msys2-x86_64-20261120.exe` from
    github.com/msys2/msys2-installer, SHA-256 `8b715fa9...0370`. It is checked
    against the release's `.sha256` file and the pinned value; Authenticode is
    valid, signed by Christoph Reiter.
  - UCRT64 packages from `docs/building.md` and `ci-windows.yml`: `git`, `boost`,
    `cmake`, `cppwinrt`, `curl-winssl`, `doxygen`, `graphviz`, `gcc`, `miniupnpc`,
    `nlohmann-json`, `onevpl`, `openssl`, `opus`, `toolchain`, `qt6-static`,
    `MinHook`, `nsis`, plus `ninja` and `ccache`.
  - Node.js `v26.13.1` (LTS) `win-x64` zip, checked against `SHASUMS256.txt`.
    The MSYS2 `nodejs` package is not used: `docs/building.md` says it cannot
    load Rolldown's native binding. Upstream CI also uses native Node.

## Commands (from NOAH, in this checkout)

```sh
noah/build/pc.sh build v2026.914.233613   # baseline: upstream tag, same pipeline
noah/build/pc.sh build noah/main          # any fork branch, tag or commit
noah/build/pc.sh switch <build-id>        # run a build (holds the service lock)
noah/build/pc.sh switch stock             # back to stock
noah/build/pc.sh status                   # services, running exe, serverinfo, locks
noah/build/pc.sh probe                    # running exe, encoder probe, idle RAM (JSON)
noah/build/pc.sh verify <build-id>        # switch, check, measure, switch back
noah/build/build-on-pc.sh <ref>           # same as pc.sh build
```

Before each command, `pc.sh` deploys the scripts to `D:\sunshine-noah\bin`. The PC
runs these scripts whatever ref it builds, because the baseline tag has no
`noah/build`. Several agents run `pc.sh` from their own checkouts, so the
deployment is guarded:

- It deploys the **committed** `noah/build/*.ps1` of the checkout's `HEAD`, taken
  from git, not the working tree. It warns if there are uncommitted changes.
- That commit must be on origin. Push first, or set `NOAH_SYNC_UNPUSHED=1` to test
  a local commit.
- The deployed commit is recorded in `D:\sunshine-noah\bin\SCRIPTS_COMMIT`.
  - If the PC already has a newer commit (yours is its ancestor), `pc.sh` keeps
    the PC's scripts and tells you to pull.
  - If the two have diverged, it refuses unless `NOAH_SYNC_FORCE=1`.
- So the PC's scripts always equal a pushed commit, and an older checkout cannot
  replace newer scripts. A `pc.sh` from before this change copies blindly, so pull
  `noah/build` before using it.

Set `NOAH_AGENT=bench` (for example) to take locks under another agent's name.

Build options (after the ref): `-BuildType RelWithDebInfo|Debug`, `-Tests` (also
builds `test_sunshine.exe` in the build tree), `-Clean` (new build tree),
`-NoCcache` (cold timing), `-ForceWeb`, `-Jobs N`.

### Adding a ref

Push the branch to `origin` (github.com/S0nrxse/Sunshine), then run
`pc.sh build <branch>`. Refs resolve in this order:

1. fork branch (`refs/remotes/origin/<ref>`)
2. tag (upstream tags overwrite same-named fork tags, so an upstream release tag
   always means upstream's commit; the build checks the SHA with `git ls-remote
   upstream`)
3. commit SHA

The build id is the first 10 characters of the commit SHA. Rebuilding the same
commit replaces its directory, unless that build is running.

## How the build works

`build-windows.ps1` holds the `cpu-heavy` lock and does the following:

1. Fetches `origin` branches and tags and `upstream` tags. Checks out the commit
   detached, then runs `git clean`, initializes submodules recursively (partial
   clone), and fails if the tree is not clean.
2. Configures with CMake only when the options change. Ninja re-runs CMake by
   itself when CMake files change. The options are `-G Ninja`,
   `CMAKE_BUILD_TYPE=Release`, `BUILD_DOCS=OFF`, `BUILD_TESTS=OFF`,
   `BUILD_WERROR=OFF`, `SUNSHINE_ASSETS_DIR=assets` (as CI) and ccache as the
   compiler launcher.
3. Builds only `sunshine`, `sunshinesvc`, `dxgi-info`, `audio-info`, and
   `web-ui` when the web UI's inputs (`src_assets/common/assets/web`,
   `package*.json`, `vite.config.js`) change. Upstream's `web-ui` target runs
   `npm ci` plus vite on every build.
4. Runs `cmake --install --strip` into a staging directory. Copies any MSYS2 DLL a
   binary imports. Fails if any import does not resolve with MSYS2 off `PATH`.
   Today there are none: CI requires that only `zlib1.dll` is shipped, which the
   install already does.
5. Writes `build-info.json` (ref, sha, describe, date, compiler, CMake, Node,
   options, ccache hits, timings, SHA-256 of the binaries). Moves the staging
   directory to `builds\<id>` and creates the `config` junction.

**Version macros are pinned.** Upstream passes `PROJECT_VERSION` and
`PROJECT_VERSION_COMMIT` as PUBLIC compile definitions of the `sunshine` target.
A per-commit value would recompile every file, and miss ccache, for every commit.
The build sets `BUILD_VERSION=2026.914.233613` (the fork's upstream base;
`-Version` changes it) and `COMMIT=noah-build`. The log line reads
`Sunshine version: 2026.914.233613 commit: noah-build`, while stock logs its real
SHA. The real ref and SHA are in `build-info.json` and the directory name. The
baseline and fork builds get identical macros, so the pinned version is not a
difference between the benchmark arms.

The baseline arm is `v2026.914.233613`: upstream's code, built by the same
pipeline with the same compiler, flags and macros as the fork.

## How switching works

Stock: `C:\Program Files\Sunshine`, service `SunshineService` (Automatic,
LocalSystem, own process, `tools\sunshinesvc.exe`). The switcher never changes
the stock files or the stock service configuration. It only stops and starts the
service.

Fork: service `SunshineNoahService` (display name "Sunshine NOAH Service"),
created on first use. It is configured like stock (own process, LocalSystem,
normal error control, no recovery actions), except that its start type is Manual,
so a reboot comes back on stock. Its binary path is
`D:\sunshine-noah\builds\<id>\tools\sunshinesvc.exe`.

- **Same session and desktop handling.** This is upstream's `sunshinesvc.exe`,
  unchanged. It is a `SERVICE_WIN32_OWN_PROCESS`, so Windows does not check the
  service name it registers, and it runs under the second name. It sets its
  working directory to the build root and launches `Sunshine.exe` from there into
  the active console session (`winsta0\default`), with a duplicated SYSTEM token
  whose session id is the console's. It does this inside a kill-on-close job
  object. It restarts Sunshine when the console session changes, and stops it with
  Ctrl-C (20 s grace).
- **Same config and state.** Sunshine's `appdata()` on Windows is
  `<exe dir>\config`. Each build's `config` is a junction to
  `C:\Program Files\Sunshine\config`, so the fork reads and writes the same
  `sunshine.conf`, `apps.json`, `sunshine_state.json` and `credentials\`. The
  stock `sunshine.conf` uses no path keys. Pairings, including the Mac's, carry
  over.
- **Logs.**
  - Sunshine's log is `C:\Program Files\Sunshine\config\sunshine.log`, the same
    file for stock and fork. Sunshine rotates it at start, keeping `.1` to `.5`.
  - The service wrapper's stdout log is `C:\Windows\Temp\sunshine.log`, also
    shared.
  - `probe.ps1` reports whether the current log belongs to the running process.
- **Firewall.** The first switch to a build adds inbound allow rules named
  `Sunshine-NOAH <id>` (group `Sunshine-NOAH`, TCP and UDP, program = that
  `sunshine.exe`, RemoteAddress LocalSubnet), the same scope as stock's `Sunshine`
  rules. Clients that come through the WSL relays use loopback and do not need
  them.
- **One instance.** The switcher stops both services and waits until no
  `sunshine.exe` remains, killing stragglers, before it starts the target.
- **Health** means `sunshine.exe` runs from the expected path and `serverinfo`
  returns the host XML, within 90 s.
- **Failure.** Any error while switching to a build restores stock. If neither
  service runs at the end, the `finally` block starts stock.
- **Streams.** The switcher refuses while a stream is active (`sunshine.exe`
  holding UDP 47998), unless given `-Force`.
- **Locks.** The switcher takes the `service` lock. With `-NoLock` it only
  checks that the caller already holds it (`lock.ps1 acquire service`), which is
  how `pc.sh verify` holds it across several steps.

## Verification results

(Filled in below by the build agent; see "Results".)
