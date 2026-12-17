# WD_TonkaTools

Load Watch_Dogs (2014) mod packs in a configurable order without replacing the game's archives.

## Installation & Config

Place `WD_TonkaTools.asi` and `WD_TonkaTools.ini` beside `Watch_Dogs.exe` with Ultimate ASI Loader. TonkaPatch is not required. If you use NexusTools, you can keep using it without installing TonkaTools.

Put each pack in its own folder under `data_win64\TonkaTools`. Use game-relative loose files or a FAT/DAT pair named after the folder. A matching archive takes precedence over loose files in the same folder. Flat FAT/DAT pairs are also supported.

Launch once to discover packs. Move whole sections in `WD_TonkaTools.ini` to change priority. The first enabled pack wins each conflicting file. Check `WD_TonkaTools.log` for conflicts. Restart after changes.

An optional `pack.ini` can set the display name and suggest an initial position using folder IDs. Existing sections keep their order.

```ini
[Pack]
Name=City Signs
Description=Replace worn shop signs around Chicago.
Before=city_textures
```

Only install native packs from sources you trust. They can run DLLs or ASIs listed in their manifest.

## Building

From this directory with Visual Studio 2026 and ClangCL:

```powershell
cmake -S . -B ../build/tt -A x64 -T ClangCL
cmake --build ../build/tt --config Release
ctest --test-dir ../build/tt -C Release
```

## Acknowledgements

- [Gibbed](https://github.com/gibbed) for [Disrupt Tools](https://github.com/gibbed/Gibbed.Disrupt).
- [ThirteenAG](https://github.com/ThirteenAG) for [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader).
- [cursey](https://github.com/cursey) for [safetyhook](https://github.com/cursey/safetyhook).
- [metayeti](https://github.com/metayeti) for [mINI](https://github.com/metayeti/mINI).
- [gabime](https://github.com/gabime) for [spdlog](https://github.com/gabime/spdlog).
