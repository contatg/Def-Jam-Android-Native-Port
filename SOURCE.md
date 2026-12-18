# Def Jam Android 1.5 source

This branch contains the Android ARM64 client, build tools and room server. See the [V17 release notes](releases/v1.5-v17.md) for the current device test status.

- [Android app, launcher and build](android/)
- [Native port and online client](src/)
- [xboxrecomp runtime and recompiler](tools/xboxrecomp/)
- [Room server source and build](server/)
- [Credits and applicable licenses](CREDITS.md)

## Build inputs

Use the [Android build guide](android/README.md) with a verified original Xbox USA dump, JDK 17, Gradle 8.7, Android SDK 34 and the NDK/CMake versions in [build.gradle](android/app/build.gradle). The [dependency preparation script](android/Preparar-Dependencias-Android.ps1) and [recompiler scripts](scripts/) set up the local inputs. The first Gradle setup may need network access to populate its dependency cache before the offline build script runs.

Generate the lifted C/H files locally from your disc. Game data, generated game code and signing keys are excluded. The renderer uses built-in pose interpolation. See the [rendering test guide](ANDROID-POSE-TEST.md).

## FFNY Online Android development

Android 1.5 uses the Android 1.4 game hooks and borrows memory-layout and wire-format changes from [upstream build 81](https://github.com/sweeax-exe/ffny-online/releases/tag/v0.13.0-remaster.81). The APK build number is used in the account User-Agent and the Android lobby HELLO. The official relay integration supports standard Android-to-Android lockstep rooms. Ranked and PC cross-play are disabled.

Android now compiles the deterministic math sources from [build 80](https://github.com/sweeax-exe/ffny-online/tree/v0.13.0-remaster.80/src/detmath) and checks the guest thread's floating-point mode at each simulation step. The upstream vector test produced 55 matching hashes on x86-64 and emulated ARM64 (1,000,000 inputs per set). This tests math functions only. Gameplay checksum parity is pending.


### Historical preview checklist (November 13, 2026)

The following notes describe the earlier preview. Android multiplayer has since been reported working in the V17 playtest.

- The ARM64 test APK includes experimental rollback with runtime heap detection, a 192 MiB contiguous guest memory window, and 128 MiB reported guest RAM. It includes the Discord sign-in flow and the restored custom touch artwork. Execution is native, with hakuX and ZeroTier removed.
- The development branch adds Android HELLO and CAPS fixtures, checksum messages, desync diagnostics, and peak RSS logging. The wire fixture passed locally and 55 deterministic-math result hashes matched the upstream implementation in a host test.
- The v1.5 APK uses the original Android package ID and compiled drawable IDs for the custom fight controls. The official lobby waits for the relay to acknowledge CAPS before sending room requests. Build 138 sends platform byte 1, the ANDR-salted fingerprint, and CAPS `0x00000000`. Account requests, including `/auth/poll`, use `FFNY-Online-Android/138`. Relay acceptance and Android-to-Android matches still need verification.

Before marking the preview as the current online build:

- Test Discord sign-in and ordinary rooms, including rematches, on two Android devices. The Android HELLO, CAPS and checksum messages have local fixtures in `tests/unit/test_ffny_android_wire.py`. Port the remaining tagged game hooks and match behavior before testing rollback on the official relays.
- Supply the compiled candidate, SHA-256 and actual CAPS to the partner for activation and a two-device test. Publish `latest-android.json` to the partner update endpoint with the Android maintainer's signature. The helper `scripts/sign-android-update.py` produces the manifest and detached signature from a release APK, its HTTPS download URL, and the maintainer's P-256 key. Confirm the Android manifest format and signature format with the partner before deploying. The manifest's build is a minimum-version gate for Android online sessions.
- The Android build uses the same 192 MiB contiguous window and 128 MiB reported RAM as the PC build. The Android rollback code locates the title's live heap at audio initialization, including when it has moved beyond the old fixed range. Rollback remains experimental. During two-device tests, keep both `defjam-native.log` files from lockstep, rollback and rematches. The log records the agreed mode, match ID, checksum comparisons, and peak RSS. Compare Android private memory separately with the PC reference of about 580 MB in a rollback fight.
- Gate PC cross-play on the shared math implementation and at least 200 checksum-verified matches. Build 81 relays pair clients on the same build.
