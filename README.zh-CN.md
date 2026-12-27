# LLLayerRidge (3LR)

[English](README.md)

面向 **Minecraft 基岩版（Bedrock）** 的 Direct3D 12 远景 LOD 渲染模组，在原版视距之外绘制持久化地形、水体与建筑。

维护：**伊希娅** · 原作者与第三方贡献及许可保持不变。

## 主要特性

- **超远视距与持久化缓存**：默认 128 区块（可调 16–4,096 区块），基于 LMDB + Zstd 按世界与维度持久化存储；单人后台只读扫描存档并支持预生成，联机随已接收区块逐步累积。
- **GPU 驱动多级 LOD**：32³ 调色板体素、LOD 0–9 八叉树、分页 Mega-Buffer 与 GPU 视锥 / Hi-Z 剔除（`ExecuteIndirect`）。
- **原生暂停菜单设置**：按 `Esc` 进入 **3LR 远景设置**，内置低配 / 均衡 / 高画质 / 极致预设、画质细节滑块、预生成进度与缓存维护。
- **原版渲染与 Arke 光影**：支持原版 Classic DX12、灵动视效（Vibrant Visuals）与原版光追（DXR）。如需让光影包渲染远景，请安装支持 LOD provider v2 接口的 Arke 构建。
- **自然细节与自定义方块**：支持全群系草/叶/枯叶平滑过渡、积雪草侧面、地表薄层装饰，以及附加包复杂方块的离线 6 面软件模型烘焙。

## 运行环境

- **系统**：Windows x64（Direct3D 12）
- **游戏**：Minecraft Bedrock `1.26.60.5`
- **启动器**：LeviLauncher
- **加载器**：LeviLamina Client `26.60.9`
- **可选**：UtilityRenderDistanceExpansion（非必需）

## 安装与使用

### 方式一：通过 LeviLauncher 导入（推荐）

1. 退出游戏，打开 **LeviLauncher**，选择已安装 **LeviLamina `26.60.9`** 的 `1.26.60.5` 实例。
2. 进入实例的 **模组（Mods）** / **内容（Content）** 页面，点击 **导入（Import）** 或直接拖入发布包 `.zip`（压缩包根目录直接包含 `manifest.json`）。
3. 确认 `LLLayerRidge` 已启用，启动游戏即可。

### 方式二：通过 Lip 安装

仓库根目录带 `tooth.json`，装到已安装客户端 LeviLamina `26.60.x` 的实例：

```powershell
lip install github.com/Cascatelle/LLLayerRidge
```

`tooth.json` 把发布包 `LLLayerRidge-<version>-Windows-x64.zip` 解压到 `mods/LLLayerRidge`，并保留已有 `config/config.json`。
发版前跑一次 `python tools/check_tooth.py` 校验清单与构建版本/打包脚本一致。

### 方式三：手动安装到实例目录

在 LeviLauncher 中打开该实例目录，新建 `mods/LLLayerRidge/` 并将发布包内容解压到该目录下，保持以下结构：

```text
<实例目录>/mods/LLLayerRidge/
├── manifest.json
├── lllayerridge.dll
└── resource_packs/
    └── 3lr_pause/
```

> 请勿直接散装解压到 `mods/` 根目录或多套一层 `LLLayerRidge/LLLayerRidge/`，也不要只复制 `.dll` 或删除 `resource_packs/3lr_pause/`（暂停菜单 **3LR 远景设置** 依赖该目录）。

### 使用说明

- 进入世界后，按 `Esc` 打开 **3LR 远景设置** 调整预设、视距、预生成与缓存。
- **`F9`**：隐藏 / 显示实时远景（隐藏期间仍会后台采集）。
- **`F10`**：热重载 `mods/LLLayerRidge/config/config.json`。
- GPU 对照测试：`"debugDisableMeshShaders": true` 强制使用 `DrawIndexed`，`false` 允许在支持的设备上使用批量网格派发。按 F10 重载或重启，首次完成远景绘制后在日志中确认 `path=MeshShader-Batched` 或 `path=DrawIndexed`。`"lodHiZ": false` 单独关闭 Hi-Z。发生 D3D12 设备丢失时，LOD bridge 会记录失败结果和 `GetDeviceRemovedReason` 的值。
- 在 **3LR 远景设置 → 画质 → 界面语言** 中，可设置暂停按钮、菜单、HUD 和加载文字的语言。**自动**跟随 Minecraft 的语言，支持 English、简体中文、繁體中文、日本語、한국어、Deutsch、Français、Español、Português (Brasil) 和 Русский；游戏语言不在列表内时回退到英语。`config.json` 中的 `uiLanguage` 可设为 `"auto"`、`"en-US"`、`"zh-CN"`、`"zh-TW"`、`"ja-JP"`、`"ko-KR"`、`"de-DE"`、`"fr-FR"`、`"es-ES"`、`"pt-BR"` 或 `"ru-RU"`。
- **隐藏原版距离雾**在简单与精美画质下默认开启。绘制原版地形时，距离雾会移到当前视野之外，宽视野下也有效。可通过 **远景雾气范围** 单独调节远景雾。将 `hideVanillaDistanceFog` 设为 `false` 可恢复游戏的距离雾。灵动视效和光线追踪保留原版雾效。
- **原版边缘混合**默认关闭。关闭时，3LR 会保留原版地形已写入深度的像素，并在可见空隙中绘制远景。此选项可在**画质**中独立调节，也可修改配置项 `blendLodAtVanillaEdge`。
- 更新时请同时安装发布包中的 DLL 和新版 `resource_packs/3lr_pause/`，以更新暂停菜单。
- 快速飞入尚未生成或未缓存的区域时，远景需要等到地形数据可用后才能填补空隙。
- 缓存文件位于 `mods/LLLayerRidge/data/worlds/v2/`，与原版存档相互独立。

### 与 Tessera 配合（可选）

- 安装带 API 5 的 Tessera 后，3LR 在运行时通过 `GetProcAddress` 直接调用
  `tessera_block_faces` / `tessera_block_geometry` / `tessera_texture_png`，按方块名（当前
  `states` 传空，即块级）取得 Tessera 解析后的面材质、几何和烘焙贴图；没有 Tessera 时
  行为不变，不需要在构建或加载时链接 Tessera。
- 逐方块状态规则（3LR 需要保存状态键）和完整 3D 模型的远景表现仍由后续阶段处理；
  近景继续由 Tessera 负责。
- 连接纹理（CTM）通过 Tessera API 6 在 LOD 网格中按邻接重新选择贴图；当前覆盖全脸 CTM
  方法（ctm / horizontal / vertical / fixed / random / repeat / top），compact 只有在四象限
  一致时才能回退为单图，overlay 尚未接入。
- 资源包或 Tessera 规则重载后，3LR 会重开当前 LOD 会话并重建材质；`F3+R` 后不会留下半旧图集。

## 从源码构建

环境要求：Windows x64、xmake `3.1.1`、LLVM `clang-cl`、Visual Studio 2022 链接工具、Windows SDK `10.0.26100.0`（含 `dxc.exe`，可通过环境变量 `DXC_PATH` 自定义路径）。

```powershell
$env:Path = "C:\Program Files\LLVM\bin;$env:Path"
xmake f -p windows -a x64 -m release --vs=2022 --vs_sdkver=10.0.26100.0 --with_bedrock=y --target_type=client
xmake build -a
.\tools\package_release.ps1
```

构建产物位于 `bin/LLLayerRidge/lllayerridge.dll`，仅编译独立库与测试时可使用 `--with_bedrock=n`。

## 第三方依赖

`LeviLamina`、`LMDB`、`Zstd`、`zlib`、`Snappy`、`SQLite`、`nlohmann/json`、`stb`、`glm`。

## 许可协议

本项目采用 **GNU Lesser General Public License v3.0（LGPL-3.0）** 开源，详见 [LICENSE](LICENSE)。原作者与第三方依赖的贡献及许可保持不变。
