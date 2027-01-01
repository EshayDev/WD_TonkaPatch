# WD_TonkaPatch

**TonkaPatch** is an ASI plugin for Watch_Dogs (2014) that can:

- Reduce the splash screen wait and remove hardware detection flicker.
- Correctly map the game's 5.1 audio to stereo and 7.1 outputs.
- Fix missing audio on S/PDIF and Dolby/DTS digital outputs.
- Enable flip-model borderless presentation for VRR and uncapped framerates.
- Fill the screen in borderless mode at lower game resolutions.
- Upscale or apply native resolution anti-aliasing with NVIDIA DLSS, AMD FSR or Intel XeSS.
- Generate additional frames with NVIDIA DLSS, AMD FSR or Intel XeSS Frame Generation.
- Adjust HBAO+ intensity.
- Correct ultrawide FOV and related HUD positioning.
- Apply 16x anisotropic filtering to material textures at every texture quality setting.
- Skip the Ubisoft logo and savegame disclaimer.
- Keep the game running when it loses focus.
- Fix coat physics at high framerates.
- Restore the 30 FPS appearance of rain at high framerates.
- Fix exaggerated strafing when sprinting at high framerates.
- Restore the 30 FPS firing rate for sustained automatic fire at high framerates.
- Toggle online invasions and leave stuck online sessions with a configurable hotkey.
- Show a message when another player invades.
- Use the active network adapter for online play, ignoring secondary or virtual adapters.
- Remove mouse acceleration and camera turn speed limits.
- Use the original menu cursor without framerate lag.
- Restore impulse trigger rumble on Xbox controllers.
- Fix autoplay music in vehicles being turned on after leaving the audio settings.
- Fix the pause menu ambient music not playing.
- Restore pistol slide blowback and lock the slide back on an empty magazine.
- Disable the magnetic aim assist.
- Reduce texture streaming stutter.
- Use more CPU cores for the engine's frame jobs.

## Installation & Config

Place `WD_TonkaPatch.asi`, `WD_TonkaPatch.ini`, the included DLLs and the `streamline` folder beside the game's executable.

Configure settings in `WD_TonkaPatch.ini`.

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
- [Troplo](https://github.com/Troplo) for [NexusTools](https://wd.troplo.com/).
- [cagil99](https://www.nexusmods.com/profile/cagil99) for [High FPS Coat Physics Fix](https://www.nexusmods.com/watchdogs/mods/619).
- [Blasman](https://github.com/Blasman) for [Disconnect from Online Session](https://www.nexusmods.com/watchdogs/mods/319).
- [rse4](https://www.nexusmods.com/profile/rse4) for [systemdetection64 PATCHED](https://www.nexusmods.com/watchdogs/mods/476).
- [amamayala](https://www.nexusmods.com/profile/amamayala) for [HBAO Plus Intensity Adjustment](https://www.nexusmods.com/watchdogs/mods/515).
- [AMD](https://github.com/GPUOpen-LibrariesAndSDKs) for the [FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) and [Anti-Lag 2 SDK](https://github.com/GPUOpen-LibrariesAndSDKs/AntiLag2-SDK).
- [Intel](https://github.com/intel) for the [XeSS SDK](https://github.com/intel/xess).
- [NVIDIA](https://github.com/NVIDIA) for the [DLSS SDK](https://github.com/NVIDIA/DLSS) and [Streamline](https://github.com/NVIDIA-RTX/Streamline).
- [ThirteenAG](https://github.com/ThirteenAG) for [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) and [Hooking.Patterns](https://github.com/ThirteenAG/Hooking.Patterns).
- [cursey](https://github.com/cursey) for [safetyhook](https://github.com/cursey/safetyhook).
- [metayeti](https://github.com/metayeti) for [mINI](https://github.com/metayeti/mINI).
- [gabime](https://github.com/gabime) for [spdlog](https://github.com/gabime/spdlog).
