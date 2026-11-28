# Sunshine-NOAH coordination (for agents)

Read [GOALS.md](GOALS.md) first. This file says who owns what and how agents share the gaming PC.

## Repository

- Fork: `github.com/S0nrxse/Sunshine` (public, GPL-3.0). Upstream: `SunshineStream/Sunshine`
  (formerly LizardByte).
- NOAH checkout: `/home/peyton/app-lab/projects/sunshine-noah`.
- Branches:
  - `noah/main` is the integration branch, based on tag `v2026.914.233613` (the installed release).
  - Work happens on `noah/<topic>` branches, which are merged into `noah/main` by the lead.
  - Do not push to `master` and do not open PRs upstream.
- Keep network-specific values (IPs, hostnames, passwords) out of this repo. They belong in
  `/opt/daFleet` (private).
- Follow upstream `AGENTS.md`: doxygen on everything, `.clang-format`, gtest through
  `tests/tests_common.h`.
- Fork-specific code: new options are prefixed `abr_` (adaptive bitrate/FEC) or `noah_`, and
  default to upstream behavior when unset.
- Fork-specific directories:
  - `noah/build/`: Windows build pipeline and install/switch scripts (build agent).
  - `noah/bench/`: bench client, impairment profiles, workload, metrics and report (bench agent).
  - `src/` and `tests/` changes: adaptive bitrate and FEC (ABR agent).

## Hosts

- **NOAH** (Linux): repo, Linux-side builds and tests. Wrap heavy builds in `build-gate -- ...`.
- **Gaming PC, Windows:** `fleet ssh gamingpc-windows -- '<PowerShell>'`.
  - Stock Sunshine `v2026.914.233613` runs as service `SunshineService` (SYSTEM), with config in
    `C:\Program Files\Sunshine\config\`. Back up before you change anything there.
  - Fork work area: `D:\sunshine-noah\`. Use D: for MSYS2, sources and builds; C: has 110 GB free.
  - No MSYS2 or git is installed yet.
- **Gaming PC, WSL** (Ubuntu 24.04, 12 threads, 23 GB): `ssh gamingpc-wsl`. Mirrored networking,
  so WSL reaches Windows services on `127.0.0.1`.
  - netem (module), veth and network namespaces are available.
  - The production Mesh relays run here (`dafleet-moonlight-*` units). Never stop them or change
    their ports. They use the Mesh IP and ports +10000; a bench path must use other addresses
    and ports.
- **Power:** the PC auto-powers off when idle. Hold it on with `mb hold <duration>` on NOAH, and
  check with `gamingpc status`.

## Shared-resource locks on the PC

Create a lock directory atomically: `New-Item -ItemType Directory D:\sunshine-noah\locks\<name>`.
If that fails, the lock is held. Write `owner.txt` (agent, purpose, start time) inside it, and
remove the directory when done. A lock older than 2 h with no running owner process is stale.

- `service`: needed to stop, start or swap the Sunshine service, change its config, or run a
  stream (bench or test). One holder at a time. Restore the stock service before you release it,
  unless the lead says otherwise.
- `cpu-heavy`: needed for builds on the PC. Measured bench runs must not happen while it is held.
  Functional (unmeasured) bench runs may.

## Reporting

Each agent ends with:
- What changed (commits and branch).
- Exact verification run, with output excerpts.
- Measured numbers, if any.
- What is not done.
