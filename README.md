# WD_TonkaPatch

**TonkaPatch** is an ASI plugin for Watch_Dogs (2014) that can:

- Reduce the splash screen wait and remove hardware detection flicker.
- Correctly map the game's 5.1 audio to stereo and 7.1 outputs.
- Fix missing audio on S/PDIF and Dolby/DTS digital outputs.
- Enable flip-model borderless presentation for VRR and uncapped framerates.
- Replace TXAA with NVIDIA DLAA.
- Adjust HBAO+ intensity.
- Correct ultrawide FOV and related HUD positioning.
- Apply 16x anisotropic filtering to material textures at every texture quality setting.
- Skip the Ubisoft logo and savegame disclaimer.
- Keep the game running when it loses focus.
- Fix coat physics at high framerates.
- Leave stuck online sessions with a configurable hotkey.
- Use the internet-facing network adapter for online play, ignoring virtual and VPN adapters.
- Unlock the Gold D50, MP-412 and R-33B ULC weapons.
- Add optional fast travel to unlocked ctOS towers (requires the data component below).
- Fix the profiler-view toggle becoming unresponsive at driving speeds.
- Remove civilian reputation penalties and reward civilian injuries and kills.
- Remove mouse acceleration and camera turn-speed limits.
- Use the original menu cursor without framerate lag.
- Disable the magnetic aim assist.
- Reduce texture streaming stutter.
- Use more CPU cores for the engine's frame jobs.

## Configuration

Open **`WD_TonkaPatch.ini`** to adjust settings.

## Building

Requires CMake 3.28 or newer, Git, and Visual Studio 2026 with the C++ tools, Windows SDK and Clang (ClangCL) components.

```powershell
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release
```

## Optional ctOS Tower Fast Travel
Build the data component with Python 3.10+ on Windows, using your game's
`data_win64` folder:

```powershell
python tools/build-data.py --data-dir "D:\SteamLibrary\steamapps\common\Watch_Dogs\data_win64" --output build/tower-data
```

Close the game, back up `patch1.dat` and `patch1.fat` from
`data_win64`, then replace them with the tower fast travel pair. Then set
`Enabled=true` under `[Tower Fast Travel]` in `WD_TonkaPatch.ini`.

To revert, close the game, restore both backed-up files and set `Enabled=false`.

## Acknowledgements

- [PlayDay](https://github.com/playday3008) for [PatchFix](https://github.com/playday3008/PatchFix).
- [Sergioba99](https://github.com/Sergioba99) for [WDForceStereo](https://github.com/Sergioba99/WDForceStereo).
- [JG7834](https://github.com/JG7834) for [WDAudioFix](https://github.com/JG7834/WD-Proper-Audio-Fix).
- [Lyall](https://codeberg.org/Lyall) for [WatchDogsFix](https://codeberg.org/Lyall/WatchDogsFix).
- [lnx00](https://github.com/lnx00) for [game-patches](https://github.com/lnx00/game-patches).
- [HRVAT007](https://github.com/HRVAT007) for [wd-rawinput](https://github.com/HRVAT007/wd-rawinput).
- [Gibbed](https://github.com/gibbed) for [Gibbed's Disrupt Tools](https://github.com/gibbed/Gibbed.Disrupt).
- [The Silver](https://www.nexusmods.com/profile/TheSilverOne) for [Living_City](https://www.nexusmods.com/watchdogs/mods/81).
- [Fireboyd78](https://github.com/Fireboyd78) for [DisruptEd](https://github.com/Fireboyd78/DisruptEd).
- [cagil99](https://www.nexusmods.com/profile/cagil99) for [High FPS Coat Physics Fix](https://www.nexusmods.com/watchdogs/mods/619).
- [hardVatsuki](https://www.nexusmods.com/profile/hardVatsuki) for [ULC Weapons](https://www.nexusmods.com/watchdogs/mods/574).
- [Blasman](https://github.com/Blasman) for [Disconnect from Online Session](https://www.nexusmods.com/watchdogs/mods/319) and [Revered Vigilante](https://www.nexusmods.com/watchdogs/mods/406).
- [rse4](https://www.nexusmods.com/profile/rse4) for [systemdetection64 PATCHED](https://www.nexusmods.com/watchdogs/mods/476).
- [amamayala](https://www.nexusmods.com/profile/amamayala) for [HBAO Plus Intensity Adjustment](https://www.nexusmods.com/watchdogs/mods/515).
- [NVIDIA](https://github.com/NVIDIA) for the [DLSS SDK](https://github.com/NVIDIA/DLSS).
- [ThirteenAG](https://github.com/ThirteenAG) for [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) and [Hooking.Patterns](https://github.com/ThirteenAG/Hooking.Patterns).
- [cursey](https://github.com/cursey) for [safetyhook](https://github.com/cursey/safetyhook).
- [metayeti](https://github.com/metayeti) for [mINI](https://github.com/metayeti/mINI).
- [gabime](https://github.com/gabime) for [spdlog](https://github.com/gabime/spdlog).
