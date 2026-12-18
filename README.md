# Def Jam Android Native Port

An unofficial Android ARM64 port of **Def Jam: Fight for NY**.

**Android port maintained by Contatg.**

**Online multiplayer is based on FFNY Online, created by sweeax-exe and the FFNY Online contributors.** See the [upstream project](https://github.com/sweeax-exe/ffny-online), the [original MIT notice](licenses/FFNY-Online-MIT.txt), the [transport license](licenses/FFNY-Online-GPL-3.0.txt), and the [full credits](CREDITS.md).

## Android 1.5 · Build 138 · V17

**Online multiplayer is working in Android playtesting.** Sign in with Discord and join an Android room through FFNY Online. Standard rooms use lockstep. Rollback is experimental. Ranked play and PC cross-play are disabled.

- Start directly in full screen after granting storage access.
- Tap the main menu posters, swipe to navigate and use the refreshed Xbox controls.
- Choose **30, 60 or 120 FPS** in **Options → Graphics → Display**. The 120 FPS setting applies to live online and offline fights on compatible devices. Menus, pauses and cutscenes stay at up to 60 FPS with that setting.

[Full V17 release notes](releases/v1.5-v17.md) · [Setup](SETUP.md) · [Source and build guide](SOURCE.md) · [Earlier v1.5 preview](releases/v1.5-preview.md)

The combined native client is distributed under GPL-3.0-or-later. Individual components retain their own notices. See [LICENSE](LICENSE) and [credits](CREDITS.md).

## Your original game is required

The original Xbox disc/ISO and extracted game data are not distributed here.
You must extract your own original Xbox disc or ISO and copy the complete game
contents to your phone. An ISO file alone, or `default.xbe` alone, is insufficient.

Required executable location:

`/storage/emulated/0/DefJamFFNY/game/default.xbe`

Create **DefJamFFNY** in the top level of your phone's **internal shared storage**,
then place the extracted game contents inside its **game** folder. This does not
mean the Android system root or the `Android/data` folder.

See the [complete extraction and folder guide](SETUP.md) and [credits](CREDITS.md).

## APKs and updates

When published, official APKs are available from this repository's
[Releases page](https://github.com/contatg/Def-Jam-Android-Native-Port/releases).
Use an update signed with the same signing key to preserve app compatibility.
Keep a backup of your game data and saves; do not uninstall or clear app data
just to install an update.

No particular frame rate is guaranteed. This project is not affiliated with or
endorsed by EA, Xbox, Def Jam or the original rights holders. The game, music,
characters, logos and artwork belong to their respective owners.
