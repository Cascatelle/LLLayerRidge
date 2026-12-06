# LLLayerRidge (3LR) 2.0（开发版）

LLLayerRidge（3LR）在 Minecraft 基岩版的原版视距之外绘制地形和建筑。默认半径为 128 区块（2,048 格），范围为 16–4,096 区块。单人游戏可在后台读取本地存档，传送到新区域会继续扫描。多人游戏用客户端收到的区块逐步建立远景。首次进档时，地平线会随着扫描与网格上传逐步出现。

接手后的新增开发与维护：**伊希娅**。原作者与第三方贡献、许可保持不变。

## 安装与使用

支持 **Windows x64、Minecraft Bedrock 1.26.60.5、LeviLamina 客户端 26.60.9、Direct3D 12**。游戏或加载器版本改变后需重新核对客户端接口。

**从 HorizonBedrock 升级？** 请先按[手动升级步骤](#从-horizonbedrock-手动升级)处理旧目录，再启动新版本。

1. 退出游戏，将发布 ZIP 解压到实例的 `mods/` 目录。解压后应能看到 `mods/LLLayerRidge/manifest.json` 和 `mods/LLLayerRidge/lllayerridge.dll`。
2. 进入世界。模组首次启动会生成 `mods/LLLayerRidge/config/config.json`。日志中的 `singleplayer=true` 和 `scan finished` 可用来确认已找到存档并完成一次区域扫描。2.0 在 `mods/LLLayerRidge/data/worlds/v2/` 中为每个世界建立独立的 LMDB 缓存。日志中的 `v2 LMDB opened` 记录打开时的节点数，相机进入世界后按需读取。
3. 在世界中按 **Esc**，从原版暂停页进入 **3LR 远景设置**。鼠标、键盘和返回键由原版菜单处理，不再使用 F7 或 ImGui 覆盖层。需要随 DLL 一起安装 `resource_packs/3lr_pause/`，并重启客户端。单人世界可预生成；联机只刷新已收到的地形。
4. 游戏窗口处于前台时，按 **F9** 隐藏或恢复实时远景，隐藏期间仍会采集。编辑并保存配置后按 **F10** 应用下表中的热更新字段。两个按键均按按下边沿触发，冷却 250 毫秒。重载成功和解析失败都会记入日志。

### 暂停菜单画质与性能

在「远景」页选择低配、均衡、高画质或极致，按「应用」保存。预设联动半径、细节、接触阴影、树叶、过滤、锐化、微质感、水面、远景太阳阴影、显存和上传预算。均衡对应首次安装的默认值。手动修改联动项会显示「自定义」。雾、HDR 亮度、线程数、语言和 HUD 位置可独立调整。关闭表单可放弃未应用的修改。

| 页面 | 可调整的项目 |
| --- | --- |
| 远景 | 画面预设、细节、显存策略、加载流畅度、建网格线程、启用远景、Hi-Z、半径 |
| 画质 | 当前命中的渲染路径、雾气范围、接触阴影、远景太阳阴影、树叶、纹理过滤、锐化、微质感、水面、灵动视效亮度、语言、加载 HUD 位置 |
| 预生成 | 已应用半径、进度、预计剩余时间、开始和停止、缓存摘要、重建粗层级、清空当前维度 |
| 诊断 | 投影误差、缓存预取和按需导入调试开关 |

极致预设使用 384 区块半径、0.5 / 0.32 细节阈值、0.78 AO、镂空树叶、4× 过滤、锐化和微质感、波纹水面、20 步太阳阴影、极致显存及加载优先。低配预设关闭微质感，旧配置与原低配预设完全匹配时也沿用该设置。

3LR 自行着色时使用面板的 AO 和水面选项。使用支持 3LR 输入的 Arke 包时，光影包根据面板调节后的顶点遮蔽和原有水面数据完成着色。Photon 仍独立计算屏幕空间 AO。

### 可选前置：UtilityRenderDistanceExpansion

如需让原版已加载区块中的植被、树叶和玻璃在更远处保留细节，可单独安装 **UtilityRenderDistanceExpansion** 的 Windows x64 客户端版。按该项目自己的安装说明操作；它不随 3LR 打包，不是运行 3LR 的必需依赖，也不会增加区块加载距离或修复 3LR 的远景接缝。

### 从 HorizonBedrock 手动升级

1. 保存世界并完全退出游戏。把整个旧目录 `mods/HorizonBedrock/` 移到实例的 `mods/` **之外**，保留作为备份。不要把旧、新模组同时留在 `mods/` 内。
2. 安装新发布包，确认新目录为 `mods/LLLayerRidge/`，入口为 `lllayerridge.dll`。
3. 从旧目录将 `config/` 和 `data/` 的内容复制到新目录下同名子目录。若目标已有同名文件，选择跳过，不要覆盖；不要复制旧 DLL 或 `manifest.json`。迁移不会自动进行。
4. 启动游戏，检查设置和缓存是否可用。确认无误前保留旧目录备份。

### 缓存与预生成

暂停菜单「预生成」页显示世界节点库文件大小（MiB），以及当前维度的 LOD 0 叶节点数和全部节点数。LMDB 会复用释放的空间，清空后文件大小可能保持原值。预生成运行期间按已提交或复用的列和有效模拟时间估算 ETA，刚开始或游戏暂停时显示「估算中」。

- **重建当前维度粗层级**会用当前降采样算法从已录制的叶节点重建 LOD 1–9，保留预生成完成记录。适用于升级后刷新旧地形。
- **清空当前维度缓存**需要在同一页、同一会话内五秒内再次点击确认。切页或关闭面板会取消确认。清空后释放该维度的网格，重新采集客户端区块，并在启用单人导入时重新读取存档。其他维度和原版存档均会保留。
- 维护在后台运行。预生成或已有维护任务运行时，新维护请求会提示忙碌。可在同一页查看结果。

从 1.7.1 起，每个由原版预生成并写入远景缓存的区块都有独立记录。中断后重新开始、扩大半径或重新进档时，已记录的区块直接计入进度，附近的实时方块变化仍会刷新。菜单分别显示生成进度和保存反馈。暂停游戏期间不会累计生成超时。

2.0 从原版 LevelDB 重导单人数据，旧 SQLite 缓存保存在原目录。`data/worlds/v2/` 中的缓存文件名同时包含世界标识和存档目录或服务器地址的哈希，维度在文件内独立索引。升级前的缓存文件会保留。首次进入本地世界时，模组从该存档重建缓存；联机时从当前服务器收到的区块开始积累。

**刷新升级前记录的泥土横纹。** 网格指纹会刷新派生网格，已经写入体素父节点的泥土仍需重新降采样。退出游戏，在模组的 `data/worlds/v2/` 中把目标世界的 `<世界标识>.mdb`、同名的 `.mdb-lock`（如有）和 `.mdb.meshes/` 一起移到备份目录。重新进入单人世界并等待存档扫描和网格上传完成。联机缓存只能从服务器再次发送的区块重建，请保留备份。客户端无法取得服务器地址时，当前会话使用临时缓存。

改为游戏内界面后，旧桌面面板的复制和删除缓存功能暂未迁入；已有缓存不会删除。

后台只读扫描单人存档的 SSTable 和日志，在模组缓存中合并数据，保留实时方块修改。本机预生成调用原版生成器，范围为边长 2 × 半径 + 1 的正方形。服务器已完成装饰但尚未计算光照的远处区块，先按地表遮挡估算天光。水下、岩浆、细雪、失明或黑暗限制视野时自动暂停绘制，离开后恢复。

## 画面与兼容性

| 宿主管线 | 远景如何融入画面 |
| --- | --- |
| 原版 Classic DX12 | 可用兼容路径绘制远景，使用原版深度缓冲遮挡，支持 1× 和 2× MSAA。 |
| 原版灵动视效（Vibrant Visuals） | 在 HDR 场景中按原版深度绘制远景，在原版视距末端过渡以减少地面白雾。 |
| Arke 0.1.0 + Photon 1.4 适配包 | 优先使用配对相机的材质与深度输入；它不是原生地形提交。 |
| Arke 0.1.0 + 其他光影包 | 提供可读场景深度和最终颜色的包可以自动使用末端合成。远景使用模组着色和光影包的天空采样。 |
| 原版光追（DXR） | 在光追场景完成调色后、绘制界面前合成远景，原版近景通过主视角深度遮挡远景。远景使用模组着色；光追反射、阴影和间接照明仍由原版场景几何决定。 |

**生成 Arke 光影适配包。** 在仓库根目录运行下列命令，输入自己持有的原始 ZIP。生成器按 SHA-256 识别版本并校验 ZIP 完整性。把输出 ZIP 放入实例的 `mods/arke/shaderpacks/`，在 Arke 中选择对应文件。

```powershell
py -3 tools/prepare_arke_shader.py photon_v1.4.zip Photon-v1.4-LLLayerRidge-Voxy.zip
py -3 tools/prepare_arke_shader.py "Bliss_v2.1.2_(Chocapic13_Shaders_edit).zip" Bliss-v2.1.2-3LR.zip
py -3 tools/prepare_arke_shader.py "iterationRP Alpha 0.8.31.zip" iterationRP-0.8.31-3LR.zip
py -3 tools/prepare_arke_shader.py ComplementaryReimagined_r5.9.3.zip ComplementaryReimagined-r5.9.3-3LR.zip
py -3 tools/prepare_arke_shader.py BSL_v10.1.1.zip BSL-v10.1.1-3LR.zip
```

Bliss 2.1.2（Chocapic13 edit）读取虚拟 Distant Horizons 深度。iterationRP Alpha 0.8.31 读取虚拟 Voxy 地形与水体，原包的超分辨率、曝光缓冲随适配包迁至 24–29。两者的反馈时钟模式为 0。可用 `--pack photon|bliss|iterationrp|complementary|bsl` 核对包系列。Photon 支持 `--mode legacy`，旧版 Bliss + Clrwl 1.0.5 和 iterationRP Alpha 0.8.15 保留各自原有的单纹理适配。三个专用制包脚本仍可使用。

ComplementaryReimagined r5.9.3 和 BSL v10.1.1 使用各自原生的 Voxy 材质与水面着色，读取 3LR 导出的线性水深。Complementary 将原有的远景阴影和反射缓冲迁至 24、25。BSL 保留 16 号缓冲中的预乘水面颜色。两者先合成远景，再由游戏绘制前方的玻璃、雨滴和粒子。

默认生成适用于 Arke 0.1.9 的双纹理 Voxy 包。Photon 保留 `colortex15` 合并深度和 `colortex16` 水体材质。3LR 分别向 `colortex17`、`18` 导出不透明地形和透明表面，保留水底、水面各自的线性深度。Photon 使用原生 Voxy 材质、云、AO、水反射和 TAA。`colortex19`、`20` 分别保存重投影后的不透明深度与最前表面深度。按 F9 关闭时，解包阶段逐通道复制原版 G-Buffer，并将这两张深度图置为 1。

双纹理包使用 2×1 RGBA32F 的 `colortex21`。首像素沿用 1×1 旧包的导出序号、帧号、TAA/TAAU 模式和标记；第二个像素回传八面体编码的相机朝向与水平、垂直投影系数。3LR 按导出序号匹配相机，旧包仍可使用原有时钟。两张原始纹理第 0 行的第 5 个索引存放视口比例、实际 NDC 抖动及标记 `-4097`，第 6 个索引存放导出眼位及标记 `-4098`。相机、视口和抖动对齐时直接读取对应像素。转头时 3LR 按最近几帧的旋转为两侧留出余量，并使用同一个偏移视锥裁剪和绘制。停下后最多三帧收回余量，视口或抖动有差异时由光影包按帧头重投影。

双纹理协议只在 `colortex17 main` 和 `colortex18 main` 分别以 `(0.125, 0.25, 0.5, 0)`、`(0.125, 0.25, 0.75, 0)` 清屏时启用。两张 RGBA32F 的 R 通道保存 RGB24，G 通道从低到高保存八面体法线的两个字节、4 位天光和 4 位方块光。B 通道从低到高保存材质 ID、AO（透明层为 alpha）和标志字节。A 通道保存以格为单位的线性轴向深度。第 0 行前五个像素是两张图共用的帧头，依次保存半径、裁剪空间 X/Y/W 三个轴以及 `(2, 上一帧半径, 帧序号, -4096)`。解包使用 Arke 默认的附件翻页。

已有单纹理包继续按原清屏色识别。要生成上一版完整材质 ID 的单纹理包，使用 `--mode legacy`。为仅识别最早单魔数的 3LR 版本制包，使用 `--legacy-materials`。

内置表从 Photon 1.4 的现代 `block.properties` 生成，记录具体方块名和可用的上下半、轴向、点亮状态。开发者可用 `py -3 tools/import_photon_materials.py photon_v1.4.zip src/lod_core/src/photon_materials.inc` 重新生成后编译。基岩版名称别名和上述类别约定在 `photon_material.cpp` 中处理。升级后，网格页会从已有体素记录按需重建。

远景读取客户端启用的全局资源包。单人存档还会按优先级叠加该世界的资源包与子包。方块贴图可引用包内其他目录和带扩展名的 PNG、TGA 文件。切换维度时，未发生变化的图集可直接复用。

开启透明树叶时，近处树叶保留镂空，距镜头约 9 至 10 区块时逐渐切换为资源包里的不透明树叶贴图。关闭透明树叶时，全程使用不透明树叶。远景镂空使用与颜色相同的像素采样范围，经典模式的地形过渡提前，并按录制场景深度时的相机位置绘制。
全细节树冠会保留透过外层孔洞可见的下一层树叶。经典模式的夜间地形随游戏亮度调节，草地和树叶分别使用各自的生物群系颜色。

合并后的大面仍按方块重复铺贴，远处按屏幕覆盖范围混合五级纹理。草方块侧面的草沿单独接受群系染色，树叶使用镂空纹理。水面根据群系与视角反射天空，下界和末地使用各自的环境光与雾色。

上下半砖和积雪按方块状态生成实际高度。最细一级的远景还会按朝向、倒置状态和邻块拼出直楼梯、内角与外角。栅栏使用原版尺寸的立柱和两道横杆，并按相邻方块连接。旧单人缓存会在后台扫描到对应地块时补齐匹配方块的状态。旧版曾略去的栅栏会随区块重新采集而恢复。近处屋顶和地形边缘使用接触阴影，相邻瓦片共享边界遮挡。缩小视野时，调度器优先细化准星方向的节点，可用显存和已载入的数据共同决定能显示的细节。

- 世界中启用的行为包可以为自定义方块指定资源包中的静态立方体几何。远景按骨骼层级、枢轴、旋转和方块变换生成面片，读取各面的贴图区域、UV 旋转、镂空和半透明材质。模型伸出格子的部分参与视锥与区域遮挡计算。
- 远处的石壁按 LOD 方块的实际占地采样纹理。细节增强只作用于深度相近的不透明地形。
- 水面读取原版 `flipbook_textures.json` 的帧序、播放速度及插值设置，按游戏刻采样。流水从方块状态读取液面高度，与相邻瓦片共享液面顶点。平坦水面可以继续合并。水面在斜视角按实际像素覆盖范围过滤，透射光按折射角计算。海带茎叶、顶端和海草使用原版镂空贴图，在透明水面下独立绘制。
- 玻璃板和铁栏杆随邻块连接。地毯保留十六分之一格厚度，鲜花、蘑菇与树苗用带透明轮廓的交叉面片绘制。原木、干草块等柱体随放置轴切换端面及侧纹方向。
- 主世界远景分别计算天空光与方块光，夜里仍保留灯火的暖色。降雨会改变远景的天光和雾色，天空以及近景的雨幕由宿主游戏绘制。在相近深度的不透明地形上恢复细小明暗变化，避开天空边缘、水面和深度断层。
- 进入存档时，调度器可先显示已完整覆盖目标区域的粗瓦片，再替换为细瓦片。未观察区域继续保留空缺。

各宿主保留原生天空、天气粒子和近景光照。多边形网格、高面数模型和含视觉排列的自定义方块支持六面软件烘焙。视觉排列采用默认态，动态 Molang 状态仍无法在远景实时求值。Voxy 的模型烘焙实现可供对照。[Voxy 模型烘焙](https://github.com/MCRcortex/voxy/blob/59b62bee821518e06612e1d5c2c58c487bda761d/src/main/java/me/cortex/voxy/client/core/model/bakery/SoftwareModelTextureBakery.java)

### 远景画质对照

画质基准取自原版高视距下的同一处景物。先关闭 3LR，调高原版视距，确认目标区块已经由游戏绘制。再调低原版视距并启用 3LR，让同一目标落入远景。两次拍摄固定存档、机位、朝向、视野、天气、游戏时间、资源包和光影设置。使用 Arke 时，原版组加载原始光影包，远景组使用由它生成的适配包。

树冠对照同时查看向阳面、背光面和树叶间隙。比较颜色时只取两组都属于树叶的像素，并分别记录上午和正午的结果。对照图应标明两组的原版视距和光影模式，以便复测。

## 配置参考

距离以方块计，`lodRadiusChunks` 单位为区块。快捷键采用 Windows 虚拟键码。诊断开关适用于开发和故障定位。

| 字段 | 默认值 | 生效时机与作用 |
| --- | --- | --- |
| `enableLiveLod` | `true` | F10。启停实时世界会话，要求渲染桥开启且 `pocMode` 为 `off`。 |
| `lodRadiusChunks` | `128` | 暂停菜单或 F10。范围 16–4,096。更改后按新半径重新调度和预导入。 |
| `allowCompatibilityFallback` | `true` | F10。允许原版 Classic、灵动视效和 RTX 的远景合成。 |
| `allowArkeComposite` | `true` | F10。为没有远景输入的 Arke 包启用末端合成，需要可读取的深度、对应相机和天空颜色。适配包继续使用自己的远景输入。 |
| `lodHiZ` | `true` | 暂停菜单或 F10。控制可用宿主深度路径的远景 Hi-Z；不关闭原有深度遮挡。 |
| `panelLanguage` | `zh-CN` | 在暂停菜单里切换语言并应用；也可设为 `en-US` 后按 F10。 |
| `traceNativeTerrainBuild` | `false` | 重启。仅供隔离调试，记录少量原版区块建网格样本，不提交 3LR 地形。 |
| `lodSubdividePxSq` / `lodCoarsenPxSq` | `4.0` / `2.25` | 暂停菜单或 F10。细化和退回粗级的投影误差平方阈值，退回阈值低于细化阈值。极高为 1.0 / 0.65，极致为 0.5 / 0.32。 |
| `vramBudgetMode` | `auto` | low / auto / high / ultra 将活动会话的 CPU 节点流式预算设为 128 / 256 / 512 / 1024 MiB。Ultra 将 GPU 目标提高到预留空间后预算的 80%，从 90% 压力开始降级，单个网格缓冲上限仍为 1 GiB。 |
| `uploadBudgetMode` | `balanced` | 暂停菜单或 F10。V2 每帧网格数及字节预算分别为 `smooth` 12 / 768 KiB、`balanced` 32 / 2 MiB、`fast` 64 / 4 MiB。单个超大批次可以独占一帧。 |
| `aoStrength` | `0.58` | 暂停菜单或 F10。关闭、柔和、标准、浓郁分别为 0、0.30、0.58、0.78。手写数值保持原值。此项也控制传给 Photon 的顶点接触阴影强度。 |
| `leavesMode` | `follow` | `follow` 跟随游戏，`transparent` 镂空，`opaque` 不透明。实际透明模式变化时重建远景会话。 |
| `twoTapTerrainFilter` | `standard` | fast 单采样、standard 双采样、aniso4x 斜视角四采样。旧值 false / true 对应前两档。 |
| `detailSharpen` | `true` | 暂停菜单或 F10。合成时增强不透明地形细节。 |
| `lodSunShadows` | `low` | 远景太阳接触阴影，暂停菜单或 F10 热生效。低配、均衡、高画质、极致分别对应 off、low（6 步）、high（12 步）、ultra（20 步，延长投射距离）。在 Classic DX12、灵动视效、原版光追合成中使用屏幕内远景深度，雨天、低太阳高度和远雾中逐渐淡出。Arke 适配包使用光影包自身的阴影。 |
| `fancyWater` | `standard` | simple 保留基础水色、光照与雾，standard 使用动画与反射，ultra 增加程序化波纹和太阳高光。旧值 false / true 对应前两档，Arke 水面由光影包着色。 |
| `lodMicroDetail` | `true` | 常见自然地表在 120 到 360 格间渐入世界坐标微质感，同时作用于内置着色和 Arke 远景底色。 |
| `hdrRadianceScale` | `0.24` | 面板步进 0.10–1.00，F10 支持配置范围。原版延迟 HDR 的输出亮度乘数，范围 0.005–4。 |
| `lodFogStart` | `280` | 暂停菜单或 F10。预览模式的雾起点。实时模式以原版视距（至少 64 格）乘以 `0.85 + 0.25 × 此值 / 280`，标准档在交界线以外开始起雾。 |
| `lodFogEnd` | `2400` | 暂停菜单或 F10。预览模式的雾终点。实时模式结合远景半径按此值 / 2400 缩放。终点至少比起点远 64 格。 |
| `enableLodBridge` | `true` | 重启。启用游戏内 D3D12 渲染桥。 |
| `enableSingleplayerPreImport` | `true` | 重启。在单人存档中预导入相机周边已探索地形。 |
| `cacheCoarseMeshes` | `true` | 重启。复用粗级 Quad；关闭后仍并行建网格。 |
| `meshWorkers` | `2` | 下次建立远景会话生效，可重进世界。运行时读取和建网格的工作线程数，范围 1–4。 |
| `traceLodStreaming` | `false` | 重启。记录粗页缓存命中、读取、建网格和交付耗时；不含实际出画。 |
| `toggleLodHotkeyVk` | `120` | 重启。切换实时远景显示，默认 F9。 |
| `reloadConfigHotkeyVk` | `121` | 重启。重新载入配置，默认 F10。 |
| `lodNear` / `lodFar` | `1` / `8192` | F10 应用。远景独立投影的近、远平面，范围分别为 0.1–128 和 256–65536。 |
| `pocMode` | `"off"` | 重启。`off` 进入正常游戏模式。`occlusion_ring` 显示遮挡测试环，`sqlite_preview` 预览指定缓存。 |
| `pocWorldDbPath` | `""` | 重启。SQLite 预览模式的数据文件路径。 |
| `enableM0CaptureHotkey` / `hotkeyVk` | `false` / `119` | 重启。启用诊断抓帧键及其键码，默认 F8。 |
| `enableSubChunkProbe` | `false` | 重启。启用旧版子区块诊断采样。正常实时会话使用实时采集路径。 |
| `enablePixTrigger` | `true` | 重启。诊断时在 PIX 支持可用时请求 GPU 捕获。 |
| `enableD3d12TopologyProbe` | `false` | 重启。启用 D3D12 命令与资源拓扑诊断。 |
| `maxSampledSubChunksPerCapture` | `64` | 重启。每次诊断最多采样 64 个子区块，设为 0 关闭该项采样。 |
| `autoCaptureOnceAfterFrames` | `0` | 重启。到达指定帧数后自动触发一次诊断，0 关闭。 |

在模组 `data/` 中创建空文件 `trigger_capture` 可请求诊断，结果写入 `data/captures/`。状态日志中的 `importedLod0` 表示本次会话新增的预导入瓦片，`activeGpuTiles` 为 GPU 驻留数，`mode` 和 `splices` 表示最近命中的合成路径和累计插入次数。

## 技术架构

| 模块 | 输入、处理与输出 |
| --- | --- |
| `mc_adapter/v26_60_9` | 从客户端采集子区块快照、相机与特殊雾状态，通过本地服务获取单人存储路径。Minecraft / LeviLamina 头文件只出现在适配层。 |
| `leveldb_importer` | 只读处理当前有效的 LevelDB 表及日志。Data3D 的位打包群系按 section 采样，旧 Data2D 按列采样。损坏的可选群系数据降级，地形继续导入。 |
| `lod_core` | 将八个 16³ 子区块组合为调色板编码的 32³ 叶节点，保留空洞、群系、光和含水层。沿三轴生成 LOD 0–9，并输出 8 字节 Quad。 |
| `lod_engine` / `lod_storage` | 按事务将叶节点、祖先和生成进度写入 LMDB，Zstd 压缩节点值。先准备覆盖所需的根节点，再优先处理当前视野内的细节。镜头外近处预取细节，越远越优先保留粗地形。 |
| `rd_bridge/live` | 根据宿主命令列表选择渲染管线。同一显示帧的多次提交共享网格上传预算，默认 32 个网格、2 MiB。单个超预算的原子批次可以独占一帧。 |
| `lod_render_d3d12` | Quad 共用分页显存池。GPU 按视锥、可采样的 Hi-Z 深度和投影误差选择节点，每个节点的逐帧记录为 100 字节，父节点的八分区范围在驻留层级重建时上传。各材质通道根据驻留页面可产生的绘制数量设置 ExecuteIndirect 上限。 |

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
xmake run lod_viewer --v2-smoke --render-png build/v2-smoke.png
.\tools\package_release.ps1
```

模组目标为 `lllayerridge`，构建输出为 `bin/LLLayerRidge/lllayerridge.dll`。仅开发独立库时可配置 `--with_bedrock=n`。GPU 桥测试分别执行各个支持 Shader Model 6.0 的硬件适配器和 WARP 路径，使用 Windows 图形工具提供的 D3D12 Debug Layer 检查资源状态与绑定。独立预览器可通过 `xmake run lod_viewer` 打开，左键捕获鼠标、WASD 移动、Shift 加速、Esc 释放鼠标。

使用以下命令只读导入单人存档并渲染 v2 缓存。可用 `--cam-x`、`--cam-y`、`--cam-z` 指定方块坐标，用 `--cam-yaw`、`--cam-pitch` 指定游戏中的角度。缺少存档记录的区块可在游戏内通过暂停菜单的预生成功能补全。

```powershell
xmake run lod_viewer --import-world "<存档目录>" --out-db build/world.mdb --dim 0
xmake run lod_viewer --open-db build/world.mdb --render-png build/world.png --resource-pack "<实例>/data/resource_packs/vanilla"
```

独立预览器在 `--render-png` 模式下可加 `--resource-pack "<实例>/data/resource_packs/vanilla"`，使用游戏内的面贴图。真实存档附加验收接受资源包目录、存档目录、玩家 X 和 Z。测试创建临时 SQLite 缓存并回读导入的材质、群系和远景网格。

```powershell
xmake run lod_engine_tests "<实例>/data/resource_packs/vanilla" "<存档目录>" -5531 1202
```

### Arke 能力探针（开发验收）

在独立测试实例用原版 Photon 1.4 生成诊断包。它保留地形绘制程序，把全屏输出换成逐像素校验图。第一次进入有地面和天空的测试存档，截取原分辨率 SDR PNG，再按 F9，等画面稳定后截第二张。读图工具需要 Pillow。

```powershell
py -3 tools/prepare_arke_probe.py photon_v1.4.zip Phase0.zip --live-header --slots 16 17 18 19 31
py -3 tools/read_arke_probe.py on.png --gate on --depth
py -3 tools/read_arke_probe.py off.png --gate off
```

探针在 `deferred` 保存原版 `colortex1` 和 `depthtex1` 的天空遮罩，在 `deferred1` 仅对有效帧头下的天空写标记，其余像素逐通道拷回。Photon 原来的天空贴图程序原样移到 `deferred2`。后续 pass 比对每个像素，按行汇总错误数、原版地形数、已写天空数、保留天空数。四项总和必须等于视口像素数。省略 `--live-header` 可用交替条带单独测试条件分支。

2026-12-06 在 Bedrock 1.26.60.05、Arke 0.1.9 与 RTX 4060 Laptop 上实测得到以下结果。

- 实际可用的最高编号为 31。32 被 Arke 明确拒绝。D3D12 抓帧中 `colortex17 main`、`colortex18 main` 及两张对应的 `alt` 均为 RGBA32F，16、19、31 可读写 R32F。16–19 可在同一 MRT pass 中使用。
- 原版 `colortex1` 使用 RGBA16 UNORM、`clear=false` 和默认自动翻页。用 F9 关闭远景后，五帧各检查 1,920 × 1,080 像素，通道差异均为零。开启时的一帧保留 787,158 个原版像素，另有 1,286,442 个天空像素收到标记。显式指定 `--flip true` 可作为负对照，后续读取可能落到旧的一面。
- 正向投影取 near=1、far=8192。在 2048、4096、6000 格处，相隔 1/16 格的两个测试深度在 R32F 中合并。远处需要区分薄层时应保留线性轴向深度。探针只验证 G-buffer 读写，正式光影的云、AO、雾和 TAA 最终输出仍须单独对照。
