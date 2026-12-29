# Android debugging notes from Issue #136

## Verified outcome

Mario Kart 8 Deluxe froze on the Magic8 when confirming 50cc with an existing shared data directory. The reporter rebuilt the shared directory and passed the same test on 20.15.0. The reset changed several inputs together. The old per-game INI also showed a concrete mechanism. Its `user_manual_edit=true` entry routed normal launch through custom settings with GameFix disabled. [Issue #136 result](https://github.com/ReiKatari/STORM_SWITCH/issues/136#issuecomment-8173166734)

The startup investigation found two failure paths. Shared game-folder entries could outlive the package's SAF grants, leaving an unreadable XCI to reach the loader with a missing secure partition. With valid files, setup-time initialization could replace the content provider while a game-library worker was reading metadata. [Issue #150](https://github.com/ReiKatari/STORM_SWITCH/issues/150) · [PR #151](https://github.com/ReiKatari/STORM_SWITCH/pull/151)

## Establish a controlled comparison

1. Identify the exact ADB serial, package, version, APK SHA-256, and device ABI. A device can appear under two wireless ADB aliases. Keep the chosen serial explicit in device commands.
2. Record the effective CPU backend, driver, firmware, add-ons, game update, per-game overrides, GameFix mode, and cache state. Use the same image and game action across runs. Record app startup, library scan, game load, title screen, class selection, and race start as separate stages.
3. Inspect the shared `/sdcard/STORM SWITCH` directory alongside package-private state. Compare both the global INI and the per-game INI, and check which package owns any persisted SAF grants. Clearing app data can revoke those grants while the shared config survives.
4. Before moving shared configuration for an authorized clean test, stop both packages and verify the backup. Keep each test's config isolated. Snapshot it again after startup to detect automatic rewrites.
5. If a clean run changes the outcome, reintroduce one input at a time. Start a version or commit bisect once both endpoints reproduce their respective outcomes under equivalent effective settings.

## Capture startup and in-game failures

- Start capture before launch. Pair `logcat` and `dumpsys activity exit-info <package>` with the app's own file log and `STORM_EDEN_CRASH.txt` when available. The app's signal handler can write a report while the system crash buffer remains empty. Separate Java stack traces, file-open failures, and native worker crashes by time and PID.
- For a native capture, build `:app:assembleMainlineRelWithDebInfo` with the archived revision's toolchain from `AGENTS.md`. Record the source revision and APK SHA-256. Match the unstripped ARM64 ELF's Build ID against the library packaged in the APK before symbolizing. Verify the installed APK hash after an update.
- Start the `StormMK8D` logcat capture before opening the game and verify a live marker. Record the input time, screenshot, game log, and process maps before debugger attachment. Keep the CPU, audio IPC, and GPU summaries running for at least 15 seconds after a stall. Compare each subsystem's progress with the first fault and its guest thread.
- Use the NDK LLDB server under `run-as` with the authorized debuggable package for stack snapshots. Check the PID, symbols, and load addresses. Detach and remove the temporary server and forwarding after capture.
- The 20.13.0 capture caught repeated NCE writes to a read-only page. The 20.15.0 capture caught a bad LR restored from the stack, followed by `PrefetchAbort`. In the running app, the hardware watchpoint returned `EACCES` even though a standalone `run-as` probe succeeded. The failing restore had no paired save. Its writer and the origin of the bad value remained unknown.

## Archived revisions

| Revision | Purpose |
| --- | --- |
| `915dbad713` | 20.11.0 notification-channel startup patch on the exact old release base |
| `5bcb3af` and `5d3095e` | CPU, audio, and GPU progress and sampled NCE permission faults |
| `b8e38e7` | 20.13.0 denied-write retry candidate |
| `9615a2e` and `193d815` | 20.15.0 permission and control-flow diagnostics |
| `a86776c` | 20.15.0 LR save, restore, and slot-watch diagnostics |

The archive tip uses the 20.15.0 diagnostic tree. Its merge parents make the
20.11.0 and 20.13.0 experiments reachable at their original revisions.
