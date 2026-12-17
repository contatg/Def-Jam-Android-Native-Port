# Android experimental – base v1.5 / 138

The online protocol identifier stays at 138. The default Gradle signing fallback is the original debug configuration. For an in-place release, supply the existing keystore locally via DEFJAM_KEYSTORE (absolute path), DEFJAM_KEY_ALIAS, DEFJAM_STORE_PASSWORD and DEFJAM_KEY_PASSWORD. Never commit credentials. Compare the SHA-256 signing certificate with the installed APK before distributing. Optional Gradle property defjamVersionCode affects Android only.

Use android/README.md for the supported local build and game data requirements. Run sh tests/native/check-pose.sh from the repository root for the host-only tests. They exercise the HUD model and a mock Vulkan replay, not Android, actual GPU commands or online matches.

## Device checklist

- Start with existing data. Confirm direct boot, then return to the maintenance screen for drivers, language, ISO import and mods.
- In Graphics / Display switch between Compact, Classic and Armageddon. Save and restart. Check all three positions.
- Start with the original native output. In offline combat select 60 FPS and enable Pose interpolation under Scale. Use a 120 Hz mode and disable FSR, spatial upscaling and screen filters. The extra pass costs GPU time, adds a fence wait and can reduce performance. Disable it if latency or artifacts increase.
- The renderer reuses the project's constant-history prototype. It blends matched vertex constants, not final images. It does not identify individual bones. A matched draw can still contain non-transform constants. The optional extra presentation is interpolated, not a second game tick. HUD arrow shows source rate and accepted presentation rate, not measured physical screen updates.
- Compare identical scenes with and without interpolation. Check audio, cuts, pauses, suspend/resume, temperature, input latency and HUD. Check an online match on two devices with the option saved. The renderer gates replay on netplay_active(). No online compatibility or FPS claim until tested.
