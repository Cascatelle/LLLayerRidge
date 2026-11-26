# M0 双模式捕获手册

## 构建与部署

保存世界并退出游戏。在仓库目录编译 LeviLamina 26.60.9 客户端包并部署到指定实例。

```powershell
xmake f -y -p windows -a x64 -m release --toolchain=clang-cl --target_type=client --with_bedrock=y
xmake build -a
.\tools\deploy_to_instance.ps1 -InstanceDir 'D:\MCbroldmod\livemod\Instances\1.26.60.05'
```

包位于 `bin/HorizonBedrock/`。脚本支持 `-WhatIf`，也可用 `-IncludePdb` 复制包内已有的 `.pdb`。若当前 PowerShell 禁止本地脚本，可在上述脚本路径前加 `powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File`，该设置只作用于子进程。

## 启动两组配置

1. **Vanilla Classic DX12**。在 LeviLauncher 中禁用 Arke，关闭 Photon 1.4，使用 Classic 图形模式。进世界后确认启动日志和 CPU JSON 的 `arkeEnabled` 为 `false`。在 PIX 中确认 GPU 捕获含 D3D12 命令。
2. **Arke + Photon 1.4**。退出游戏，启用 Arke 并为同一个测试世界启用 Photon 1.4。确认 `arkeEnabled`、`arkeDllLoaded` 均为 `true`，并记录 `arkeVersion`。在两组中使用相同世界、路线、视角、时间、渲染距离及 Lamium、YsmBedrock 设置。

每组在 PIX 的 **GPU Capture** 页面启动对应的 LeviLauncher 实例。使用该实例正常进入游戏所需的启动参数和工作目录。若经启动器进入，确保 PIX 的捕获进程是实际渲染的 `Minecraft.Windows.exe`，并在 D3D12 设备创建前加载 GPU Capturer。捕获后在 PIX 打开 `.wpix` 验证。 [PIX 启动与捕获说明](https://devblogs.microsoft.com/pix/taking-a-capture/)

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
  "maxSampledSubChunksPerCapture": 16,
  "autoCaptureOnceAfterFrames": 0
}
```

`hotkeyVk` 的 119 即 `0x77`。自动捕获的值大于 0 时，每次启用 Mod 后在达到该 `renderLevel` 帧数时触发一次。区块统计上限为 16，每次捕获后开始累积下一批。区块采样依赖客户端收到区域变化事件，场景静止时可先移动到新加载区域或改动一个方块。

在日志给出的 `data/captures/` 中用同一 `captureId` 配对 `*_cpu.json` 与 `.wpix`。等待当前捕获完成再触发下一次。 `pix_requested` 表示 PIX 接受了单帧请求，以可打开的 `.wpix` 为验收依据。GPU 捕获落在请求之后的合格 Present 周期，CPU 日志保存触发前后的近期 Hook 记录。若状态为 `gpu_capture_unavailable` 或 `pix_request_failed`，可在 PIX 界面手动抓取同一场景，将文件保存为对应 `captureId.wpix` 并记录手动抓取。 [PIX 单帧请求说明](https://devblogs.microsoft.com/pix/programmatic-capture/)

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

`mainViewIndex` 指向首个非阴影视图。矩阵按 GLM 列优先顺序记录。 `setupCamera` 的 QPC 记录入口，矩阵等参数在原函数返回后读取。 `waterQuads` 对应 `lod_core` 的水体与半透明通道。 `captureComplete: false` 表示两次受理之间发生环形缓冲淘汰、回调争用或采样异常，仍可检查 JSON 中实际保留的样本。复测完整记录时可设置 `autoCaptureOnceAfterFrames` 为较小值，从首批可用帧开始捕获。
