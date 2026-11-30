# Sunshine-NOAH stream unlock

When the owner's paired Moonlight client launches or resumes an app while the gaming PC's console
session is locked or signed out, the PC signs in by itself, Sunshine starts the app, and when the
stream ends the PC locks again. Someone sitting at the PC still gets the normal Windows password
screen: the NOAH credential provider shows no tile until Sunshine asks for it.

Status (2026-11-29): prototype, live in the `trial` arm (build `bb55317716`, `noah_unlock = enabled`).
Lock and unlock, and sign-in after a fresh boot, are tested on the gaming PC (see "Verification").

## Recovery (read this first)

The provider only matters while LogonUI (the lock or sign-in screen) is running. If LogonUI
misbehaves after installing or updating it, remove the registration. SSH keeps working whatever
LogonUI does. From NOAH:

```sh
fleet ssh gamingpc-windows -- 'reg delete "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\{BE7D013D-A7BD-47CD-80EF-4C12FF4C4981}" /f'
```

That one key is what makes LogonUI load the DLL; the next lock or sign-in screen no longer loads it.
The full removal is `noah/unlock/pc-unlock.sh uninstall` (or `install.ps1 uninstall` on the PC).

To stop only the automatic sign-in and keep everything installed:

- in Sunshine: `noah_unlock = disabled` (the default), or switch to stock Sunshine
  (`noah/build/pc.sh switch stock`), which never sets the trigger;
- or delete the stored password: `C:\Program Files\NOAH\stream-unlock\noah-unlock.exe clear`.

Without SSH (at the PC): Safe Mode normally does not load third-party credential providers (not tested here), so a Safe Mode
boot (Shift+Restart > Troubleshoot > Advanced options > Startup Settings) always shows the plain
password prompt. Delete the key above with `regedit` there. The provider never removes or hides
the normal password tile, so signing in with the password works throughout.

## How it works

```
Moonlight (paired) --HTTPS /launch or /resume--> Sunshine (SYSTEM, console session)
   nvhttp: client certificate verified
   noah_unlock::before_stream_request():
     console session has no user token, or WTSSessionInfoEx says locked?
       every 500 ms: SetEvent(Global\NoahStreamUnlock)  (until signed in + unlocked, or timeout)
       ResetEvent at the end
                                    LogonUI.exe (SYSTEM) -> noah-unlock-provider.dll
                                       thread waits on the event
                                       -> CredentialsChanged: 1 credential, default, auto-logon
                                       -> GetSerialization: KERB_INTERACTIVE_UNLOCK_LOGON from the
                                          LSA secret (logon or workstation-unlock), Negotiate
                                       -> ReportResult: failure sets the lockout flag
   app starts as the user (upstream run_command now finds a user token)
   stream ...
   last stream session ends (stream.cpp join) -> rundll32 user32.dll,LockWorkStation as the user
```

- Sunshine side: `src/noah_unlock.{h,cpp}` (options, wait loop, relock state, hooks),
  `src/platform/windows/noah_unlock.{h,cpp}` (WTS state, the event, the lock). Hooks in
  `src/nvhttp.cpp` (launch and resume, after argument checks, before display configuration and the
  app start) and `src/stream.cpp` (session start, and the last session's end, next to the display
  revert). No effect on other platforms.
- Provider: `provider/provider.cpp` (COM, `ICredentialProvider`, `ICredentialProviderCredential`),
  `provider/common.{h,cpp}` (event, LSA secret, lockout, log), `provider/noah-unlock.cpp` (tool).

### Sunshine options

| Option | Default | Meaning |
| --- | --- | --- |
| `noah_unlock` | `disabled` | Sign in or unlock for a launch or resume from a paired client. |
| `noah_unlock_timeout` | `45` | Seconds (1-600) to wait for a signed-in, unlocked session. On timeout the request continues and upstream behavior applies (a launch with a `cmd` fails, Desktop streams the lock screen). |
| `noah_unlock_relock` | `enabled` | Lock again when the last stream session ends, if that stream unlocked the session. |

Relock rules (`noah_unlock::tracker_t`):
- Only a stream that found the session locked or signed out and unlocked it locks it again. A
  stream that started on an unlocked desktop never locks it.
- The session locks when the last stream session ends (disconnect or quit). A reconnect goes
  through `/resume`, which unlocks again.
- If the launch or resume request fails after unlocking, the session locks at once.
- If no stream session starts within 60 s of the unlock (the client gave up), it locks.

Relocking uses `LockWorkStation` run as the console user through Sunshine's existing
`run_command` path, which works on Windows 11 Home (no `tscon`/`tsdiscon` there).

## Security model

- **Trigger.** The event `Global\NoahStreamUnlock` has owner SYSTEM and a protected DACL granting
  only SYSTEM (`O:SYD:P(A;;GA;;;SY)`). Both sides create-or-open it with that descriptor, and both
  refuse an existing event that SYSTEM does not own, so a service account that can create global
  objects cannot squat the name with a looser DACL (that only disables stream unlock). Once the
  event exists, only SYSTEM can open it: Sunshine (as `sunshinesvc` starts it) and the tool when
  run as SYSTEM. An elevated administrator whose token has `SeRestorePrivilege` enabled (the SSH
  admin session has it) can also create it while no one holds it, or take ownership; that is
  expected, since such an administrator already controls the PC.
- **Who can make Sunshine set it.** Only `/launch` and `/resume`, which nvhttp serves only on the
  HTTPS port after verifying the client certificate against the paired clients. Unpaired clients,
  the web UI and the HTTP port cannot reach it.
- **Stale signals.** Sunshine resets the event when its wait ends, and the provider resets it when
  LogonUI loads it, so an old signal cannot unlock a later lock screen.
- **Password storage.** LSA private data `L$NoahStreamUnlock` (user and password), written with
  `LsaStorePrivateData`. Readable only by SYSTEM and elevated administrators, who can already do
  anything on the PC. The tool reads the password only from stdin, validates it with
  `LogonUserW` (network logon) before storing, and never prints it. The provider zeroes its copies
  after packing the logon, and never logs secrets or the user name.
- **Lockout guard.** One attempt per trigger. If LogonUI reports a failed logon (for example after
  a password change), the provider sets `HKLM\SOFTWARE\NOAH\StreamUnlock\Lockout` and makes no
  further automatic attempts until `noah-unlock set` succeeds again. Three attempts in a row
  without any reported result also set it. Windows' own lockout policy is not touched.
- **Physical access.** The provider shows no tile unless triggered, so the normal password tile is
  unchanged and the provider cannot be used from the keyboard. While a stream runs the desktop is
  unlocked; anyone at the PC then sees what the stream shows. It locks when the stream ends.
- **Scope.** Only `CPUS_LOGON` and `CPUS_UNLOCK_WORKSTATION`. No other provider, sign-in policy
  or the account password is changed.
- Files are under `C:\Program Files\NOAH\stream-unlock` (administrators only can write); the log
  `C:\ProgramData\NOAH\stream-unlock\provider.log` has a SYSTEM/Administrators-only DACL.

## Install, update and remove (from NOAH, in this checkout)

Prerequisites: the PC on (`gamingpc status`, `mb hold 3h`), MSYS2 UCRT64 at `D:\msys64` (see
`noah/build/README.md`), and the build scripts deployed (`D:\sunshine-noah\bin\lock.ps1`).

```sh
noah/unlock/pc-unlock.sh build                 # committed provider sources of HEAD -> D:\sunshine-noah\unlock\builds\<sha10>
noah/unlock/pc-unlock.sh install <sha10>       # copy to Program Files and register (also the update path)
noah/unlock/pc-unlock.sh set-secret <user> <password-file>   # the password goes over SSH stdin only
noah/unlock/pc-unlock.sh status
noah/unlock/pc-unlock.sh uninstall -ClearSecret
```

Then enable it in Sunshine: the trial arm's overrides get `noah_unlock = enabled`
(`noah/bench/host/arm.ps1 prepare ... -OverridesB64 <base64 of {"abr_enabled":"enabled","noah_unlock":"enabled"}>`).

- `build.sh` runs on the PC in UCRT64 g++ (mingw-w64 has `credentialprovider.h`): 64-bit, `-static`,
  so both binaries import only Windows DLLs (KERNEL32, ADVAPI32, ole32, Secur32, WTSAPI32 and the
  in-box Universal CRT `api-ms-win-crt-*`). It fails if a MinGW runtime DLL is imported. The DLL
  exports only `DllGetClassObject` and `DllCanUnloadNow`.
- Updating while LogonUI has the DLL loaded: `install.ps1` renames the loaded file to `*.old-<stamp>`
  and copies the new one; the old one is deleted on a later run.
- After a password change: run `set-secret` again (it also clears the lockout flag).

Test helpers: `pc-unlock.sh lock` (LockWorkStation as the console user), `state` and
`signal [seconds]` (as SYSTEM, through a one-off scheduled task), `log`.

End-to-end test against the running service: `noah/unlock/test-stream.py --scenario cmd --scenario desktop`
(add `--prepare-trial <build>` to re-prepare arm `trial` first). It holds the `service` lock, locks
the session, streams with the bench client (`cmd` = the NOAH Bench mpv app, `desktop` = Desktop),
samples the WTS state every ~1.3 s, checks the relock, prints Sunshine's `noah_unlock` log lines and
restores `apps.json`. Unlike `noah/bench/run.py run` it never switches to stock or removes arms.

## Verification (2026-11-29, gaming PC, Windows 11 Home build 26300)

- Provider build (`build.sh`, gcc 16.2 UCRT64): imports KERNEL32, ADVAPI32, ole32, Secur32,
  WTSAPI32 and `api-ms-win-crt-*` only; exports `DllCanUnloadNow`, `DllGetClassObject`.
- Lock + SYSTEM signal: `state` locked; `signal 30` as SYSTEM: "after 1516 ms, 3 signals: ...
  wts=unlocked"; provider log: trigger, GetCredentialCount, GetSerialization (logon), ReportResult
  success, UnAdvise. LogonUI on this build uses `CPUS_LOGON` for the lock screen too.
- An elevated administrator over SSH, while LogonUI holds the event: "cannot open the trigger event:
  5 (Access is denied.)"; the session stayed locked.
- `cmd` app (NOAH Bench, mpv) from the locked state: "noah_unlock: console session signed in and
  unlocked after 510 ms (1 signals)", mpv executed, 1165/1165 frames, then "locking the console
  session (the stream ended): ok"; WTS locked at launch, unlocked from 1.3 s, locked again at the end.
- Desktop from the locked state: unlocked after 500 ms, 1174/1174 frames, relocked.
- Lockout flag set by hand: 12 SYSTEM signals over 6 s, "trigger ignored: lockout is active",
  session stayed locked; `set-secret` cleared it.
- Fresh boot, 2026-11-29 20:03 (owner approved the reboot). The startup task `Sunshine-NOAH boot
  target` had the fork up 48 s after SSH answered, with `session=1 user_token=no wts=locked
  signed_in=no`. `test-stream.py --signed-out --scenario steam --scenario desktop --seconds 25`:
  - Steam Big Picture from signed out: "signed in and unlocked after 504 ms (1 signals)", then
    `Executing: [steam://open/bigpicture]`, 1209/1209 frames, and relocked when the stream
    ended. The console session id stayed 1, so Sunshine did not restart.
  - Desktop from the locked state: unlocked after 501 ms, 784/784 frames, relocked.
  - The stock config was unchanged.
- Unit tests: `test_sunshine --gtest_filter='NoahUnlock*'` (20 tests) pass on Linux;
  `ConfigConsistencyTest` passes.

## Known limits

- Not tested yet:
  - `/resume` after a disconnect. The bench client always quits and relaunches; Moonlight resumes.
  - A real failed logon. The lockout was tested by setting the flag by hand.
  - The 60 s no-stream relock.
  - Sign-in after the user signed out, as opposed to after a reboot.
- **Fresh boot:** in the test, signing in kept console session 1. If a sign-in ever moves the
  console to a new session id, `sunshinesvc` restarts Sunshine, which follows the console session.
  The launch request in progress is then lost, and Moonlight's retry launches normally.
- Only one account: the stored user. A different user's locked session fails once and sets the
  lockout flag.
- Windows Hello or a PIN as the only sign-in would not matter: the provider uses the password.
- If the provider is not registered or the secret is missing, Sunshine waits the full timeout
  (45 s) before continuing.

## Extras on the gaming PC (2026-11-30)

These were removed from the PC the same day. The owner decided against Steam Big Picture. The scripts are kept
here for reference. If one is ever reinstalled, stop the app before restarting Sunshine: a restart skips the
app's undo commands, which once left taskbar auto-hide off.

- **`presign.ps1`: sign in at power-up.** The SYSTEM startup task `NOAH stream-unlock presign`
  runs 30 s after boot.
  - If nobody is signed in and no stream is active, it asks the provider to sign in
    (`noah-unlock.exe signal`), then locks the session at once. Steam and the other startup apps
    then load behind the lock screen, so Big Picture opens quickly when a stream starts.
  - Exposure: for about 1-3 s between sign-in and lock, the desktop shows on the PC's own monitor.
  - If a stream starts during that window, the session is left unlocked for the stream.
  - Install: copy the script to `C:\Program Files\NOAH\stream-unlock\`, then run
    `presign.ps1 install`. Remove with `presign.ps1 uninstall`.
  - Log: `C:\ProgramData\NOAH\stream-unlock\presign.log`.
- **`taskbar.ps1`: no taskbar strip in Big Picture.** With taskbar auto-hide on, Windows keeps a
  1-2 px strip at the bottom edge, which shows over Big Picture for the whole stream.
  - The Steam Big Picture app's prep command runs `taskbar.ps1 off` before launch and
    `taskbar.ps1 restore` when the app quits.
  - It changes the setting only if auto-hide was on, and it uses `SHAppBarMessage`, so Explorer
    does not restart.
  - Tested: off, then restore, as the user, with the state back to auto-hide.
- **Steam must not be started by Sunshine.** When the app quits, Sunshine kills the processes its
  command started ("App did not fully exit within the timeout. Terminating the app's remaining
  processes"). If `steam://open/bigpicture` cold-started Steam, that kills Steam too.
  - Starting Steam from the user's Run key at sign-in avoids this, and `presign.ps1` makes that
    happen at boot.
  - Tested: `steam://close/bigpicture` on its own leaves Steam running.
