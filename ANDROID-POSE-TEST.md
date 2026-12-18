# Android rendering tests · 1.5 / 138 · V17

The online protocol identifier stays at 138. The default Gradle signing fallback is the original debug configuration. For an in-place release, supply the existing keystore locally via DEFJAM_KEYSTORE (absolute path), DEFJAM_KEY_ALIAS, DEFJAM_STORE_PASSWORD and DEFJAM_KEY_PASSWORD. Never commit credentials. Compare the SHA-256 signing certificate with the installed APK before distributing. Optional Gradle property defjamVersionCode affects Android only.

Use android/README.md for the supported local build and game data requirements. Run sh tests/native/check-pose.sh from the repository root for the host-only tests. They exercise the HUD model and a mock Vulkan replay, not Android, actual GPU commands or online matches.

## Device checklist

1. Verify direct launch with existing data, then check full screen after pause and resume.
2. Under **Options → Graphics → Display**, switch between Compact, Classic and Armageddon. Save, restart and check each counter position.
3. Compare 30, 60 and 120 FPS at the same resolution, venue and camera angle. For the 120 FPS test, use a 120 Hz display and disable incompatible spatial filters. Confirm that the target returns to 60 in menus and videos.
4. Test an Android lockstep room with two devices. Compare controls, audio, checksums, pauses and rematches with 120 selected. Keep the native logs from both devices. Rollback needs separate testing.
5. Compare original and intermediate counts, gaps over 25 ms and the largest gap in the FPS17 log. Check PACE14 for optional display timing. Check for visual jumps at scene changes.

The renderer blends compatible vertex constants between draws. It cannot identify every bone or guarantee a match for every draw. Video blending can introduce ghosting. The counter measures accepted presentations, including intermediate frames. A 120 FPS setting does not guarantee sustained output.
