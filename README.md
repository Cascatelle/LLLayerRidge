# HorizonBedrock 1.0.0

HorizonBedrock 在 Minecraft 基岩版的原版视距之外绘制已经探索的地形和建筑。默认半径为 128 区块（2048 格），可以调到 256 区块。单人游戏可在后台读取本地存档，传送到新区域会继续扫描。多人游戏用客户端收到的区块逐步建立远景。首次进档时，地平线会随着扫描与网格上传逐步出现。

## 安装与使用

支持 **Windows x64、Minecraft Bedrock 1.26.60.5、LeviLamina 客户端 26.60.9、Direct3D 12**。游戏或加载器版本改变后需重新核对客户端接口。

1. 退出游戏。将构建产物 `bin/HorizonBedrock/` 中的 DLL 和 `manifest.json` 放入游戏实例的 `mods/HorizonBedrock/`。PDB 可用于调试。升级时保留原有 `config/` 和 `data/`。
2. 进入一个已探索的世界。模组首次启动会生成 `mods/HorizonBedrock/config/config.json`。日志中的 `singleplayer=true` 和 `scan finished` 可用来确认已找到存档并完成一次区域扫描。已缓存区域也可直接从 SQLite 加载。
3. 游戏窗口处于前台时，按 **F9** 隐藏或恢复实时远景，隐藏期间仍会采集。编辑并保存配置后按 **F10** 应用下表中的热更新字段。两个按键均按按下边沿触发，冷却 250 毫秒。重载成功和解析失败都会记入日志。

世界缓存在模组的 `data/worlds/<世界键>.sqlite`，维度独立索引。后台只读扫描单人存档的 SSTable 和日志，在模组缓存中合并数据，保留实时方块修改。已有缓存首次升级时，会在扫描到旧瓦片时补充未知群系并重建父级。未探索区域须等待游戏生成并保存。水下、岩浆、细雪、失明或黑暗限制视野时自动暂停绘制，离开后恢复。

## 画面与兼容性

| 宿主管线 | 远景如何融入画面 |
| --- | --- |
| 原版 Classic DX12 | 使用主机深度缓冲遮挡近景，支持 2× MSAA。 |
| 原版 Vibrant Visuals | 在延迟 HDR 管线合成，保留游戏后续的曝光与叠加效果。 |
| Arke 0.1.0 | 根据当前命令列表选择合成位置，用宿主天空为大气和掠射角水面着色。游戏内开关光影后可回落至当前原版管线。 |

草地、树叶和水使用存档或客户端报告的群系染色。顶面与侧面根据实例中的原版资源包取色。水面以视角决定反射强度，玻璃保留材质本色。下界和末地使用独立环境光与维度雾色。1.0.0 候选包的实机验收矩阵包括 Photon v1.4、iterationRP Alpha 0.8.31、Derivative-26.1、春 v2 261018 及上述两条原版管线。

## 配置参考

距离以方块计，`lodRadiusChunks` 单位为区块。快捷键采用 Windows 虚拟键码。诊断开关适用于开发和故障定位。

| 字段 | 默认值 | 生效时机与作用 |
| --- | --- | --- |
| `enableLiveLod` | `true` | F10。启停实时世界会话，要求渲染桥开启且 `pocMode` 为 `off`。 |
| `lodRadiusChunks` | `128` | F10。范围 16–256。更改后按新半径重新调度和预导入。 |
| `extendVanillaFog` | `true` | F10。在原版管线、空气中且已有远景瓦片时延远雾线。 |
| `hdrRadianceScale` | `0.24` | F10。原版延迟 HDR 的输出亮度乘数，范围 0.005–4。 |
| `lodFogStart` | `280` | F10。预览模式的雾起点。实时模式以原版视距的 75%（至少 64 格）为基准，再乘以此值 / 280。 |
| `lodFogEnd` | `2400` | F10。预览模式的雾终点。实时模式结合远景半径按此值 / 2400 缩放。终点至少比起点远 64 格。 |
| `enableLodBridge` | `true` | 重启。启用游戏内 D3D12 渲染桥。 |
| `enableSingleplayerPreImport` | `true` | 重启。在单人存档中预导入相机周边已探索地形。 |
| `toggleLodHotkeyVk` | `120` | 重启。切换实时远景显示，默认 F9。 |
| `reloadConfigHotkeyVk` | `121` | 重启。重新载入配置，默认 F10。 |
| `lodNear` / `lodFar` | `1` / `8192` | 重启。远景独立投影的近、远平面，范围分别为 0.1–128 和 256–65536。 |
| `pocMode` | `"off"` | 重启。`off` 进入正常游戏模式。`occlusion_ring` 显示遮挡测试环，`sqlite_preview` 预览指定缓存。 |
| `pocWorldDbPath` | `""` | 重启。SQLite 预览模式的数据文件路径。 |
| `enableM0CaptureHotkey` / `hotkeyVk` | `false` / `119` | 重启。启用诊断抓帧键及其键码，默认 F8。 |
| `enableSubChunkProbe` | `false` | 重启。启用旧版子区块诊断采样。正常实时会话使用实时采集路径。 |
| `enablePixTrigger` | `true` | 重启。诊断时在 PIX 支持可用时请求 GPU 捕获。 |
| `enableD3d12TopologyProbe` | `false` | 重启。启用 D3D12 命令与资源拓扑诊断。 |
| `maxSampledSubChunksPerCapture` | `64` | 重启。每次诊断最多采样 64 个子区块，设为 0 关闭该项采样。 |
| `autoCaptureOnceAfterFrames` | `0` | 重启。到达指定帧数后自动触发一次诊断，0 关闭。 |

在模组 `data/` 中创建空文件 `trigger_capture` 可请求诊断，结果写入 `data/captures/`。状态日志中的 `importedLod0` 表示本次会话新增的预导入瓦片，`activeGpuTiles` 为 GPU 驻留数，`mode` 和 `splices` 表示最近命中的合成路径和累计插入次数。[捕获手册](docs/M0_CAPTURE_RUNBOOK.md)

## 技术架构

| 模块 | 输入、处理与输出 |
| --- | --- |
| `mc_adapter/v26_60_9` | 从客户端采集子区块快照、相机与特殊雾状态，通过本地服务获取单人存储路径。Minecraft / LeviLamina 头文件只出现在适配层。 |
| `leveldb_importer` | 只读处理当前有效的 LevelDB 表及日志。Data3D 的位打包群系按 section 采样，旧 Data2D 按列采样。损坏的可选群系数据降级，地形继续导入。 |
| `lod_core` | 将 2×2 区块摄取为 32×32 列的 LOD0，保留高度区间、空洞、材料、群系与水层，逐级降采样并合并共面网格。 |
| `lod_engine` / `lod_storage` | 有界队列合并子区块修改，后台生成 LOD0–4 并写入 SQLite WAL。相机驱动对齐的无重叠分级环，内圈依据原版圆形加载范围抑制远景。 |
| `rd_bridge/live` | 根据宿主命令列表选择渲染管线，按世界会话处理瓦片上传、移除、配置和特殊雾暂停。 |
| `lod_render_d3d12` | 上传时缓存垂直边界，绘制前测试相机相对 AABB 和六个裁剪面。离屏 Reverse-Z 深度、颜色和水面反射系数用于后续宿主深度合成。 |

## 构建与测试

使用 Windows x64、xmake 3.1.1、LLVM clang-cl、VS 2022 链接工具和 Windows SDK 10.0.26100.0。SDK 中的 DXC 将 HLSL 预编译并嵌入渲染库。自定义安装可设置 `DXC_PATH` 指向 `dxc.exe`。以下 PowerShell 命令生成带 LeviLamina 的客户端包并执行六套验收。

```powershell
$env:Path = "C:\Program Files\LLVM\bin;$env:Path"
xmake f -p windows -a x64 -m release --vs=2022 --vs_sdkver=10.0.26100.0 --with_bedrock=y --target_type=client
xmake build -a
xmake run lod_core_tests
xmake run d3d12_probe_tests
xmake run lod_storage_tests
xmake run rd_bridge_live_tests
xmake run lod_engine_tests
xmake run lod_viewer --headless-smoke
```

构建输出为 `bin/HorizonBedrock/`。仅开发独立库时可配置 `--with_bedrock=n`。GPU 桥测试分别执行各个支持 Shader Model 6.0 的硬件适配器和 WARP 路径，使用 Windows 图形工具提供的 D3D12 Debug Layer 检查资源状态与绑定。独立预览器可通过 `xmake run lod_viewer` 打开，左键捕获鼠标、WASD 移动、Shift 加速、Esc 释放鼠标。

真实存档附加验收接受资源包目录、存档目录、玩家 X 和 Z。测试创建临时 SQLite 缓存并回读导入的材质、群系和远景网格。

```powershell
xmake run lod_engine_tests "<实例>/data/resource_packs/vanilla" "<存档目录>" -5531 1202
```
