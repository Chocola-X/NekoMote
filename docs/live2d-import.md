# Live2D 动作离线转换

[转换工具](../tools/import_live2d.py)从一套 Cubism `.model3.json` 和动作文件生成 NekoMote schema 6 资产。适合已有完整动作的模型。每个图块保留源三角形和 UV。组内各段动作共享初始顶点和变形目标，各自通过时间线驱动权重、透明度和层序。播放器仍由 NekoMote 负责求值、合成遮罩和渲染，运行时无需 SDK 或 Python。

这是实验性转换。工具只读取标准 Cubism 资产。它为预览写出没有角色专属规则的会话，既不扫描角色包的台词、对话记录和事件脚本，也不按动作名推断触摸反应。需要制作完整壁纸时，在独立的资产组装脚本中按[模型制作指南](model-authoring.md)配置触摸、反应、音频和背景。

**播放器要求**。使用含三角网格图层的本版 NekoMote。模型仍使用 schema 6 容器，新增的图层类型和二进制字段需要新版加载器和求值器。旧播放器会拒绝新模型。原有猫娘、手绘模型和旧版曲面转换结果可以直接用新版播放器打开。要获得新结构，请从原始素材重新导出到空目录。

## 准备环境

仅处理来源可信且有权转换的本地模型。备好未加密的 MOC3、模型引用的纹理和物理文件，保留相对目录结构。工具调用第三方 Python 绑定 `live2d-py` 中的 Cubism SDK 和该二进制导出的 Core 接口。仓库不分发 SDK。使用和分发前分别核对绑定、SDK 和素材的许可。

验证环境为 Linux x86_64、Python 3.11。Debian 12 可用系统的 `python3-numpy`、`python3-pil`、`python3-msgpack` 和 `python3-opengl`，另装匹配平台的绑定。也可在仓库根目录隔离安装[验证过的版本](../tools/live2d_import/requirements.txt)。转换本身不创建显示窗口，绑定需要系统有 OpenGL 运行库。

```bash
python3 -m venv experiments/cubism-env
source experiments/cubism-env/bin/activate
python3 -m pip install -r tools/live2d_import/requirements.txt
```

这些依赖仅供离线脚本使用，默认和系统依赖两套 CMake 构建均无需修改。预览和无窗口验证可分别构建 `nekomote_player` 和 `nekomote_session_probe`。

## 转换和预览

在仓库根目录运行。输出必须是新目录，工具在同级临时目录转换，成功后一次发布，已有目标会被保留。

```bash
python3 tools/import_live2d.py source/hero.model3.json experiments/hero
build/dev/bin/nekomote_player --model experiments/hero/model.nkm \
    --session experiments/hero/session.nks.json --mute --no-save --fit
```

默认采用模型引用的动作列表。列表为空时递归扫描模型目录下的 `*.motion3.json`。没有动作时输出静态默认姿态。动作单独存放时，用 `--motions` 指定目录覆盖默认列表。以去掉 `.motion3.json` 的文件名选动作，重名冲突会报错。默认待机选首个以 idle 开头的动作，找不到则用列表第一项。

例如，单独指定动作目录，并选择默认循环动作。

```bash
python3 tools/import_live2d.py source/hero.model3.json experiments/hero-actions \
    --motions source/actions --idle idle01
```

| 输出 | 用途 |
| --- | --- |
| `model.nkm`、`session.nks.json` | 默认动作单独存放。启动时只读默认模型 |
| `sheet*.png` | 整套服装共用的重排图集 |
| `motions.json` | 按动作名查找模型文件、预览会话、时间线和时长。另有每组开销与近似项 |
| `bankNNN.nkm` | 其余动作按组存放。组内共享网格和变形数据 |
| `takeNNN.nks.json` | 选择组内某段动作循环播放，配合同一条清单记录的模型文件使用 |

默认待机独立成组。其他动作按是否包含录制口型区分。每组最多 16 个动作，累计源时长以 60 秒为界。单段超过一分钟时单独一组，保留物理状态的连续性。此分组只决定转换工具的预览布局。壁纸可以单独通过 `MotionBank.append` 组织所需的反应，使用返回的起点和长度为每个反应创建时间线。切勿手工拼接两个模型的权重，因为它们的变形基底不同。

按原文件名播放 `wave`，使用清单中的文件组合，不依赖动作顺序或编号。

```bash
python3 - experiments/hero-actions wave <<'PYTHON'
from pathlib import Path
import json, subprocess, sys
root = Path(sys.argv[1])
clip = json.loads((root / 'motions.json').read_text())['motions'][sys.argv[2]]
subprocess.run(['build/dev/bin/nekomote_player', '--model', root / clip['file'],
                '--session', root / clip['session'], '--mute', '--no-save', '--fit'], check=True)
PYTHON
```

## 实时跟随与动作的关系

[参数探测](../tools/live2d_import/tracking.py)在 SDK 中从默认姿态分别向每个标准参数的两个端点取样，记录各图块实际响应。动作本身的变形权重按时间插值。额外的父层对动画中的图块做小幅平移或转动，输入为零时回到原动作。裁剪源和被裁剪的图块各自保留原来的绑定。此方法近似默认姿态附近的响应，无法完整复现所有参数同时变化的多维插值。

| Cubism 参数 | NekoMote 行为 |
| --- | --- |
| `ParamEyeBallX/Y` | 眼球随指针移动。将 SDK 向上的 Y 轴换成屏幕向下的 Y 轴，用可见响应网格的高度中位数估算眼线 |
| `ParamAngleX/Y/Z`、`ParamBodyAngleX/Y/Z` | 头部和身体叠加有限的朝向变化。保留原动作转身和脚部支撑 |
| `ParamHairFront/Side/SideL/SideR/Back` | 在已有物理采样上，用一个原生弹簧近似拖拽的横向惯性。没有直接导入原粒子链 |
| `ParamMouthOpenY` | 没有录制口型时，给响应图块添加 `face_talk`。检测到 LipSync 或变化的开口轨道时优先保留录制口型，避免二次张嘴 |

未探测到响应的网格不会额外移动。自定义参数名、仅改变不透明度的参数、绕中心纯形变均可能没有可提取的偏移。没有视线相关响应时预览会话的 `interaction.eye` 为 null。原动作中的眨眼、表情和回摆仍可播放。独立表情库和任意参数混合尚未导入。

验收时先在相同步数比较无输入姿态，再给会话探针发送左右、上下 move 事件，检查 `eyetrack` 输出及最终网格。用实际播放器拖动后松手，检查发梢回摆。检查转头时眼球是否留在眼白遮罩里，闭眼和嘴角有没有露底。裸预览会话没有音频，验证音量驱动需要另配含音频的反应。

## 转换边界和验收

- 每个动作从独立初态开始，通过 SDK 播放动作和物理，去掉动作整体淡入淡出，以 30 Hz 采样。原动作中的 LipSync 可以随动作保留。声音文件、独立表情库、Pose 组、源应用事件和对话规则不转入会话。暂不支持 PartOpacity 轨道、离屏效果和嵌套遮罩源。
- 每块 ArtMesh 按 UV 三角形裁取纹理，在透明边缘扩展相邻颜色。保留源网格的顶点对应关系和三角形索引，重排图集后按图块局部坐标换算 UV。
- 普通遮罩使用原生 stencil，乘法使用 bm19。加色高光近似为白色覆盖，反向遮罩省略，具体图层会写入清单。对照时尤其检查发丝亮度、耳侧遮挡、半闭眼、嘴角和交叉手臂。
- 单个图块含边距需能放入 4096 × 4096 图集页。单个动作最长 600 秒，单块采样数据最多 256 个样本且不超过 16 MiB。SDK、图集、权重、编码缓冲等另占内存。模型容器解压上限为 512 MiB。
- 逐动作验收可固定相同的窗口、背景、缩放和原点，SDK 的第 n 个 30 Hz 样本对应播放器 `--steps 2n --capture frame.png`。分别检查起始、峰值、中点、结束前和循环交界。对比前关闭自动呼吸、眨眼和随机输入。只比较中点无法覆盖整段动作。

## 从动作提取变形目标

[SDK 采样器](../tools/live2d_import/cubism.py)使用 [Cubism Core 的顶点坐标](https://docs.live2d.com/en/cubism-sdk-manual/drawablevertexpositions/)，按各自模型的像素比例换算坐标并翻转 Y。SDK 只在转换阶段使用。采样块共享同一个动作和物理状态，新动作才重置。当一段动作有几千个采样点时，也无需同时保存所有顶点姿态。

1. [图块分析](../tools/live2d_import/author.py)分别处理可见网格和必要的遮罩源。图块完全隐去且未用作遮罩源时，该块无需产生形变键。透明度与层序共用常规图层关键帧，保留变化边界，删除重复保持和可准确线性插值的透明度键。
2. [变形分析](../tools/live2d_import/geometry.py)在每块内按最大顶点坐标误差保留必要的时间采样。长边不足 90 像素时阈值为 0.32 模型像素，其他为 0.68。每块的首尾都保留，动作交界两侧有独立姿态。
3. 用第一份有效姿态作为基准。每个新姿态减去基准，投影到此图块已有的正交方向上。当最差坐标残差超过上述时间阈值的一半，取相应的整份残差，重新正交化、归一化并加入基底。以前的姿态在新方向上的系数为零。静态图块只保留初始网格。
4. 每个方向单独取量化步长，步长乘入顶点增量，按时间存储有符号 16 位权重。按各坐标的绝对位移之和检查舍入影响，超过 0.1 模型像素时拒绝导出。每个图块最多 64 个方向。超限时工具报出图块和样本位置，可缩小动作集合或拆分源模型。
5. [原生求值](../src/runtime/geometry_scene.cpp)从图层绑定的参数取得时间，查找相邻权重键，线性插值后计算每个顶点的位置。每个顶点等于初始位置加各方向位移与权重的乘积之和。跟随、父层变换、遮罩和混合仍通过场景图执行。只有网格拓扑变化才需要重建索引。位移和权重由场景只读共享，求值过程不创建中间姿态数组。

时间简化、基底拟合和量化是三个独立误差来源。上述阈值以模型像素为单位，不能直接当作屏幕误差。动作只覆盖输入素材给出的参数轨迹。对角度、眨眼、口型等同时变化时的任意组合，无法由有限采样恢复完整的源参数关系。

## 数据结构与开销

原生 `type=100` 表示三角网格叶子图层，用常规图层帧选择纹理、深度与透明度，`morph` 记录网格。播放时不识别 Cubism 的参数名称或文件路径。顶点数为 V，方向数为 R，权重键数为 K。

| 字段 | 含义 |
| --- | --- |
| `positions`、`uv` | 各为 2V 个数。局部模型坐标与左上角为原点的图块归一化 UV |
| `indices` | 每三个索引构成一个三角形，索引必须小于 V |
| `rank` | R，取值 0 至 64 |
| `deltas` | MessagePack bin，按顶点、方向、XY 排列，2VR 个小端 float32 |
| `times` | MessagePack bin，K 个严格递增的小端 uint32，按图层参数时间取值 |
| `weights` | MessagePack bin，按键、方向排列，KR 个小端 int16 |

静态图块 R 和 K 同为零，三个二进制字段为空。每个新动作主要增加权重和时间数据。若引入新的变形方向，也会增加整组权重的列数。按图块估算常驻数据时，三个流共占 `8VR + 4K + 2KR` 字节，另计初始网格、场景图和纹理。加载器校验索引、形状、有限数值、时间顺序及元素数量，编译时汇总顶点和索引容量。

`motions.json` 的 `banks` 按模型文件统计。`frames` 为普通图层帧数，`shapes` 为各网格方向数之和，`mesh_keys` 为权重键数，`weights` 为权重标量数，`bytes` 为模型文件大小。不要按引用同一文件的动作个数重复计费。实测数据和适用范围见[性能记录](optimization-lessons.md#三角网格与共享变形目标2026-12-28)。
