# HorizonBedrock

## M1 游戏内实时地形

LeviLamina 客户端包 `0.1.0-m1.0` 默认在 `pocMode: "off"` 时启用实时远景。支持原版 Classic、Vibrant Visuals 和 Arke + Photon 的 D3D12 合成路径。F9 切换显示，F8 和 `trigger_capture` 继续用于 M0 诊断。

| 配置 | 默认值 | 作用 |
| --- | --- | --- |
| `enableLiveLod` | `true` | 采集游戏已加载的真实子区块并在后台更新 LOD |
| `lodRadiusChunks` | `128` | 相机周围的调度与单人预导入半径，可设为 16–256 区块 |
| `enableSingleplayerPreImport` | `true` | 对还没有缓存的维度尝试读取已有的单人 LevelDB 地形 |
| `extendVanillaFog` | `true` | 在已显示 LOD 时延长原版空气雾 |
| `toggleLodHotkeyVk` | `120` | 切换实时 LOD 显示的虚拟键码 |

缓存位于模组的 `data/worlds/`。每个世界一个 SQLite WAL 文件，维度独立索引。多人地图的远景数据来自客户端已收到并采集过的区块。单人后台导入也可读取存档里已有、客户端当前未加载的地形。读档期间若原版正在写入 LevelDB，预导入会重试，实时采集继续运行。

WO-01 提供跨版本地形 LOD 核心、独立 D3D12 后端和 Win32 预览器。

| 目标 | 职责 |
| --- | --- |
| `lod_core` | 处理子区块快照、纵向区间降采样、共面网格合并、颜色查找表和瓦片调度。仅依赖 C++20 标准库。 |
| `lod_render_d3d12` | 在调用方设备上管理瓦片 GPU 缓冲、Reverse-Z 离屏渲染和宿主深度合成。 |
| `lod_core_tests` | 验证负 Y、含水层、区间拓扑、网格合并、相机相对精度和就绪调度。断言在 Release 同样执行。 |
| `lod_viewer` | 用独立 D3D12 命令列表渲染合成悬挑地形，支持 GPU 像素回读验证。 |
| `rd_bridge_probe` | 使用 nlohmann_json 在后台保存 CPU 捕获并请求 PIX 单帧，独立于 Minecraft SDK。 |
| `horizon_bedrock` | 对接 LeviLamina 26.60.9 的 Windows 客户端 M0 探针。 |

## 构建与运行

使用 xmake 3.1.1、clang-cl 23.1.2、VS2022 的 MSVC 链接工具和 Windows SDK 10.0.26100.0。以下命令在 PowerShell 中运行。

```powershell
$env:Path = "C:\Program Files\LLVM\bin;$env:Path"
xmake f -p windows -a x64 -m debug --vs=2022 --vs_sdkver=10.0.26100.0 --with_bedrock=n
xmake build
xmake run lod_core_tests
xmake run lod_viewer --headless-smoke
xmake run lod_viewer
```

`--headless-smoke` 在硬件 D3D12 或系统 WARP 上执行并等待 Fence，逐像素验证 LOD 绘制、正向宿主深度遮挡、Reverse-Z 宿主深度比较和仅背景合成。窗口内左键捕获鼠标，WASD 移动，Shift 加速，Esc 释放鼠标或关闭窗口。

着色器由 SDK 的 x64 DXC 预编译为 Shader Model 6.0，生成的字节数组位于 `build/generated/shaders/` 并嵌入渲染库。自定义 SDK 布局可用 `DXC_PATH` 指定 `dxc.exe` 的完整路径。

## 原生 DLL

`with_bedrock` 默认关闭。启用后，xmake 解析该客户端探针使用的 LeviLamina、levibuildscript 和 glm。探针及离线测试使用 nlohmann_json 3.12.0。

```powershell
xmake f -p windows -a x64 -m release --vs=2022 --vs_sdkver=10.0.26100.0 --with_bedrock=y --target_type=client
xmake build horizon_bedrock
```

levibuildscript 0.6.2 读取根目录 `manifest.json`，将 DLL 和替换变量后的 manifest 写入 `bin/HorizonBedrock/`。加载器版本写在 `extraInfo.requiredLoader`，`dependencies` 留给运行时需要的其它模组。 [modpacker 0.6.2 源码](https://github.com/LiteLDev/LeviBuildScript/blob/6f926372573acbf50bad24755c1bdb067b36938e/rules/modpacker.lua)

## 核心与渲染接口

- 瓦片的高度跨度采用半开区间。摄取时可声明应覆盖的首尾 section 索引。部分数据和占位块保持 `Unknown`，已观测到的实体区间可以继续参与降采样。完整的空列为 `KnownAir`，降采样合并采样窗口后会重新判断覆盖是否完整。
- 默认降采样保留洞口和悬挑之间的空隙。远距预算至少为每类表面保留最高一段。含水层在瓦片内单独保存，网格按整格实体裁去被包住的水。每次颜色覆盖刷新后重建网格，材料分类改变时从快照重新摄取。
- 调度器要求起始瓦片构成相邻等级差至多为 1 的无重叠覆盖。调用方继续缓存已就绪祖先，供细分就绪前和合并时回退。
- 渲染器接受像素对齐的单采样目标、同帧行主序投影及相机相对视图。宿主准备 RTV 和可选深度 SRV 的资源状态，在同一条 Direct Queue 提交后 Signal，并持有宿主资源直到 Fence 完成。独立列表隔离绘制绑定。复用列表时，通过 `restoreBindings` 恢复宿主管线绑定。启用宿主深度比较而 SRV 缺失时，保留宿主颜色。
- 离屏 D32 深度记录最近的 LOD 表面。透明面按瓦片远近近似混合，当前网格使用瓦片内的相邻列计算遮挡。

## M0 路线

WO-02 提供 Vanilla Classic DX12 和 Arke + Photon 1.4 的只读捕获，记录相机、雾、各 View 与子区块摄取统计。部署、触发和 0A–0F 实机对照步骤见 [M0 双模式捕获手册](docs/M0_CAPTURE_RUNBOOK.md)。
