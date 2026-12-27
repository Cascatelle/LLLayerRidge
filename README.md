# LLLayerRidge (3LR)

[简体中文](README.zh-CN.md)

LLLayerRidge is a Direct3D 12 mod for **Minecraft Bedrock Edition**. It renders cached terrain, water, and structures beyond the game's render distance using levels of detail (LOD).

Maintained by **伊希娅**. Original authorship, third-party contributions, and licenses are credited in the project and its dependencies.

## Features

- **Extended render distance and persistent caching.** Starts at 128 chunks and supports 16–4,096 chunks. LMDB and Zstd store terrain by world and dimension. Singleplayer can scan saves in the background with read-only access and pre-generate terrain. On multiplayer, the cache grows as the server sends chunks.
- **GPU-driven LOD.** Uses 32³-voxel palettes, an octree with levels 0–9, a paged GPU buffer, and GPU frustum and Hi-Z culling with `ExecuteIndirect`.
- **In-game settings.** Open **3LR Settings** from the pause menu for Low, Balanced, High, and Ultra presets, quality controls, pre-generation progress, and cache maintenance.
- **Vanilla and Arke rendering.** Works with Classic DX12, Vibrant Visuals, and vanilla ray tracing (DXR). To render distant terrain with shader packs, install an Arke build that supports the LOD provider v2 interface.
- **Terrain detail and custom blocks.** Includes smooth grass and leaf colors across biomes, snowy grass sides, thin surface decorations, and offline model baking for complex add-on blocks.

## Requirements

| Component | Version |
| --- | --- |
| System | Windows x64 with Direct3D 12 |
| Minecraft Bedrock | `1.26.60.5` |
| Launcher | LeviLauncher |
| Mod loader | LeviLamina Client `26.60.9` |
| Optional mod | UtilityRenderDistanceExpansion |

## Installation

### Import in LeviLauncher

1. Close Minecraft and choose a `1.26.60.5` instance with **LeviLamina Client `26.60.9`** installed.
2. Open the instance's **Mods** or **Content** page and import the release ZIP. Its top level contains `manifest.json`.
3. Enable **LLLayerRidge** and launch the game.

### Install with Lip

Run this from the instance directory with LeviLamina Client `26.60.x` installed.

```powershell
lip install github.com/Cascatelle/LLLayerRidge
```

Lip installs the release under `mods/LLLayerRidge/` and preserves the existing `config/config.json`. Before publishing a release, run `python tools/check_tooth.py` to verify the package metadata.

### Install manually

Open the instance folder from LeviLauncher. Extract the release so `manifest.json` and `lllayerridge.dll` are directly inside `mods/LLLayerRidge/`. Keep `resource_packs/3lr_pause/` alongside them inside that same folder so the pause menu and HUD can load their UI assets.

## Usage

- Press **Esc** in a world and open **3LR Settings** to adjust quality, LOD distance, pre-generation, and the cache.
- **Language** in **3LR Settings → Quality** controls the pause button, settings, HUD and loading text. **Auto** follows Minecraft's language. Supported UI languages: English, Simplified Chinese, Traditional Chinese, Japanese, Korean, German, French, Spanish, Portuguese (Brazil) and Russian; unsupported game languages fall back to English. The config key `uiLanguage` accepts `"auto"`, `"en-US"`, `"zh-CN"`, `"zh-TW"`, `"ja-JP"`, `"ko-KR"`, `"de-DE"`, `"fr-FR"`, `"es-ES"`, `"pt-BR"` or `"ru-RU"`.
- **Hide vanilla distance fog** defaults to **On** in Simple and Fancy graphics. It moves native terrain fog beyond the visible view during rendering, including at wide field of view. **LOD fog range** controls distant terrain separately. Set `"hideVanillaDistanceFog": false` in the config to restore the game's distance fog. Vibrant Visuals and ray tracing keep their native fog.
- **Vanilla edge blending** defaults to **Off**. With it off, 3LR protects pixels where vanilla terrain wrote depth and fills open gaps with distant terrain. This setting can be changed separately from fog in **Quality** or with `blendLodAtVanillaEdge` in the config.
- When updating, install both the DLL and the new `resource_packs/3lr_pause/` from the release ZIP to refresh the pause menu.
- **F9** toggles LOD visibility. Chunk collection continues in the background.
- **F10** reloads `mods/LLLayerRidge/config/config.json`.
- For GPU A/B testing, `"debugDisableMeshShaders": true` forces `DrawIndexed`; `false` allows batched mesh dispatch on supported devices. Reload with F10 or restart. Check the first completed terrain draw in the log for `path=MeshShader-Batched` or `path=DrawIndexed`. `"lodHiZ": false` disables Hi-Z independently. If D3D12 is lost, the LOD bridge logs the failed result and the `GetDeviceRemovedReason` value.
- The LOD cache lives in `mods/LLLayerRidge/data/worlds/v2/`, separate from the Minecraft save.

### Optional Tessera bridge

- With a Tessera build that exposes API 5, 3LR calls `tessera_block_faces`,
  `tessera_block_geometry` and `tessera_texture_png` directly at runtime through
  `GetProcAddress`, asking for one block name (states empty for now, so block-level). Tessera is
  not linked and remains optional.
- Per-state rules (3LR must keep the state key) and full 3D models in the distance are left for a
  later stage; the near view keeps using Tessera.
- Connected textures (CTM) are resolved in the LOD mesh through Tessera API 6: the v2 mesher
  selects faces by neighbour mask. Full-face methods (ctm / horizontal / vertical / fixed / random /
  repeat / top) are supported; compact falls back only when all four quarters match; overlay is
  not connected yet.
- After resource packs or Tessera rules reload, 3LR reopens its current LOD session and rebuilds
  the material atlas, including after `F3+R`.

## Build from source

Use Windows x64, xmake `3.1.1`, LLVM `clang-cl`, Visual Studio 2022 linker tools, and Windows SDK `10.0.26100.0` with `dxc.exe`. Set the `DXC_PATH` environment variable if `dxc.exe` is installed elsewhere.

```powershell
$env:Path = "C:\Program Files\LLVM\bin;$env:Path"
xmake f -p windows -a x64 -m release --vs=2022 --vs_sdkver=10.0.26100.0 --with_bedrock=y --target_type=client
xmake build -a
.\tools\package_release.ps1
```

The mod DLL is written to `bin/LLLayerRidge/lllayerridge.dll`. Use `--with_bedrock=n` to build the standalone libraries and tests.

## Dependencies

LeviLamina, LMDB, Zstd, zlib, Snappy, SQLite, nlohmann/json, stb, and glm.

## License

GNU Lesser General Public License v3.0 (LGPL-3.0). See [LICENSE](LICENSE).
