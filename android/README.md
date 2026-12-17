# Android ARM64 build

## Requirements

- Windows PowerShell, Python, Git, JDK 17, Gradle 8.7, Android SDK and a compatible Android NDK.
- The project's existing Android dependencies, or internet access to prepare them.
- Your own supported original Xbox game dump. No game disc, ISO, XBE or extracted game content is included.

Keep your extracted game at `C:\Games\DefJamFFNY-data\extracted`, including your own
`default.xbe`. `scripts/verify-dump.py` checks that it matches the supported original USA version.
The local compiler can generate the private game C/H files from your own dump when they are missing.
Do not upload your disc, game data, saves or generated game C/H files to the source repository.

## Compile

Open PowerShell in the project directory:

```powershell
Set-ExecutionPolicy -Scope Process Bypass -Force
$env:Path = "C:\dev\gradle-8.7\bin;$env:Path"
.\android\Compilar-DefJam-Android.ps1 -DataDir "C:\Games\DefJamFFNY-data" -Variant Release
```

The build script checks the original dump, reuses or regenerates your local game sources,
prepares missing Android dependencies and invokes Gradle. Its default Gradle invocation uses
one worker and a bounded Java heap. It keeps your existing settings and saves.

Output: `android/app/build/outputs/apk/release/app-release.apk`.

## Install

Connect your Android device with USB debugging authorized, then run:

```powershell
& "$env:LOCALAPPDATA\Android\Sdk\platform-tools\adb.exe" install -r "android\app\build\outputs\apk\release\app-release.apk"
```

The package ID remains `org.defjamffny.android`. The app is named **Def Jam Android Native Port**.
The supplied launcher image is referenced by both legacy and adaptive Android icons.

## Game data and controls

The device data root stays `/storage/emulated/0/DefJamFFNY`. Place the extracted game in its `game`
subdirectory using your existing installation procedure. Allow storage access in the launcher.
Use the wrench icon to edit controls in menus or during a fight. Pause with START before editing.
Control layouts, button mappings and existing saves remain compatible with previous builds.

## Driver and diagnostics

Asynchronous rendering is always enabled. Parallel vertex preparation is disabled; both settings are
fixed and have no editable launcher or in-game option. Old saved choices are overridden at launch.
System Vulkan is the default. Optional Turnip packages are for compatible Snapdragon/Adreno devices;
a driver import failure falls back to the system driver. Graphics options persist in `settings.ini`.
The FPS counter displays measured application frames and is not a promise of unlocked gameplay FPS.

The game runs in `org.defjamffny.android:game`, separately from the launcher. Pull the real phone log:

```powershell
& "$env:LOCALAPPDATA\Android\Sdk\platform-tools\adb.exe" pull /storage/emulated/0/DefJamFFNY/defjam-native.log "$env:USERPROFILE\Downloads\defjam-native.log"
```

A PC-side log may be stale and is not a substitute for the current phone log.
A successful build is not proof that opening, loading, gameplay and background/resume all work.
Test those stages on the intended device and report the actual log and version.

## About and setup

The launcher has a read-only **About / Setup guide** button with Android port
maintainer contatg, the GitHub project link, version, full folder
instructions and bundled third-party notices. Attribution is compiled into the app
and has no editing option. A modified/recompiled APK can still change its contents.
See [phone setup](../ANDROID-SETUP.md) for the complete disc-extraction guide.

## Release label

Version 1.0 is an experimental pre-release. It requires your own original Xbox game data.


## On-device ISO import and touch editor

Use **Import Xbox ISO** in the launcher for a local original Xbox ISO/XISO.
The importer accepts the supported USA executable, extracts into the fixed
`DefJamFFNY/game` location and preserves saves/settings. See `ANDROID-SETUP.md`.
The ISO stays on the phone; there is no upload or game download.

The launcher keeps one touch-editor shortcut. Select each custom button to adjust
its size and opacity; the D-pad remains grouped. **Menu buttons** in that editor
adjusts A, B, the menu D-pad and bottom ENTER/START separately. Apply these values,
then Save the editor. Cancel leaves the saved layout intact. The wrench stays
reachable at at least 25% opacity. When a physical Android gamepad connects,
gameplay touch controls hide; the wrench remains. Disconnecting restores touch.

## Experimental build from the executable alone

For the Android test branch, put the supported Xbox USA executable in
`C:\Games\DefJamFFNY-data\extracted\default.xbe` outside the checkout.
With the prerequisites above and Python Capstone installed, run from the repo root:

```powershell
.\android\Compilar-DefJam-Android.ps1 -DataDir "C:\Games\DefJamFFNY-data" -XbeOnly -FetchDependencies -Regenerate -Variant Release
```

The explicit switch verifies executable size and SHA-256 only. Leave it out for
full dump validation. The game still requires its original assets on the phone.
Omit -FetchDependencies when Gradle dependencies are cached. See ANDROID-POSE-TEST.md
for local signing. A fresh debug keystore cannot update a differently signed APK.
