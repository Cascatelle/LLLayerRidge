# HorizonBedrock M0 Empirical CPU & D3D12 Pass Topology Report

**Target Baseline**: Minecraft Bedrock Edition `1.26.60.5` (`1.26.60.05` GDK x64) + LeviLamina Client `26.60.9`  
**Test Hardware**: NVIDIA GeForce RTX 4060 Laptop GPU (2560×1382 offscreen Be.D.D. client)  
**Test Harness**: Automated Be.D.D. `0.4.0` dual-slot isolated verification (`tools/bedd_m0_driver.mjs`)

---

## 1. CPU Frame Ordering, Camera & SubChunk Findings (All 3 Modes)

1. **Frame Hook Ordering (Single Render Thread)**:
   - Identical across Vanilla Classic, Vanilla Vibrant Visuals, and Arke + Photon 1.4:
     `LevelRendererPlayer::setupCamera(alpha)` -> `LevelRendererPlayer::$setupFog` -> `LevelRendererPlayer::setupCamera(alpha)` -> `LevelRenderer::renderLevel`.
2. **Camera & Projection Convention (`PlayerRenderingParameters`)**:
   - **Camera-relative `mView`**: Pure 3×3 orthonormal rotation matrix with zero translation; `mWorldOrigin = -mCameraPos`.
   - **Standard-Z D3D `[0, 1]` RH `mProjection`**:
     - `m32 = -1`, `m33 = 0`, `m22 = -1.0000199`, `m23 = -0.0500005` -> `near = 0.05`, `far ≈ 2512.0` (`itemInHandProj`: `near = 0.05`, `far = 256.0`).
     - Verified identical across Vanilla and Arke.
3. **Live SubChunk Capture (`HorizonBedrock 0.1.0-m0.3`)**:
   - Sampling loaded chunks from `Level::getDimension` -> `Dimension::getBlockSourceFromMainChunkSource` around `cameraPos` (radius 0..3) captured **64 populated SubChunks (`placeholders = 0`, `unknownBlocks = 0`, `captureComplete = true`, `droppedRecords = 0`)**:
     - Vanilla: `21` negative-Y sections, `22` waterlogged extra-layer (`mBlocksReadPtr[1]`) sections, `13` LOD0 tiles, `17,700` opaque greedy quads + `937` water quads.
     - Arke + Photon 1.4: `21` negative-Y sections, `22` waterlogged extra-layer sections, `13` LOD0 tiles, `17,746` opaque greedy quads + `1,091` water quads.
4. **D3D12 Hook Bootstrap & Offscreen Present Behavior**:
   - `HorizonMod::load()` executes prior to GDK graphics runtime initialization (`D3D12CreateDevice` fails with `0x887A0004 DXGI_ERROR_UNSUPPORTED` if called directly in `load()`).
   - Hooking exported `d3d12.dll!D3D12CreateDevice` and `dxgi.dll!CreateDXGIFactory{,1,2}` via LeviLamina's chainable `ll::memory::hook` during `load()` cleanly intercepts real factory/device/swapchain creation for both `Minecraft.Windows.exe` and `arke.dll`, with **37/37 hooks installed**, zero errors, and full coexistence with `Arke 0.1.0`, `Lamium 0.8.0`, `YsmBedrock 0.29.44`, and `BeDD 0.4.0`.
   - Offscreen Be.D.D. windows return `DXGI_STATUS_OCCLUDED` (`0x087A0001`, `SUCCEEDED(hr) == true`) from `Present`; frame tracking must check `SUCCEEDED(hr)` rather than `hr == S_OK`.

---

## 2. Empirical D3D12 Pass Topology (All 3 Pipelines)

All three pipelines share **Standard-Z `[0, 1]` (`ClearDepth = 1.0`)** on `D24_UNORM_S8_UINT` (24-bit depth, 8-bit stencil), on a single primary `DIRECT` `ID3D12CommandQueue`, submitting `SUB[0]` before DXGI/Present.

### Mode 1: Arke `0.1.0` + Photon `v1.4` Iris Shader Pipeline (`ArkeL1Composite`)
- **Structure**: `SUB[0]` submits 11–12 command lists from `arke.dll` on the game's `DIRECT` queue.
  - `CL[0]..CL[5]`: Bedrock buffer uploads & SwapChain clear.
  - `CL[6]` (**90 passes, all recorded by `arke.dll`** with explicit debug names):
    - `P#7`–`P#16`: Clear `shadowtex0`, `colortex0..13`, and `depthtex0` (`DXGI_FORMAT_R24G8_TYPELESS`, `2560×1382`, `ms=1`, `ALLOW_DEPTH_STENCIL`, **no `DENY_SHADER_RESOURCE`**, `CLR_D = 1.0`).
    - `P#18`–`P#19`: Shadow map (`2048×2048`, `shadowtex0` -> `shadowtex1`).
    - `P#21`–`P#22`: GBuffer opaque terrain & entities -> `colortex1 main` + `depthtex0`.
    - `P#24`: `CopyResource(depthtex0 -> depthtex2)` (opaque depth).
    - `P#25`: First-person hand -> `colortex1 main` + `depthtex0`.
    - `P#26`: `CopyResource(depthtex0 -> depthtex1)` (opaque + hand depth).
    - `P#27`–`P#54`: Deferred lighting, sky, volumetric clouds -> `colortex0 alt` (`R11G11B10_FLOAT`).
    - `P#55`: Water/translucent -> `colortex13 main` + `depthtex0`, then `depthtex0` transitions to `DEPTH_READ|NON_PIXEL_SHADER_RESOURCE|PIXEL_SHADER_RESOURCE`.
    - `P#56`–`P#86`: Composite / reflections / fog / bloom / TAA (`colortex0 main/alt`).
    - `P#87`: Final tonemap -> `arke final` (`R8G8B8A8_UNORM 2560×1382`).
    - `P#88`: Temporal history copies (`colortex4..14 alt -> main`).
    - `P#89`: Blit `arke final` (in `PIXEL_SHADER_RESOURCE`) -> SwapChain back buffer `SC#i` (`R8G8B8A8_UNORM`, in `RENDER_TARGET`).
  - `CL[7]..CL[9]`: Bedrock clears UI depth and renders HUD/OreUI onto `SC#i`.
  - `CL[10]`: Transitions `SC#i: RENDER_TARGET -> PRESENT`.
- **Verified Splice Point (`ArkeL1Composite`)**:
  - Splice our isolated `HorizonLodCmdList` into `ExecuteCommandLists` **immediately after `CL[6]` and before `CL[7]`**.
  - Zero edits to Arke's command list. `SC#i` is already in `RENDER_TARGET`; `depthtex0` (`R24G8_TYPELESS`, containing opaque + hand + water depth) and `arke final` (`R8G8B8A8_UNORM`, containing rendered sky/horizon color) are both already in `PIXEL_SHADER_RESOURCE`.

### Mode 2: Vanilla Vibrant Visuals / Deferred (`graphics_mode:2`, `VanillaDeferredHdr`)
- **Structure**: `SUB[0]` submits 77 command lists from `Minecraft.Windows.exe`.
  - `CL[9]..CL[16]`: GBuffer MRTs (`R16G16B16A16_UINT`, `R8G8B8A8_UNORM`, `R16G16B16A16_FLOAT`) + main scene depth (`R24G8_TYPELESS`, `2560×1382`, `ms=1`, `ALLOW_DEPTH_STENCIL`, **no `DENY_SHADER_RESOURCE`**, `CLR_D = 1.0`).
  - `CL[18]..CL[20]`: Prepass & depth copy (`CopyTextureRegion`), linear depth `R32_FLOAT`.
  - `CL[26]..CL[42]`: `2048×2048 D16_UNORM` shadows + deferred lighting.
  - `CL[43]..CL[48]`: HDR Scene Color (`R11G11B10_FLOAT 2560×1382`, `ms=1`) receives lit opaque (`CL[43]`), translucent/water (`CL[44]..CL[46]`), and sky/atmosphere (`CL[47]..CL[48]`).
  - `CL[49]..CL[55]`: Clouds (`CL[50]..CL[51]`), weather/rain (`CL[52]`), and item-in-hand (`CL[53]..CL[55]`, using separate hand DSV).
  - `CL[56]..CL[73]`: 6-level Bloom pyramid + auto-exposure + tonemapping.
  - `CL[74]..CL[76]`: Blit to `SC#i`, draw HUD/OreUI, transition `SC#i -> PRESENT`.
- **Verified Splice Point (`VanillaDeferredHdr`)**:
  - Splice `HorizonLodCmdList` into `ExecuteCommandLists` **immediately after `CL[48]` (sky/atmosphere into HDR `R11G11B10_FLOAT` with `DSV=none`) and before `CL[49]` (clouds/rain/hand/bloom/tonemap/HUD)**.
  - Temporarily transition main scene depth (`R24G8_TYPELESS`) `DEPTH_WRITE -> PIXEL_SHADER_RESOURCE`, composite LOD into `R11G11B10_FLOAT` (HDR), and restore depth to `DEPTH_WRITE`. Clouds, rain, hand, bloom, tonemapping, and HUD all render natively on top of LOD.

### Mode 3: Vanilla Classic / Fancy DX12 (`graphics_mode:1`, `VanillaClassicDx12`)
- **Structure**: `SUB[0]` submits 23 command lists from `Minecraft.Windows.exe`.
  - `CL[5]`: Clear scene color (`R8G8B8A8_UNORM 2560×1382`, `ms = gfx_msaa` e.g. 1 or 2) + scene depth (`DXGI_FORMAT_D24_UNORM_S8_UINT`, concrete non-typeless format, `ms = gfx_msaa`, `CLR_D = 1.0`).
  - `CL[6]..CL[17]`: Opaque terrain, entities, sky, water, rain into scene color + scene depth.
  - `CL[18]`: Mid-frame `ClearDepthStencilView(D = 1.0, S = 0)` on scene depth before hand & UI.
  - `CL[19]..CL[21]`: First-person hand + HUD/OreUI.
  - `CL[22]`: `ResolveSubresource(msaaColor -> SC#i)` (when `ms > 1`) and transition `SC#i -> PRESENT`.
- **Verified Splice Point (`VanillaClassicDx12`)**:
  - Splice `HorizonLodCmdList` into `ExecuteCommandLists` **immediately before `CL[18]` (the mid-frame `ClearDepthStencilView` preceding hand & UI)**.
  - Because `D24_UNORM_S8_UINT` is non-typeless and may be MSAA (`ms = 2/4`), composite via **hardware depth test (`DepthEnable = TRUE`, `DepthWriteMask = ZERO`, `DepthFunc = LESS`, `SampleDesc.Count = ms`) outputting host Standard-Z `SV_Depth`** directly against the live scene DSV (zero depth copy, zero typeless SRV requirement, per-sample MSAA occlusion, hand + HUD + resolve run natively on top).
