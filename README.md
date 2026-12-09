# WD_TonkaPatch

**TonkaPatch** is an ASI plugin for Watch_Dogs (2014) that can:

- Reduce the splash screen wait and remove hardware detection flicker.
- Correctly map the game's 5.1 audio to stereo and 7.1 outputs.
- Fix missing audio on S/PDIF and Dolby/DTS digital outputs.
- Enable flip-model borderless presentation for VRR and uncapped framerates.
- Replace TXAA with NVIDIA DLAA.
- Enable NVIDIA DLSS Frame Generation on supported RTX GPUs.
- Adjust HBAO+ intensity.
- Correct ultrawide FOV and related HUD positioning.
- Apply 16x anisotropic filtering to material textures at every texture quality setting.
- Skip the Ubisoft logo and savegame disclaimer.
- Keep the game running when it loses focus.
- Fix coat physics at high framerates.
- Restore the 30 FPS appearance of rain at high framerates.
- Fix exaggerated sideways movement when sprinting at high framerates.
- Restore the 30 FPS firing rate for sustained automatic fire at high framerates.
- Toggle online invasions and leave stuck online sessions with a configurable hotkey.
- Show a message when another player invades.
- Use the active network adapter for online play, ignoring secondary or virtual adapters.
- Unlock the Gold D50, MP-412 and R-33B ULC weapons.
- Unlock Notoriety perks and Online Contract rewards without the need for online play.
- Fix the profiler not opening at driving speeds.
- Remove civilian reputation penalties and reward civilian injuries and kills.
- Remove mouse acceleration and camera turn speed limits.
- Use the original menu cursor without framerate lag.
- Restore impulse trigger rumble on Xbox controllers.
- Fix autoplay music in vehicles being turned on after leaving the audio settings.
- Fix the pause menu ambient music not playing.
- Restore pistol slide blowback and lock the slide back on an empty magazine.
- Disable the magnetic aim assist.
- Reduce texture streaming stutter.
- Use more CPU cores for the engine's frame jobs.

## Optional game data add-on

- Add fast travel points to unlocked ctOS towers.
- Make vanilla street events far more frequent.
- Increase pedestrian, traffic and parked car density.
- Allow System Keys to be bought at pawn shops.
- Reduce excessive ragdoll damage at high framerates.
- Fix rigid turning when walking in stealth with a pistol or rifle.
- Fix the phone zoom out animation rarely playing after a respawn.
- Restore rain ripples on street puddles.
- Fix Bedbug falling through his house floor in Not a Job for Tyrone.
- Add depth of field to takedown cameras.

## Installation & Config

Place `WD_TonkaPatch.asi`, `WD_TonkaPatch.ini`, `nvngx_dlss.dll` and the `streamline` folder beside the game's executable.

For the optional game data features, install `WD_TonkaPatch_GameData.asi` and `WD_TonkaPatch_GameData.ini` beside the core. Leave the add-on out if you already have mods that change the same game data.

Configure each plugin in its own INI. Restart the game after changing game data options.

## Building

Requires CMake 3.28 or newer, Git, and Visual Studio 2026 with the C++ tools, Windows SDK and Clang (ClangCL) components.

```powershell
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release
```

## Acknowledgements

- [PlayDay](https://github.com/playday3008) for [PatchFix](https://github.com/playday3008/PatchFix).
- [Sergioba99](https://github.com/Sergioba99) for [WDForceStereo](https://github.com/Sergioba99/WDForceStereo).
- [JG7834](https://github.com/JG7834) for [WDAudioFix](https://github.com/JG7834/WD-Proper-Audio-Fix).
- [Lyall](https://codeberg.org/Lyall) for [WatchDogsFix](https://codeberg.org/Lyall/WatchDogsFix).
- [lnx00](https://github.com/lnx00) for [game-patches](https://github.com/lnx00/game-patches).
- [HRVAT007](https://github.com/HRVAT007) for [wd-rawinput](https://github.com/HRVAT007/wd-rawinput).
- [Gibbed](https://github.com/gibbed) for [Disrupt Tools](https://github.com/gibbed/Gibbed.Disrupt).
- [Troplo](https://github.com/Troplo) for [NexusTools](https://wd.troplo.com/).
- [The Silver](https://www.nexusmods.com/profile/TheSilverOne) for [Living_City](https://www.nexusmods.com/watchdogs/mods/81).
- [TXGT](https://www.nexusmods.com/profile/txgt) for [Variety Pack](https://www.nexusmods.com/watchdogs/mods/30).
- [Deebz__](https://www.youtube.com/@dummiesboy) for [Ragdoll FPS Damage Fix](https://www.youtube.com/watch?v=UMuu-2GW1tE) and [Phone Zoom Animation Fix](https://discord.com/channels/345656208411328514/345749110357229580/368182790707085332).
- [miru](https://discord.com/users/262441995153178625) for [Stealth Walk Movement Fix](https://discord.com/channels/345656208411328514/345749110357229580/830130630153994251) and [Water Puddle Ripple Effect](https://discord.com/channels/345656208411328514/345749110357229580/867063588372217856).
- [HeySlickThatsMe](https://www.nexusmods.com/profile/HeySlickThatsMe) for [Depth of Field During Takedowns](https://discord.com/channels/345656208411328514/345749110357229580/1401090317335134279).
- [Fireboyd78](https://github.com/Fireboyd78) for [DisruptEd](https://github.com/Fireboyd78/DisruptEd).
- [cagil99](https://www.nexusmods.com/profile/cagil99) for [High FPS Coat Physics Fix](https://www.nexusmods.com/watchdogs/mods/619).
- [hardVatsuki](https://www.nexusmods.com/profile/hardVatsuki) for [ULC Weapons](https://www.nexusmods.com/watchdogs/mods/574).
- [Blasman](https://github.com/Blasman) for [Disconnect from Online Session](https://www.nexusmods.com/watchdogs/mods/319) and [Revered Vigilante](https://www.nexusmods.com/watchdogs/mods/406).
- [rse4](https://www.nexusmods.com/profile/rse4) for [systemdetection64 PATCHED](https://www.nexusmods.com/watchdogs/mods/476).
- [amamayala](https://www.nexusmods.com/profile/amamayala) for [HBAO Plus Intensity Adjustment](https://www.nexusmods.com/watchdogs/mods/515).
- [NVIDIA](https://github.com/NVIDIA) for the [DLSS SDK](https://github.com/NVIDIA/DLSS) and [Streamline](https://github.com/NVIDIA-RTX/Streamline).
- [ThirteenAG](https://github.com/ThirteenAG) for [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) and [Hooking.Patterns](https://github.com/ThirteenAG/Hooking.Patterns).
- [cursey](https://github.com/cursey) for [safetyhook](https://github.com/cursey/safetyhook).
- [metayeti](https://github.com/metayeti) for [mINI](https://github.com/metayeti/mINI).
- [gabime](https://github.com/gabime) for [spdlog](https://github.com/gabime/spdlog).
