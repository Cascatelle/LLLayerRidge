# M0 双模式捕获手册

## 构建与部署

保存世界并退出游戏。在仓库目录编译 LeviLamina 26.60.9 客户端包并部署到指定实例。

```powershell
xmake f -y -p windows -a x64 -m release --toolchain=clang-cl --target_type=client --with_bedrock=y
xmake build -a
xmake run lod_core_tests
xmake run d3d12_probe_tests
.\tools\deploy_to_instance.ps1 -InstanceDir 'D:\MCbroldmod\livemod\Instances\1.26.60.05'
```

包位于 `bin/HorizonBedrock/`。脚本支持 `-WhatIf`，也可用 `-IncludePdb` 复制包内已有的 `.pdb`。若当前 PowerShell 禁止本地脚本，可在上述脚本路径前加 `powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File`，该设置只作用于子进程。

## 启动两组配置

1. **Slot 1 · Vanilla Classic DX12**。启动 Bedrock 1.26.60.05、LeviLamina 26.60.9、HorizonBedrock 和 Be.D.D.。在 LeviLauncher 中禁用 Arke，关闭 Photon 1.4，使用 Classic 图形模式。进世界后确认启动日志和 CPU JSON 的 `arkeEnabled` 为 `false`。
2. **Slot 2 · Arke + Photon 1.4**。用相同的游戏和加载器版本，开启 Arke 0.1.0、`photon_v1.4.zip`、Lamium 0.8.0 和 YsmBedrock 0.29.44。确认 `arkeEnabled`、`arkeDllLoaded` 均为 `true`，并核对 `arkeVersion`。在两组中使用相同世界、路线、视角、时间及渲染距离。

独立的 PIX 复核可以从 PIX 的 **GPU Capture** 页面启动对应的 LeviLauncher 实例。使用该实例正常进入游戏所需的启动参数和工作目录。若经启动器进入，确保 PIX 的捕获进程是实际渲染的 `Minecraft.Windows.exe`，并在 D3D12 设备创建前加载 GPU Capturer。捕获后在 PIX 打开 `.wpix` 验证。 [PIX 启动与捕获说明](https://devblogs.microsoft.com/pix/taking-a-capture/)

## 触发与文件

在世界中将游戏切到前台，按一次 **F8** 并松开。无需键盘时，在启动日志给出的触发路径新建空文件。后台轮询会删除该文件，随后渲染回调受理请求。

```powershell
$mod = 'D:\MCbroldmod\livemod\Instances\1.26.60.05\mods\HorizonBedrock'
New-Item -ItemType File -Path (Join-Path $mod 'data\trigger_capture') -Force | Out-Null
```

首启生成 `config/config.json`。修改后重启游戏。

```json
{
  "hotkeyVk": 119,
  "enableSubChunkProbe": true,
  "enablePixTrigger": true,
  "enableD3d12TopologyProbe": false,
  "maxSampledSubChunksPerCapture": 64,
  "autoCaptureOnceAfterFrames": 0
}
```

`hotkeyVk` 的 119 即 `0x77`。自动捕获的值大于 0 时，每次启用 Mod 后在达到该 `renderLevel` 帧数时触发一次。每次最多采样 64 个 SubChunk，旧配置中显式指定的采样上限继续生效。触发后扫描相机周围 3 个区块半径内的已加载地形，轮流优先采样额外层、相机附近和负 Y 区段。区域变化事件仍会贡献样本，采样缓冲优先保留已填充区段。

在日志给出的 `data/captures/` 中用同一 `captureId` 配对 `*_cpu.json` 与 `.wpix`。等待当前捕获完成再触发下一次。 `pix_requested` 表示 PIX 接受了单帧请求，以可打开的 `.wpix` 为验收依据。GPU 捕获落在请求之后的合格 Present 周期，CPU 日志保存触发前后的近期 Hook 记录。若状态为 `gpu_capture_unavailable` 或 `pix_request_failed`，可在 PIX 界面手动抓取同一场景，将文件保存为对应 `captureId.wpix` 并记录手动抓取。 [PIX 单帧请求说明](https://devblogs.microsoft.com/pix/programmatic-capture/)

## M0D 被动 D3D12 捕获

每组先部署同一个 `0.1.0-m0.3` 构建。在启动实例前启用探针，再用 Be.D.D. 连接并触发捕获。

```powershell
node tools/bedd_m0_driver.mjs --instance-dir $instance --enable-gpu-probe
# 用 LeviLauncher 启动对应实例并等待 Be.D.D. 监听后执行
node tools/bedd_m0_driver.mjs --url $beddUrl --token $beddToken --instance-dir $instance --out-dir $out --expect-gpu
```

`--enable-gpu-probe` 写入该实例的 `mods/HorizonBedrock/config/config.json`，保留其他配置。`HorizonBedrock::load()` 读取此开关。已启动的实例需要重启。两组使用不同的输出目录。`--expect-gpu` 等待同一 `captureId` 的 `*_cpu.json` 与 `*_gpu.json`，超时会返回失败，并保留已生成的 CPU JSON。

探针优先选择近期成功呈现、属于当前进程的较大窗口交换链。捕获边界取三次成功的主交换链 `Present` 或 `Present1` 返回，`frameBoundary` 是两段区间的交界。区间包含已经在该次呈现调用中提交的覆盖层命令。JSON 在后台通过临时文件发布。CPU JSON 的 `gpuCaptureStatus` 继续报告 PIX，配对的 GPU JSON 是被动捕获的结果。

- 检查 `hookStatus`、两个区间递增的 QPC、同一交换链及缓冲索引，核对 `ExecuteCommandLists` 的队列、列表顺序与 `limits`。
- 依序查看 `passes` 的 RTV/DSV、实际清除值、资源状态转换及绘制、计算和复制计数。对照 `resourcesSummary` 的创建模块、尺寸和资源格式，以及每个视图的 `viewFormat`。
- 查看 `callerModule` 以区分直接调用来自 `Minecraft.Windows.exe`、`arke.dll` 或运行时转发模块。复用已关闭的命令列表时，用 `recordingId` 关联首次保留的 pass 明细。
- 检查 `recordingObserved`、`descriptorKnown` 和 `resourceKnown`。采集前录完的列表可能只有提交记录。旧式 `ResourceBarrier` 和直接调用计数的覆盖范围可从 `hookStatus` 核对。用 PIX 复核 enhanced barrier、间接绘制和 PSO 深度比较函数。
- 在有负 Y 地形和含水方块的场景，核对 CPU JSON 的 `opaqueQuads`、`waterQuads`、`negativeY`、`waterExtraLayer` 和样本状态。

## 0A–0F 对比

两组按同一顺序操作。记下每一项的配置名、场景坐标和 `captureId`。

| 编号 | 实机动作 | 对比证据 |
| --- | --- | --- |
| 0A | 晴天站在高处，保持固定 FOV、方向和坐标 | 对比 `setupCamera`、`setupFog`、`renderLevel` 的 QPC 与线程。核对主视图、相机原点、矩阵和 PIX 的地形绘制。 |
| 0B | 保持天气与时间，越过云层高度，面向地平线各抓一次 | 对比云层、天空标志和各 View 的 `isShadowPass`。在 PIX 检查主颜色和深度资源、清除值、比较函数及地形与天空事件顺序。 |
| 0C | 在 0A 机位切到黄昏或雾明显的天气 | 对比 `timeOfDay`、`fogLevel`、`fogColor`、天空色和 `skyIntensityOverride`。 |
| 0D | 在同一水池从水面上移动到水面下，各抓一次 | 对比 `cameraUnderLiquid`、`underwaterVisionClarity` 和 PIX 的水体、雾、主深度。 |
| 0E | 到含负 Y 区块及含水方块的场景，移动或编辑方块后抓取 | 核对 `negativeY`、`waterExtraLayer`、`placeholders`、`knownAir`、Span 和网格统计。优先使用明确装有含水方块的测试 section。 |
| 0F | 进传送门前抓一次，新维度画面出现时立即再抓一次 | 对比 `onWillChangeDimension`、`worldEpoch`、`dimensionId`。通过 PIX 比对新旧场景的颜色和深度资源。 |

`mainViewIndex` 指向首个非阴影视图。矩阵按 GLM 列优先顺序记录。`setupCamera` 的 QPC 记录入口，矩阵等参数在原函数返回后读取。`waterQuads` 对应 `lod_core` 的水体与半透明通道。`evictedRecords` 统计正常的环形缓冲轮换。`droppedRecords` 统计回调争用和采样异常，只有该值大于零时 `captureComplete` 为 `false`。
