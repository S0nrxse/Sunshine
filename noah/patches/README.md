# Sunshine-NOAH patches to third-party sources

The submodules stay at their pinned, unmodified commits. `noah_patches.cmake` builds the listed
files from patched copies in `<build>/noah-patched/`. Configure fails with the `git apply` error if
a patch no longer applies, for example after a submodule bump; refresh the patch then.

| Patch | File | Platforms | Why |
| --- | --- | --- | --- |
| `enet-win32-qpc-clock.patch` | `third-party/moonlight-common-c/enet/win32.c` (ENet `aca87840`, moonlight-common-c `62e06638`) | Windows, with CMake option `SUNSHINE_NOAH_ENET_QPC` (default `ON`; `cmake/dependencies/common.cmake`) | `enet_time_get()` used `GetTickCount()`, which advances in ~15.6 ms system ticks whatever timer resolution the process requests. Every host RTT sample was therefore a multiple of ~15.6 ms, which broke the ABR queue-delay signal ([../ABR.md](../ABR.md), section 1). The patch uses `QueryPerformanceCounter()`: monotonic, sub-microsecond, still a wrapping 32-bit millisecond count. |

Why `QueryPerformanceCounter()` and not `timeGetTime()`: Sunshine does not hold `timeBeginPeriod(1)`. While
streaming it calls `NtSetTimerResolution()` (`streaming_will_start()` in `src/platform/windows/misc.cpp`) and uses
`timeBeginPeriod(1)` only as a fallback, so `timeGetTime()` resolution would depend on that call (and on Windows'
per-process timer-resolution rules). QPC does not. ENet itself switched from `timeGetTime()` to `GetTickCount()` in
`7914bc7` only because the former is unavailable to UWP apps; QPC is available there too.

Refreshing a patch: copy the pinned file to `a/` and `b/`, edit `b/`, then
`diff -u a/win32.c b/win32.c > enet-win32-qpc-clock.patch` (paths `a/<name>` and `b/<name>`, no directories).
