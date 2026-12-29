# 给 Live2D 转换模型配置触摸反应

用 `--interactions` 把待机和指定的反应编译进同一份 `model.nkm`。它适合使用已知触摸区域、动作和可选语音制作壁纸。若只想逐段检查动作，先看[独立预览](live2d-import.md#转换和预览)。

## 先确定名称

从仓库根目录运行。按[转换指南](live2d-import.md#转换和预览)准备离线依赖和播放器。下面假设已准备 `idle01.motion3.json` 和 `wave.motion3.json`。替换为实际文件名，动作名不含双后缀。

```bash
model='source/hero.model3.json'
actions='source/actions'
work=$(mktemp -d experiments/interactive-XXXXXX)
player=build/dev/bin/nekomote_player
python3 tools/import_live2d.py "$model" "$work/preview" --motions "$actions"
python3 - "$work/preview/motions.json" <<'PY'
import json, sys
report = json.load(open(sys.argv[1], encoding='utf-8'))
print('动作', list(report['motions']))
print('网格 ID 和触摸名称', report['hit_areas'])
print('近似项和缺失引用', report['approximations'])
PY
```

若 `.model3.json` 的 `FileReferences.Motions` 已声明所需动作，去掉两次转换命令中的 `--motions "$actions"`。使用入口列表时，清单的 `groups` 还会列出原分组。已有名称和绑定关系时可以跳过预览转换。

## 一次生成可交互型号

例如模型的 `HitAreas` 包含 `{"Name":"Face","Id":"HitAreaFace"}`，点击脸部播放一次挥手。配置键可以填 `Name` 或具体的 `Id`。同名的左右手会一起绑定，精确匹配的 ID 优先。

```bash
cat > "$work/interactions.json" <<'JSON'
{
  "idle": "idle01",
  "reactions": {
    "Face": [{"motion": "wave", "label": "greet"}]
  }
}
JSON
bundle="$work/assets/characters/hero/default"
python3 tools/import_live2d.py "$model" "$bundle" \
    --motions "$actions" --interactions "$work/interactions.json"
"$player" --assets "$work/assets" --character hero/default --fit --no-save \
    --config "$work/launch.json" --state "$work/panel.json" --show-touch-regions
```

输出型号目录必须尚不存在。更换服装时为每个模型入口选择独立的新目录。单独复制型号时保留 `model.nkm`、`session.nks.json`、全部 `sheet*.png` 和生成的 `audio/`。清单 `motions.json` 用于核查，播放器不读取它。

- 命令行 `--idle` 优先于配置中的 `idle`。都省略时按[默认规则](live2d-import.md#选择动作)选择。反应需使用其他动作。导出时自动检查[待机循环接缝](live2d-import.md#待机循环接缝)，动态命中区域随处理后的待机一起采样。
- 每条反应必须有 `motion`。可选的 `label` 在整个会话内唯一，保留名为 `play`。省略时自动使用区域名加下划线和序号，例如 `Face_1`。
- 只编译待机与实际绑定的动作。同一动作可以在不同区域或同一区域重复使用，形变数据只保存一次。清单的 `reactions` 给出标签对应的源动作，`motions` 给出组内起点和持续 tick。实际反应时长看会话的 `duration_ticks`。
- 工具不猜测点击后要播放的动作，也不扫描应用的台词、语音包或事件脚本。未知区域、动作、重复标签或音频转换失败会中止发布。

## 多条反应和语音

同一区域的数组可包含多条反应。每次命中由会话随机选择一条，允许连续选中同一条。以下片段替换上例中的 `reactions` 值。

```json
{
  "Face": [
    {"motion": "wave", "audio": "voices/hello.ogg"},
    {"motion": "wave", "audio": "voices/hello-again.wav"},
    {"motion": "nod"}
  ]
}
```

音频相对路径以配置文件所在目录为基准。提供 `audio` 时需安装 `ffmpeg` 和 `ffprobe`。工具读取首条音轨并转成 16 位 FLAC，支持单声道或双声道，保留采样率。同一输入路径只转换一次。没有配音时省略 `audio`，无需安装音频工具。录有口型的反应组保留原曲线，其他组在探测到嘴部响应时可使用会话的音量驱动。

## 没有可用的 HitAreas

可以显式提供静态椭圆。以下完整配置声明一个自定义区域，中心和半径均为模型坐标，示例值需在播放器里校准。自定义名称不能与已有区域的 ID 或名称冲突。原始网格在重叠时优先。

```json
{
  "idle": "idle01",
  "ellipses": {"badge": {"center": [20, 160], "radius": [80, 60]}},
  "reactions": {"badge": [{"motion": "wave", "label": "greet"}]}
}
```

## 检查命中和恢复

在播放器中短按并松开，逐一检查各区域中心、重叠边界、左右手、缩放与镜像。反应播放时不接受新触摸。只想排查动作本身时可跳过命中检测。

```bash
"$player" --model "$bundle/model.nkm" --session "$bundle/session.nks.json" \
    --mute --fit --no-save --reaction greet --steps 20 --capture "$work/reaction.png"
```

交互导出会在进入动作和恢复待机时写入[网格过渡](asset-format.md#动作过渡)。触摸时从实际显示的姿态出发，入场用 12 个 60 Hz 时钟步（0.20 秒），短动作最多取动作时长的一半。反应期间待机时间线继续走，语音更长时保持动作末姿。恢复用 18 步（0.30 秒）衔接当前待机进度。转换器不再生成额外的收尾帧。旧交互包要从源文件重新转换，单改会话会保留原先烘焙的回程。

在不同待机时刻触发同一动作，分别检查触摸前后、动作中段、恢复开始与结束时的连续帧。重点看发丝接缝、眼睛遮罩、嘴型和淡出的部件。可在会话中分别调整动作及恢复的 `transition.ticks`，同步设置 `recovery_ticks` 以覆盖恢复期。只增加 `recovery_ticks` 仅会延长输入锁定时间。

这里的时长是导出策略。运行时在已采样的顶点和透明度之间插值，绘制顺序在过渡中点切换。它不能逐参数复现 Cubism 的淡入淡出、非线性变形或动作优先级。

## 还原源模型的触摸区域

标准 `HitAreas` 给出区域名称和可绘制对象 ID。它没有规定点击后应播放哪个动作。先列出当前型号中实际存在的网格，再按制作意图绑定反应。下面的检查在默认姿态下运行，沿用主指南的 `model`。

```bash
python3 - "$model" <<'PY'
import json, sys
from pathlib import Path
sys.path.insert(0, 'tools')
from live2d_import import cubism

model = Path(sys.argv[1])
doc = json.loads(model.read_text(encoding='utf-8-sig'))
cubism.live2d.enableLog(False)
cubism.live2d.init()
core = cubism.Core(model.parent / doc['FileReferences']['Moc'])
drawables = {name: i for i, name in enumerate(core.names)}
for area in doc.get('HitAreas', []):
    name, key = area['Name'], area['Id']
    i = drawables.get(key)
    if i is None or not len(core.faces[i]):
        print(name, key, '无可用三角网格')
        continue
    xy = core.xy[i] * core.scale
    print(name, key, len(core.faces[i]), '个三角形', xy.min(0), xy.max(0))
PY
```

命中网格可能完全透明。工具按源文件顺序保留有三角形的区域，采样待机中的顶点位置，并以 `phase` 写入[会话变形键](asset-format.md#交互会话-v2)。区域跟随录制的待机，不额外叠加鼠标视线偏移。包围盒只用于检查，判定使用原三角形。没有绑定反应的区域不会在播放器中激活。
