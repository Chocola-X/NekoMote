# Live2D 动作离线转换

用 [`tools/import_live2d.py`](../tools/import_live2d.py) 把一套 Cubism `.model3.json` 和 `.motion3.json` 动作转换成 NekoMote 模型、图集和预览会话。工具保留源三角网格，采样动作和物理，再提取可共享的变形目标。适合已有完整动作、希望在 NekoMote 中播放的模型。转换仍处于实验阶段，先选一套服装和一两个动作验收。

- **转换**需要源码仓库和 Python 依赖。当前 CI 二进制包不含这套脚本。`nekomote_import` 处理解包的 E-mote 数据。
- **播放**使用支持三角网格图层的本版 NekoMote，无需 Python 或 Cubism SDK。新资产仍是 schema 6，但早期播放器无法读取新增的图层和二进制字段。已有猫娘、手绘和旧版曲面模型的 v1 会话先做[一次性迁移](asset-format.md#交互会话-v2)。要获得新结构，请从源素材重新转换。
- **制作壁纸**可先[加入资产库](#放入资产库)。需要点击触发动作时，添加 [`--interactions` 配置](live2d-wallpaper.md)一次生成待机、动态触摸区域、反应和可选语音。

## 先按手里的文件选择流程

| 手里的文件 | 建议做法 |
| --- | --- |
| `.model3.json` 已列出动作 | 按[转换和预览](#转换和预览)直接转换。需要固定待机时加 `--idle` |
| 动作单独存放、入口只列了一部分，或只想试几段 | 用 [`--motions`](#选择动作) 选择目录。该目录也要包含待机 |
| 只有模型、纹理和可选物理，没有动作 | 没有发现动作时会生成 `rest` 默认姿态。可以检查模型和跟随，工具不会编造眨眼、呼吸或待机动作 |
| 多个 `.model3.json` 共用动作或纹理 | 每个入口独立转换到新目录。逐套检查参数和资源路径，再按[同一角色的多个型号](#放入资产库)整理 |
| 只有 `.cmo3` 编辑工程、孤立的 `.moc3` 或旧版 `.model.json` / `.moc` | 先从制作端取得完整的 Cubism 3 及以后版本的运行时导出，改扩展名无法转换 |
| 已经有旧的 NekoMote 三角模型 | 见[迁移已转换的三角模型](#迁移已转换的三角模型) |

先确认单个动作能正常播放，再生成完整动作库。**预览多个动作**只需要转换一次，按清单打开每个动作。**让用户在同一个角色上点击触发动作**还需要制作反应时间线和会话，见[交互壁纸指南](live2d-wallpaper.md)。

## 准备环境

只处理可信且有权转换的本地文件。入口是 `.model3.json`。按其中 `FileReferences` 的相对路径保留 `Moc` 指向的未加密 `.moc3`、`Textures` 中的全部图集，以及声明了 `Physics` 时对应的物理文件。只有 `.moc3` 或只有编辑工程时，先补齐运行用导出文件。下面示例假定文件布局如下，实际目录和名称可以不同。

```text
source/
├── hero.model3.json
├── hero.moc3
├── hero.2048/texture_00.png
├── hero.physics3.json
└── actions/
    ├── idle01.motion3.json
    └── wave.motion3.json
```

以下命令从仓库根目录在同一个 Bash 中执行。验证环境为 Linux x86_64、Python 3.11。转换调用第三方绑定 `live2d-py` 内的 Cubism SDK 和该二进制导出的 Core 接口。转换不打开窗口，绑定需要系统 OpenGL 运行库。仓库不分发 SDK，使用和分发前分别核对绑定、SDK 和素材的许可。

```bash
mkdir -p experiments
python3.11 -m venv experiments/cubism-env
source experiments/cubism-env/bin/activate
python3 -m pip install -r tools/live2d_import/requirements.txt
python3 -c 'from live2d import _live2d; import numpy, PIL, msgpack'
```

[这些依赖](../tools/live2d_import/requirements.txt)只用于离线制作。已有新版播放器可跳过编译并替换下文的 `player` 路径。需要从源码构建播放器和无窗口会话探针时，先准备[构建依赖](dependencies.md)。

```bash
cmake --preset dev -DNEKOMOTE_BUILD_TOOLS=ON -DNEKOMOTE_BUILD_PREVIEW=ON -DNEKOMOTE_BUILD_PLAYER=ON
cmake --build --preset dev --target nekomote_player nekomote_session_probe -j 2
```

## 转换和预览

先找到模型入口。一个目录中有多个入口时，查看各自引用的模型、图集和动作，避免把另一套服装的动作也带进来。

```bash
find source -type f -name '*.model3.json' -print
```

替换 `model` 为一个入口文件路径。`work` 是本次工作目录，`out` 是工具将要创建的子目录。**不要预建 `out`，即使空目录也会被拒绝。** 转换先写同级临时目录，成功后一次发布。希望先测少量动作时，设置好下面四个变量后直接跳到[选择动作](#选择动作)。

```bash
model='source/hero.model3.json'
work=$(mktemp -d experiments/live2d-XXXXXX)
out="$work/preview"
player=build/dev/bin/nekomote_player
echo "$work"
python3 tools/import_live2d.py "$model" "$out"
"$player" --model "$out/model.nkm" --session "$out/session.nks.json" --mute --no-save --fit
```

先看待机能否完整循环，再在窗口内移动鼠标检查视线。此时没有配音和点击反应。关闭窗口后可继续检查其他动作。

### 选择动作

1. 默认按 `FileReferences.Motions` 中各组列出的文件导入。列表为空时，递归扫描入口文件所在目录的 `*.motion3.json`。两处都找不到时生成默认姿态 `rest`，仍可检查探测到的实时跟随。
2. `--motions` **替换**默认列表，递归扫描指定目录，按路径排序。显式目录为空会报错。外置动作、多个角色共用一个父目录、只想试几段动作时，建议用这个选项指向专用目录。
3. 动作名取文件名去掉 `.motion3.json` 的部分。不同文件即使分属不同子目录也不能重名。默认循环首个以 `idle` 开头的动作（忽略大小写），找不到则选第一项。`--idle` 必须与动作名完全一致，区分大小写。

例如，只取一个待机和一个幅度较大的动作做试转换。把下面两个源文件换成实际路径。只复制动作到独立目录，模型和图集留在原处。若动作在源目录中重名，给副本取不同的文件名。后续命令使用副本的名字。

```bash
actions='source/actions'
mkdir "$work/sample"
cp "$actions/idle01.motion3.json" "$work/sample/idle01.motion3.json"
cp "$actions/wave.motion3.json" "$work/sample/wave.motion3.json"
out="$work/sample-preview"
python3 tools/import_live2d.py "$model" "$out" --motions "$work/sample" --idle idle01
```

确认待机和动作正确后，若要转换整个外置动作目录，执行下面的命令。若只需要模型入口已列出的动作，去掉 `--motions "$actions"`。后面的示例使用最近一次设置的 `out`。

```bash
out="$work/selected"
python3 tools/import_live2d.py "$model" "$out" --motions "$actions" --idle idle01
```

### 待机循环接缝

预览和交互导出都只检查选作待机且源文件声明 `Meta.Loop: true` 的动作。即使其他动作在预览播放器里反复播放，导入时也保留原始起止点。已有资产需从源文件重新转换。

转换器在物理采样后检查可见网格。若同一顶点在某一轴上的首尾距离既超过画布高度的千分之一，又超过该轴首段和末段中较大单步位移的两倍，就把首尾参数按平滑曲线重叠。重叠长度取原周期的四分之一向下取整，最多 45 个采样间隔（1.5 秒）。中段速度不变，循环周期相应缩短。画面和动态触摸网格共用处理后的姿态。播放器无需额外混合。

查看 `motions.json` 的 `approximations`。出现 `idle loop blended over N samples` 表示新起点对应原样本 N，结尾 N 个间隔是混合段。15 秒待机重叠 45 个间隔后，每轮为 13.5 秒。请按实际 `ticks` 检查至少两次循环。对照原始采样时，可在动作副本中把 `Meta.Loop` 设为 `false` 后重新导入。

平滑是离线近似。存在动态部件透明度、首尾绘制顺序变化或明显的可见性切换、少于 12 个采样间隔，或待机参数缓存超过 16 MiB 时，工具保留原动作，并以 `idle loop unchanged` 标明原因。此时若仍有跳变，检查原动作的部件切换和物理初态。接缝未超过检测阈值时不调整，也不产生警告。

首尾仅一侧可见且不透明度达到 50% 的部件按明显切换处理。低于此值的高光淡入淡出允许参与平滑。几何距离仅比较两端均可见的顶点，避免把隐藏部件的零坐标当成大幅位移。平滑后若检测到隐藏网格的坐标全为零，转换器先用缓存姿态预演一轮，让延迟初始化的网格就绪。预演不推进物理，也不增加运行时的采样数。

### 查看清单和单独播放

下表和预览命令适用于未传 `--interactions` 的输出。待机会话提取有效的 `HitAreas`，清单记录网格 ID 和名称。要触发动作，需[显式绑定反应](live2d-wallpaper.md)。

| 文件 | 用途 |
| --- | --- |
| `model.nkm`、`session.nks.json` | 默认动作独立存放，时间线为 `play`。打开待机时不用加载其他动作 |
| `sheet*.png` | 这套服装共用的重排图集，保留在模型文件旁 |
| `motions.json` | 离线清单，记录动作名、对应文件、时长、跟随通道、各组开销和近似项 |
| `bankNNN.nkm` | 其余动作分组存放，组内共享网格和变形数据 |
| `takeNNN.nks.json` | 从某一组选择一段动作循环播放 |

```bash
python3 - "$out" <<'PY'
import json, sys
from pathlib import Path
report = json.loads((Path(sys.argv[1]) / 'motions.json').read_text(encoding='utf-8'))
print('idle', report['idle'], 'tracking', report['tracking'])
for name, clip in report['motions'].items():
    print(name, clip['ticks'] / 60, 's', clip['file'], clip['session'], clip['timeline'])
for note in report['approximations']:
    print('warning', note)
PY
```

**按清单配对 `file` 与 `session`**。一个 `bank` 可以对应多个 `take`，编号未必相同。播放器不会读取 `motions.json` 来切换动作。`--reaction` 查找会话里的反应标签，裸预览会话的 `reactions` 为空。

以下命令用原动作名 `wave` 选择预览，替换成清单中实际存在的名字即可。如需定步截图，取消示例中 `cmd +=` 一行的注释。

```bash
python3 - "$out" wave "$player" <<'PY'
import json, subprocess, sys
from pathlib import Path
root, name, player = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
clip = json.loads((root / 'motions.json').read_text(encoding='utf-8'))['motions'][name]
cmd = [player, '--model', root / clip['file'], '--session', root / clip['session'],
       '--mute', '--no-save', '--fit', '--width', '1280', '--height', '720']
# 要截取中点附近的完整采样帧，取消下一行的注释。
# cmd += ['--steps', str(2 * (clip['ticks'] // 4)), '--capture', root.parent / 'mid.png']
subprocess.run(cmd, check=True)
PY
```

## 放入资产库

一套服装放在一个型号目录。下面只复制默认动作和它需要的图集。保留 `out` 供逐段预览。发布前在独立目录验证，可避免覆盖已有资产。

```bash
dest="$work/assets/characters/hero/default"
mkdir -p "$work/assets/characters/hero"
mkdir "$dest" && cp "$out/model.nkm" "$out/session.nks.json" "$out"/sheet*.png "$dest/"
"$player" --assets "$work/assets" --character hero/default --mute --no-save --fit \
    --config "$work/launch.json" --state "$work/panel.json"
```

其他服装各自转换，放在 `hero/winter/` 等同级目录。不同服装的同名图集不要混放。壁纸插件选择包含 `characters/` 的 `assets/` 目录。静态背景放在 `assets/backgrounds/`，动态背景和语音目录见[资产格式](asset-format.md)。只有一个待机的型号也可以参与换装和背景切换。

要把多段动作做成点击反应，按[触摸反应示例](live2d-wallpaper.md)从源动作组装带多条时间线的 `model.nkm` 和配套会话，再把组装结果作为一个型号。每套服装分别复核命中位置、语音时长和恢复姿态。

## 实时跟随与动作的关系

[参数探测](../tools/live2d_import/tracking.py)在 SDK 中从默认姿态逐一对支持的参数做双向测试。取样距离按默认值到对应端点的比例计算，例如眼球 X 为 84%，头部 X 为 14%。动作本身的变形权重按时间插值。额外的父层对动画中的图块做小幅平移或转动，输入为零时回到原动作。裁剪源和被裁剪的图块各自保留原来的绑定。此方法近似默认姿态附近的响应，无法完整复现所有参数同时变化的多维插值。

| Cubism 参数 | NekoMote 行为 |
| --- | --- |
| `ParamEyeBallX/Y` | 眼球随指针移动。将 SDK 向上的 Y 轴换成屏幕向下的 Y 轴，用有响应的可见眼球网格中心 Y 坐标的中位数估算眼线 |
| `ParamAngleX/Y/Z`、`ParamBodyAngleX/Y/Z` | 头部和身体叠加有限的朝向变化。保留原动作转身和脚部支撑 |
| `ParamHairFront/Side/SideL/SideR/Back` | 在已有物理采样上，用一个原生弹簧近似拖拽的横向惯性。没有直接导入原粒子链 |
| `ParamMouthOpenY` | 没有录制口型时，给响应图块添加 `face_talk`。检测到 LipSync 或变化的开口轨道时优先保留录制口型，避免二次张嘴 |

未探测到响应的网格不会额外移动。自定义参数名、仅改变不透明度的参数、绕中心纯形变均可能没有可提取的偏移。没有视线相关响应时预览会话的 `interaction.eye` 为 null。原动作中的眨眼、表情和回摆仍可播放。独立表情库和任意参数混合尚未导入。

`motions.json` 的 `tracking` 记录源模型探测结果。即使其中列出 `face_talk`，带录制口型的动作组仍会关闭额外的嘴部绑定。只检测到头部或身体跟随时，`interaction.eye` 也可能为 0，不能据此判断眼球一定会动。

## 验收与排错

### 用会话探针检查视线

以下命令向默认会话发送两次指针移动，检查每段结束时的输出。无需窗口。把 `point` 改为 `[0,-150]` 和 `[0,150]` 可检查上下方向。

```bash
cat > "$work/gaze.json" <<'JSON'
{"steps":80,"origin":[0,0],"events":[
  {"step":0,"kind":"move","point":[-150,0]},
  {"step":40,"kind":"move","point":[150,0]}
]}
JSON
build/dev/bin/nekomote_session_probe "$out/model.nkm" "$out/session.nks.json" \
    "$work/gaze.json" "$work/gaze-result.json"
python3 - "$work/gaze-result.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding='utf-8') as f:
    result = json.load(f)
for i in (39, 80):
    s = result['samples'][i]
    gaze = s['differences'].get('eyetrack', {})
    print(i, {k: gaze.get(k) for k in ('face_eye_LR', 'face_eye_UD', 'head_LR')})
PY
```

左右移动时，观察 `face_eye_LR` 是否变号。探针输出表明会话产生了输入，最终还要确认对应网格确实移动。用播放器检查转头、闭眼时眼球是否留在眼白遮罩内，拖动后松手检查发梢回摆。若原动作正常但没有跟随，按顺序检查清单中的通道、会话眼线、探针输出和实际画面。

### 与源动作对照

核对原始采样时使用单动作预览，先检查[待机循环接缝](#待机循环接缝)是否调整过起点。交互导出的入场和恢复会混合当前姿势与目标动作，过渡区间应单独做[连续性检查](live2d-wallpaper.md#检查命中和恢复)。

1. 对照端从同一套原始模型重新加载每个动作，关闭随机输入、自动呼吸、附加眨眼和循环，整体淡入和淡出设为零。按 [SDK 采样器](../tools/live2d_import/cubism.py) 的顺序，每次先推进动作和物理各 1/30 秒，再记录姿态。第 0 个样本已经推进了一次，不能拿加载后的静止画面直接比较。
2. NekoMote 的动作时钟是每秒 60 tick，清单的 `ticks` 除以 60 得到秒数。动作内从 0 开始计数的样本 `n` 对应 `--steps` 的整数值 `2 * n`，例如第 15 号样本传 `--steps 30`。渲染帧率无需设为 30。选择同一视口、背景、缩放和原点，先在无指针输入下对照。
3. 至少检查起始、峰值、中点、结束前和循环交界。循环边界可能已回到起点，额外检查 `ticks - 2`。重点看发丝高光、耳侧遮挡、半闭眼、嘴角和交叉手臂。记录出现差异的动作名、步数及 `approximations`。近似项为空也不能代替画面对照。

### 如何处理警告和失败

普通遮罩使用原生 stencil，乘法使用 bm19。ArtMesh 按 UV 三角形裁取纹理，保留一圈原始纹素供双线性采样，在透明边缘扩展相邻颜色，保留源顶点对应关系和三角形索引。以下几类信息需要分别处理。

| 现象或信息 | 处理 |
| --- | --- |
| 找不到 `_live2d`、Core 符号或动态库 | 在运行脚本的同一个 Python 环境执行上面的导入检查，核对绑定版本、平台及 OpenGL 运行库 |
| `expected an unencrypted MOC3`、一致性检查失败 | 核对入口和 `Moc` 路径，取得完整、受支持的未加密导出文件 |
| `duplicate motion name`、`unknown motion` | 缩小 `--motions` 目录，核对去掉双后缀后的名称和大小写 |
| `unbound parameter`、`unbound part` | 动作引用模型没有的参数或部件。确认动作与服装匹配，逐段检查缺失的表现 |
| `SDK failed to start motion` | SDK 未能启动动作。用 `--motions` 只选这段动作，检查文件和 SDK 版本。工具在物理求值前检测启动失败，避免把物理摆动误当作有效动作 |
| `animated parameters stayed constant before physics` | 绑定的变化曲线在 30 Hz 采样点上全部保持不变。核对动作时长、参数范围和参数 ID。短于采样间隔的变化也可能产生此警告 |
| `not baked`、`additive highlight approximated` | 独立表情库和 Pose 组未导入，加色高光用白色覆盖近似。按清单列出的图层复核，必要时调整源素材 |
| `unsupported curve`或离屏效果 | 支持 Parameter、PartOpacity 和 Model 的 EyeBlink、LipSync。整模型的 Model/Opacity 仍要求所有端点和控制点为 1。其他不支持的曲线会中止转换 |
| `exceeds atlas page size` | 轻微越界的 UV 保持原坐标，通过延伸边缘像素取色。图集页为 4096 × 4096，四边各留 2 像素。超过 4092 的图块仅在所选动作全程隐藏且未用作遮罩源时允许跳过。检查报错部件，必要时拆分或降低图集分辨率 |
| `shape rank exceeds 64` | 工具会自动拆分预览组。若单段仍然超限，可用 `--motions` 隔离出错动作，简化源动作或拆分模型。各批次权重不可直接拼接 |
| `weight rounding error exceeds 0.1 model pixel` | 该组用了完整的 16 位权重后仍无法保证精度。先将动作分批转换，缩小同组位移范围。若单段也失败，复核源网格的大幅位移和异常关键帧 |

标准动作使用 `Version=3`。时长须大于 0 且不超过 600 秒，曲线列表非空，分段终点时间递增，曲线、分段和点的数量均与内容一致。[动作校验](../tools/live2d_import/motion.py)也能识别标成 `Version=0` 的同结构导出。仅在点数正确或每条曲线恰好多计 3 个点的已知情形下规范化，并在清单中记录。其他版本或无法核实的计数会报错。为避免 SDK 误读科学计数法，临时文件中的指数数值展开为等值小数。原文件保持不变。

`PartOpacity` 按部件 ID 作用到采样模型，支持常量、线性、三次贝塞尔、阶梯和反向阶梯。每段从默认显隐状态开始。结果写入已有的图层透明度轨道，播放器无需额外计算。工具不推断独立 `pose3.json` 中的互斥组切换和联动规则。验收时要检查手臂等替换部件在不同动作中是否重叠或消失。

每个几何采样块最多 256 个样本且不超过 16 MiB。SDK、图集、权重和编码缓冲另占内存。模型容器的解压上限为 512 MiB。

## 从动作提取变形目标

[SDK 采样器](../tools/live2d_import/cubism.py)使用 [Cubism Core 的顶点坐标](https://docs.live2d.com/en/cubism-sdk-manual/drawablevertexpositions/)，按各自模型的像素比例换算坐标并翻转 Y。SDK 只在转换阶段使用。采样块共享同一个动作和物理状态，新动作才重置。当一段动作有几千个采样点时，也无需同时保存所有顶点姿态。

1. [图块分析](../tools/live2d_import/author.py)分别处理可见网格和必要的遮罩源。图块完全隐去且未用作遮罩源时，该块无需产生形变键。透明度与层序共用常规图层关键帧，保留变化边界，删除重复保持和可准确线性插值的透明度键。
2. [变形分析](../tools/live2d_import/geometry.py)在每块内按最大顶点坐标误差保留必要的时间采样。长边不足 90 像素时阈值为 0.32 模型像素，其他为 0.68。每块的首尾都保留，动作交界两侧有独立姿态。
3. 用第一份有效姿态作为基准。每个新姿态减去基准，投影到此图块已有的正交方向上。当最差坐标残差超过上述时间阈值的一半，取相应的整份残差，重新正交化、归一化并加入基底。以前的姿态在新方向上的系数为零。静态图块只保留初始网格。
4. 每个图块最多 64 个方向。达到上限后先在现有基底内调整权重。多段合组超限时拆组重试。若单段仍超限，工具从初态重放一次，只保留超限网格的完整采样，使用奇异值分解重新拟合，仍按第 3 步的最大坐标误差验收。重拟合的原始坐标总量上限为 16 MiB，单个矩阵较短的一边最多 1024 项，分解还需额外临时内存。若超出预算或精度不达标，转换失败。
5. 每个方向单独取量化步长，步长乘入顶点增量，将有符号 16 位权重按列去除冗余符号位。舍入误差上界超过 0.1 模型像素时，先用完整 16 位重试。若仍超限，工具将各方向的权重原点移到其范围中点，同时调整基准顶点，让单向大幅动作也能利用正负两侧的取值范围。仍无法达到精度要求时拒绝导出。
5. [原生求值](../src/runtime/geometry_scene.cpp)从图层绑定的参数取得时间，查找相邻权重键，线性插值后计算每个顶点的位置。每个顶点等于初始位置加各方向位移与权重的乘积之和。跟随、父层变换、遮罩和混合仍通过场景图执行。位移和权重由场景只读共享，求值过程不创建中间姿态数组。

普通遮罩取源网格覆盖的并集。没有三角形的成员不贡献覆盖，全部为空时目标保持隐藏。三角网格可以同时作为遮罩源和被裁剪对象，包括相互引用。写入遮罩时直接采样源网格纹理，自身裁剪仅用于颜色绘制。缺少必要的源图块仍会报 `missing mask geometry`，请检查源网格的 UV、尺寸和纹理透明度。

反向遮罩使用同一组源网格，在取完并集后对覆盖率取反。源网格以外的目标区域保持可见。空并集会让反向遮罩的目标完整显示。对照源播放器时，可在转头、抬臂和换装时检查轮廓交界处，尤其是耳朵与脸、手臂与衣袖的重叠。若旧清单含 `inverted mask omitted`，请升级播放器并用原始模型和同一套动作、交互配置重新导入。已导出的文件没有保存这组遮罩引用，无法只靠升级播放器恢复。

对同一纹理上共用边界 UV、三角形位于边界两侧且默认端点重合的相邻网格，转换器联合拟合形变并共享跟随变换。写入时保留各自的拓扑、透明度、深度和遮罩。清单中的 `stitched_drawables` 统计参与联合拟合的网格数。放大检查接缝时应同时测试待机、反应和指针跟随。不同纹理、不同 UV 的拼接无法靠这套规则自动识别。

时间简化、基底拟合和量化是三个独立误差来源。上述阈值以模型像素为单位，不能直接当作屏幕误差。动作只覆盖输入素材给出的参数轨迹。对角度、眨眼、口型等同时变化时的任意组合，无法由有限采样恢复完整的源参数关系。

## 数据结构与开销

默认待机独立成组。预览中含部件隐藏或淡化的动作，以及经过奇异值分解重拟合的动作，各自独立成组，避免将其他动作的变形开销带入预览。使用 `--interactions` 的正式壁纸仍允许部件显隐动作共享数据。其他动作按是否录有口型分开，每组最多 16 段，累计源时长以 60 秒为界。若加入下一段会使某图块超出 64 个方向，工具先保存已完成的动作，再将当前段从独立初态采样到新组。单段超过一分钟时单独成组，连续推进物理。分组影响预览模型大小和加载范围。正式壁纸若将多个反应组装进同一模型，加载时也会读入这些反应的数据。先按实际交互需求筛选动作，再核对换装耗时和内存。

原生 `type=100` 表示三角网格叶子图层，用常规图层帧选择纹理、深度与透明度，`morph` 记录网格。播放时不识别 Cubism 的参数名称或文件路径。顶点数为 V，方向数为 R，权重键数为 K。

| 字段 | 含义 |
| --- | --- |
| `positions`、`uv` | 各为 2V 个小端 float32，MessagePack bin。局部模型坐标与左上角为原点的图块归一化 UV |
| `indices` | MessagePack bin，小端 uint32，每三个索引构成一个三角形，索引必须小于 V |
| `rank` | R，取值 0 至 64 |
| `deltas` | MessagePack bin，按顶点、方向、XY 排列，2VR 个小端 float32 |
| `times` | MessagePack bin，K 个严格递增的小端 uint32，按图层参数时间取值 |
| `weight_bits` | 长度为 R 的整数数组，各方向占 1～16 位 |
| `weights` | MessagePack bin，每个键从字节边界开始，各方向按原序用补码从低位向高位排列。非空流末尾附两个零字节，供最后一列安全读取三个字节 |

静态图块 R 和 K 同为零，位宽、时间、权重和增量均为空。每个新动作主要增加权重和时间数据。若引入新的变形方向，也会增加整组权重的列数。按图块估算常驻数据时，动态网格的增量、时间和权重流共占 `8VR + 4K + K × ceil(sum(weight_bits)/8) + 2` 字节，另计初始网格、场景图和纹理。加载器校验索引、形状、有限数值、时间顺序及元素数量，编译时汇总顶点和索引容量。

`motions.json` 的 `banks` 按模型文件统计。`frames` 为普通图层帧数，`shapes` 为各网格方向数之和，`mesh_keys` 为权重键数，`weights` 为权重标量数，`bytes` 为模型文件大小。不要按引用同一文件的动作个数重复计费。图集、会话和音频另计。磁盘占用不能直接推算运行时内存或帧耗时。对照条件见[性能记录](optimization-lessons.md#三角网格与共享变形目标2026-12-28)。

启用[网格过渡](asset-format.md#动作过渡)时，每个实例为所有动作中出现过的不同图集资源各预留一份二维位置，合计每顶点 8 字节，另有资源索引和透明度等状态。相同资源跨动作共用位置区。保留各动作实际可见的网格和必要的遮罩来源即可。为每套动作补齐不可见图层会增加待机遍历成本。

## 迁移已转换的三角模型

本版要求三角网格使用二进制拓扑和按列打包的权重。优先从源模型重新转换。如果已有定制动作、语音或触摸绑定，先复制资产目录，再用转换环境中的 Python 运行以下命令。迁移只需要 NumPy、Pillow、msgpack，无需启动 Cubism。v1 会话需先按[会话迁移说明](asset-format.md#交互会话-v2)升级。

```bash
python3 tools/pack_dynamic_assets.py path/to/copied/assets
```

工具逐文件替换副本中的旧三角模型及带嵌套顶点关键帧的 v2 会话。迁移不改动作顺序、贴图、语音和反应规则。普通 E-mote 图层和椭圆无需转换。已有动作清单里的文件大小是导出时的统计值，迁移后以实际文件为准。旧播放器不能播放新三角模型。
