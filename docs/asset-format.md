# 当前资产格式

当前只支持 **schema 6** 的 `model.nkm` 二进制压缩容器。运行时不读取旧的
`model.nkm.json` 或原 E-mote JSON；旧资产须显式转换或从 FreeMote 解包输入重建。

已有 Cubism 模型时，按 [Live2D 离线转换指南](live2d-import.md)生成同一版本的容器和预览会话。其图集为模型旁的 `sheet*.png`，动作清单为 `motions.json`。以下命令和输出表针对 **E-mote 解包输入**。

```bash
build/release/bin/nekomote_import model.json model.resx.json --output assets/new-model
# 外置 PNG 可重复传 --texture 'tex#000=relative-atlas.png'
```

输出目录必须不存在。导入先写旁边的临时目录，成功后重命名；失败仅清理本次临时文件。资源路径相对于 bundle，不包含本机绝对路径。

| 文件 | 用途 |
| --- | --- |
| `model.nkm` | `schema=6` 与规范化模型的 MessagePack + zlib 压缩容器 |
| `textures/N.png` | 仅引用的 PNG 图集 |
| `report.json` | 结构状态、警告和未支持字段；不是播放认证 |
| `source.json` | 离线调查归档，运行时不依赖 |

加载阶段验证数量、有限数值、引用和路径；解析/图片解码不进入稳态帧路径。`Field<T>` 编码为 `{ "state": 0|1|2, "value": ... }`，表示缺失、null、存在；只有 state=2 带 value。末尾空帧不转为可见默认帧。icon 键为 `texture/icon`，motion 键为 `group/name`。

容器头为 8 字节 `NKMMPK01`，随后是 uint64 小端编码的未压缩 MessagePack 长度，
余下为 zlib 数据流。内部保留 schema 6 的字段和值语义；更换容器无需改变模型求值公式。
PNG 保留编码色值与 straight alpha，不做 gamma/ICC 变换；解码直接写入最终 RGBA 缓冲。
E-mote 资产树中的 PNG 由导入与迁移工具统一编码。模型纹理与图标为逐行最优滤波 + zlib level 9
的无损重编码，背景图剥离全部辅助元数据块（XMP/iCCP/gAMA 等），像素字节保持原样。
两种编码都在发布前解码回读并逐字节比较；`nekomote_png_recompress recompress|strip`
提供同样的两个子命令。优化只影响磁盘占用，解码后显存与稳态内存不变。

模型 PNG 在加载边界按非零 RGBA 包围盒裁切，并保留一像素过滤边距；alpha=0 的 RGB 也参与包围盒，避免改变 straight-alpha 线性过滤。原始 texture/icon 尺寸、原点、几何和帧 UV 不变，`TextureRegion` 记录原图尺寸及裁切偏移；GL/Vulkan 后端在像素坐标中采样裁切纹理。普通非交错 PNG 从同一打开的文件按行扫描后再解码，仅保留裁切区域和一行工作缓冲；Adam7 合并完整行后裁切。全零纹理存为 1×1。PNG 文件及裁切坐标约定保持不变；模型容器需要显式转换。具体收益与验收见 [纹理裁切优化](texture-cropping-2026-10-12.md)。

## 交互会话 v2

`session.nks.json` 使用 `schema: "nekomote.session"` 和 `version: 2`。播放器拒绝旧会话。将旧资产库复制到可写目录，在仓库根目录执行以下命令。脚本先检查全部输入，再逐文件原子替换。也可传单份会话路径。

```bash
python3 tools/migrate_session_v2.py path/to/copied/assets
```

原来的五个槽按 bust、eye、face、head、pant 的优先级迁移，未启用的空槽移除。动作、语音、眼线、模型文件和贴图保持原样。迁移后的 `session.interaction.regions` 是按优先级排列的数组，下面是同时使用椭圆、静态三角形和可动网格的示例。

```json
[
  {"name":"ear","center":[10,-100],"radius":[16,24]},
  {"name":"left","vertices":[[-30,0],[-10,0],[-20,20]],"indices":[0,1,2]},
  {"name":"right","vertices":[[10,0],[30,0],[20,20]],"indices":[0,1,2],
   "variable":"phase","keys":"4120000041a0000000000000422000000000000041f0000041a00000"}
]
```

- 名称非空且唯一。每条反应的 `zones` 引用区域名，例如 `["left","right"]` 让左右手共享反应。空列表仅允许按反应名调用。无绑定区域不参与命中。重叠时首个命中的有效区域优先，同一区域内使用会话随机种子选择反应。
- 坐标为作者模型单位，Y 向下。椭圆半径必须为正。多边形需要先三角化，`indices` 每三个零基索引构成一个三角形。允许两种绕序，忽略零面积三角形。位置、缩放、镜像由应用统一处理。
- 椭圆可选填 `"follow":["■胸","■胴体"]`。按顺序选择静止姿态中存在的首个精灵图层名，重名时选网格中心离标记最近的一个。空列表、空名称、全部匹配失败或在三角网格上使用该字段均报错。运行时按该精灵完整网格的平均位置相对静止姿态的位移平移椭圆，保持作者设定的半径和偏移。椭圆不随图层旋转或局部拉伸。当前帧缺少该图层时使用原标记位置。读取诊断坐标前应先调用 `prepare_frame()`。
- 单独迁移 v1 文件只保留静态标记。用 `tools/import_session/import_session.py` 从原始模型导入时，会为能识别的猫娘脸部轮廓、胸部和下身图层写入跟随绑定。用 `--show-touch-regions` 对比左右转头、俯仰和镜像下的命中位置。
- 动态区域的 `variable` 指向模型参数。`vertices` 是参数为 0 时的顶点。`keys` 是十六进制字符串，每帧依次写入正参数值及所有顶点的 X、Y。每个值用 8 位十六进制表示 IEEE 754 binary32 的位模式，高位在前。参数严格递增，按顶点线性插值，范围外保持端点。示例中参数值 5 对应右手向右移动 5 单位。网格拓扑固定。仅在触摸或请求诊断时求值。
- 编写工具可调用 [pack_touch_keys](../tools/pack_dynamic_assets.py)，例如 `pack_touch_keys([(10, [(20, 0), (40, 0), (30, 20)])], 3)` 会生成上例的字符串。旧的嵌套数组和三角模型可用[离线工具](live2d-import.md#迁移已转换的三角模型)在副本中更新。
- 通过 `--show-touch-regions` 或会话探针的 `touch_regions` 核对位置。整个会话 JSON 上限为 4 MiB，只给确实变形的区域写关键帧。

## 动作过渡

反应的 `action`、`beats[].action` 和 `recovery` 可各自增加一个 `transition` 字段。省略时直接执行该动作原有的时间线、差分槽和变量请求。以下示例用 0.2 秒过渡到新的主姿势。

```json
{"transition": {"kind": "parameters", "ticks": 12, "curve": "smooth"}}
```

- `ticks` 为 1 到 3600000 的整数，每秒 60 步。曲线 `linear` 匀速，`smooth` 使用两端速度为零的三次曲线。暂停期间不计时。过渡中再次切换同类动作，从当前混合结果重新计时。
- `parameters` 用于普通连续变量。在基础通道上，从切换时的值过渡到新动作逐步求出的值。眨眼、视线、差分和物理仍独立运行。特殊控制器沿用自身的切换语义。需要复位的变量应在目标动作中明确指定。
- `mesh` 用于靠离散选择器切换三角网格动作的模型。直接设置选择器和采样游标，按图集资源 `src/icon` 对应网格。每个分支中的资源必须唯一，同一资源的 UV 和三角索引必须一致。网格使用固定资源，保留有效遮罩来源。可以省略某个分支中不可见的网格，过渡时缺失的部件从透明淡入或在原位淡出。普通精灵不会参与顶点混合。
- 过渡只影响姿态。`duration_ticks` 决定何时进入恢复，`recovery_ticks` 控制恢复期输入锁定。过渡不改变反应触发、语音或忙碌策略。

使用 C++ 接口时，在停止旧时间线或修改参数前调用 `PlaybackInstance::begin_transition`，再通过原有的 `stop`、`play`、`transition` 设置目标。传入空配置可取消过渡。直接编译网格播放程序时，把 `compile_geometry_scene(asset, MeshTransitions::Enabled)` 的结果传给 `compile_playback`。使用会话加载时会自动完成这一步。差分时间线继续使用 `set_timeline_weight`。

## 三角网格叶子图层

`type=100` 使用 `morph` 保存局部顶点、归一化 UV、索引和变形目标。原有图层
继续沿用各自的字段。三角网格的坐标、UV、索引、增量、时间和按列位宽打包的权重
使用 MessagePack bin。`weight_bits` 数组指定每列的有符号位宽。不要经普通 JSON
中转这些流。参见[图层布局与验证](live2d-import.md#数据结构与开销)。

三角网格仅用作精灵叶子，不能同时启用曲面、网格组合或拥有子层。静态和动态网格
共享绘制协议。含该类型的文件需要支持此扩展的播放器。升级播放器后已有曲面模型
可以直接使用，不必重建。

### 整组颜色合成

编译场景时检查所有可能显示精灵的节点，包括暂时隐藏的分支。仅当存在精灵且全部
使用原生三角网格时，场景输出 `PremultipliedGroup`。这类模型不使用精灵的
`attr=1` 保护遍。普通颜色按预乘 alpha 合成，乘色保留目标 alpha，遮罩仍按覆盖率
生效。整组不透明时直接绘入目标，淡入淡出时先在透明附件上合成，再对整组应用一次透明度。
普通网格和混合场景继续输出 `ProtectedStraight`，保留原有颜色保护语义。
选择依据与角色名、导入工具和当前动作无关。现有 schema 6 文件无需重建。

## 遮罩方向

`type=12` 图层通过 `stencil_composite_mask_layers` 指定同一作用域内的源图层。令 A 表示源纹理 alpha 合成并采样后的覆盖率。`stencil_type=5` 将目标 alpha 乘以 A，原生扩展 `stencil_type=100` 将其乘以 1 − A。反向遮罩的有效范围是整个目标区域。遮罩源未覆盖的像素仍需绘制。该扩展不改变 schema 6 容器布局，旧播放器会拒绝新的遮罩类型。

C++ 绘制帧用 `MaskDefinition::inverted` 表示方向。C ABI 保持 `nekomote_mask_definition` 的大小和字段偏移，在 `first_command` 的最高位传递 `NEKOMOTE_MASK_INVERTED`。直接读取 C 帧的宿主须用 `first_command & NEKOMOTE_MASK_FIRST_INDEX` 取得首条命令的下标。将帧交回同版本渲染器时保留原值。

## 镜像与参数

`mirror` 和 `mirrored_parameters` 都必须存在。后者保存需反向求值的**完整参数名**，不能重复、为空或引用未声明参数；mirror=false 时须为空。

离线导入将已观察的 `metadata.mirrorControl.variableMatchList` 中 `_LR`、`_slant` 按子串匹配展开为名字列表，其他模式明确拒绝。声明范围包含公共变量、控制器、时间线、物理输出及所有 motion 的参数绑定。运行时不进行模式/字符串匹配。

作者输入、动画状态及公开观测值保持作者方向；几何求值复制最终参数后反向一次，再执行成对 clamp 和参数化。原 PSB 的纯差分/叠加/主动作已分别核对，不按通道猜测方向。物理将 locator 转到呈现模型坐标后积分，输出仍是作者参数。输出呈现仍保留水平镜像。这两步均需要，不通过删除呈现镜像解决方向差异。证据与适用范围见 C5 交接（已归档）。

## 控制与物理

资产包含 `paired_clamps`、强类型 `variable_controls`、`author_scale`、`spring_controls`、`chain_controls`。物理保存作者系数、三分量快照、锚点与输出绑定；未知非 null 字段保留来源并报告，编译时明确处理或拒绝。结构可读不代表求值已认证。

有物理控制器时 author_scale 必须有限且为正。链条末端使用 `normal_velocity_damping`：1 去除法向速度，2 反射；无旧字段别名。保存 Float32 作者数值，绑定和锚点在编译时解析。物理输出参数即使没有 drawable 使用也声明，空显示帧的已选资源定位点与未选资源区分。

## 现有资产一次性迁移

只接受当前 schema 6 的来源 JSON；更早模型须从 FreeMote 解包数据重新导入。
两个命令都生成完整的新资产树，原树保持原状，目标必须不存在：

```bash
python3 tools/migrate_audio_assets.py --source assets --output assets-audio \
  --converter build/release/bin/nekomote_audio_convert
python3 tools/migrate_model_assets.py --source assets-audio --output assets-new \
  --converter build/release/bin/nekomote_model_convert
```

音频按原声音 namespace 分组；模型转换后解码比较全部字段及类型，再移除新树中的旧 JSON。
迁移验证来源树未发生修改，PNG、来源归档和其他配置保留原字节；失败不发布残缺目录，
发布不覆盖已有目标。确认新树可加载后，再保留原树作为备份并将新树移到正式位置。
冻结的历史证据不改写；旧容器不会自动回退加载。

现有资产 PNG 编码优化的一次性迁移：

```bash
python3 tools/migrate_png_assets.py --source assets --output assets-png \
  --tool build/release/bin/nekomote_png_recompress
```

纹理与图标重编码为逐行最优滤波 + zlib level 9；背景先剥离元数据块，仅当完整重编码
更小时才采用。重编码不小于源的文件保留源字节。新导入的模型纹理由 `nekomote_import`
自动重编码，不再原样复制。

## 角色音频

```text
characters/chocola/
├── audio/
│   ├── main/voice.flac
│   └── little/voice.flac
├── date-a/audio -> ../audio/main
└── koneko/audio -> ../audio/little
```

`main` 对应原角色声音 namespace，`little` 对应 `ko<角色>`。分组依据原数据，
不按衣服名推断（teenage 也可能使用小猫语音）。同角色内重复文件使用相对文件链接。
会话仍以 `audio/voice.flac` 引用，因此没有每帧或播放时的目录回落搜索。
加载阶段解析并检查链接必须落在本角色内；移动整棵资产树后相对链接仍有效。
型号若需要独有语音，可使用自己的 `audio/` 目录或指向角色下独立语音组的相对链接。

运行时通过 libFLAC 一次解码到最终 float PCM 和 RMS；设备线程复用该数据。
FLAC 缩小磁盘占用，稳态 PCM 大小与原 WAV 相同。FreeMote 的整数 PCM WAV
由离线转换器无损编码并验证；float WAV 明确拒绝，不通过量化冒充无损。

## 背景资产

```
assets/backgrounds/
├── background.json     # 可选，键为文件名，值含 zh-CN 名称
├── BG_07A.png                # 静态背景（根目录）
├── BG_13A.png
└── dynamic/
    └── BG_22/
        ├── config.json       # phases/transition_seconds
        ├── A.png
        ├── B.png
        └── C.png
```

静态背景的 `name` 为文件 stem（如 `BG_07A`）。动态背景的 `name` 为组名（如 `BG_22`，不含相后缀），要求 A/B/C 三相齐全才收录。`config.json` 的 `background` 字段存 `name`：静态为 `BG_07A`，动态为 `BG_22`。

`background.json` 键为完整文件名（如 `"BG_07A.png"`、`"BG_22A.png"`），动态组在 `dynamic/background.json` 中以组名为键保存显示名。文件不存在时回退到 stem。

导入工具：

```bash
python3 tools/import_backgrounds.py --reference-root ../NekoWebShow --dest assets \
  --recompress build/release/bin/nekomote_png_recompress
```

`--recompress` 传入工具路径时按迁移同策略优化：先剥离元数据块，再尝试逐行最优
滤波重压缩，仅在结果更小时采用；负收益保持剥离后的原样。不传则原样复制。
