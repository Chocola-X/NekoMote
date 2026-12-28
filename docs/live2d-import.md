# Live2D 动作离线转换

[转换工具](../tools/import_live2d.py)从一套 Cubism `.model3.json` 和动作文件生成 NekoMote schema 6 资产。适合已有完整动作的模型。每个动作会生成一条控制播放进度的时间线和一组可插值的曲面、透明度及层序关键帧。播放器仍由 NekoMote 负责求值、合成遮罩和渲染，运行时无需 SDK 或 Python。

这是实验性转换。工具只读取标准 Cubism 资产。它为预览写出没有角色专属规则的会话，既不扫描角色包的台词、对话记录和事件脚本，也不按动作名推断触摸反应。需要制作完整壁纸时，在独立的资产组装脚本中按[模型制作指南](model-authoring.md)配置触摸、反应、音频和背景。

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
| `model.nkm`、`session.nks.json` | 默认动作与预览会话，模型硬链接到对应的 take 文件 |
| `sheet*.png` | 这套服装所有动作共享的重排图集，需保留在同一目录 |
| `motions.json` | 原动作名、文件名、时长（60 tick/s）、探测到的通道和已知近似项 |
| `takeNNN.nkm` | 单动作循环，配同目录的预览会话使用 |

按名字播放任意一个已转换动作，例如 `wave`。

```bash
out=experiments/hero-actions
file=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["motions"][sys.argv[2]]["file"])' \
    "$out/motions.json" wave)
build/dev/bin/nekomote_player --model "$out/$file" --session "$out/session.nks.json" \
    --mute --no-save --fit
```

## 实时跟随与动作的关系

[参数探测](../tools/live2d_import/tracking.py)在 SDK 中从默认姿态分别向每个标准参数的两个端点取样，记录各图块实际响应。动作本身的曲面仍按时间插值。额外的父层对动画中的图块做小幅平移或转动，输入为零时回到原动作。裁剪源和被裁剪的图块各自保留原来的绑定。此方法近似默认姿态附近的响应，无法完整复现所有参数同时变化的多维插值。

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
- 每块 ArtMesh 按 UV 三角形裁取纹理，在透明边缘扩展相邻颜色。按顶点拟合一张 4 × 4 双三次 Bézier 曲面，在缺少顶点的区域向仿射拟合约束。局部折叠、细长曲面和急弯可能偏离原三角网格。控制点、透明度或层序变化足够大时保留中间关键帧。
- 普通遮罩使用原生 stencil，乘法使用 bm19。加色高光近似为白色覆盖，反向遮罩省略，具体图层会写入清单。对照时尤其检查发丝亮度、耳侧遮挡、半闭眼、嘴角和交叉手臂。
- 单个图块含边距需能放入 4096 × 4096 图集页。单个动作最长 600 秒，几何采样缓冲上限 512 MiB，模型容器解压上限同为 512 MiB。较长动作可能需要拆分。默认模型和单动作共享纹理，每个动作的曲面数据单独存储。
- 逐动作验收可固定相同的窗口、背景、缩放和原点，SDK 的第 n 个 30 Hz 样本对应播放器 `--steps 2n --capture frame.png`。分别检查起始、峰值、中点、结束前和循环交界。对比前关闭自动呼吸、眨眼和随机输入。只比较中点无法覆盖整段动作。

## 加载成本

采样结果记录每个图块的曲面。模型里的关键帧总数是所有图块保留的关键帧之和，同一个时刻可能对应几百条记录。将多段动作组装为同一份壁纸时，它们都会在换装时载入。排查加载慢时，分别测量 `asset_io::load_asset`、会话编译、音频和图片解码。用模型的 `total_frames`、`bp_nonnull`、解压后字节数解释开销，单看图集分辨率容易误判。

加载器可以直接读取转换工具输出的连续曲面帧，减少逐个字段建立临时对象的开销。原有 schema 6 资产可直接使用。若自行处理 MessagePack，建议保留导出器的字段顺序、单精度控制点和整数时间。重新排序键或改用双精度编码的合法记录仍能加载，可能走常规解析路径。修改导出器后请用真实的长动作检查加载时间、内存峰值和固定时刻截图。

独立预览可以按动作分文件。组装壁纸时只合入实际能触发的动作，其余保留在预览目录。加载加速不会减少常驻动作数据，也不会改变每帧求值的网格密度。
