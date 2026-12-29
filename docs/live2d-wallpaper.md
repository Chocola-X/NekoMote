# 给 Live2D 转换模型配置触摸反应

先完成[转换和预览](live2d-import.md#转换和预览)，分别检查待机和反应动作。只想把待机加入资产库时，按[资产库目录](live2d-import.md#放入资产库)复制即可。本例演示点击脸部后播放一次 `wave`，结束时回到 `idle01`，不依赖角色包私有的事件表。

播放器在**当前模型**里查找时间线。预览目录的 `model.nkm` 只含待机，给它的会话添加一条指向 `bank001.nkm` 中 `take001` 的反应不会加载另一个文件。需要在制作时把两段动作放进同一个模型，并在会话里绑定触摸区域和恢复规则。

## 最小可运行示例

在仓库根目录、已激活转换环境的 Bash 中运行。沿用主指南的 `model`、`work` 和 `player`。把 `actions` 和两个源动作名换成实际路径。示例直接调用仓库当前的 [Python 制作函数](../tools/live2d_import/author.py)，适合放进自己的资产组装脚本。先用新目录调试，成功后再放进资产库。

```bash
actions='source/actions'
bundle="$work/interactive"
python3 - "$model" "$actions/idle01.motion3.json" "$actions/wave.motion3.json" "$bundle" <<'PY'
import json, sys, tempfile
from pathlib import Path
sys.path.insert(0, 'tools')
from live2d_import import author as a, cubism, geometry, tracking

model, idle_path, wave_path, dest = map(Path, sys.argv[1:])
dest.mkdir(parents=True)
refs = json.loads(model.read_text(encoding='utf-8-sig'))['FileReferences']
cubism.live2d.enableLog(False)
cubism.live2d.init()
core = cubism.Core(model.parent / refs['Moc'])
tiles = geometry.make_tiles(core, [model.parent / t for t in refs['Textures']])
sheets = geometry.atlas(tiles, dest)
rig = tracking.measure(core, tiles)
warnings = set()
idle = a.MotionBank(core, tiles, warnings)
actions = a.MotionBank(core, tiles, warnings)
with tempfile.TemporaryDirectory(dir=dest) as tmp:
    _, idle_length = idle.append(cubism.blocks(core, model, idle_path, Path(tmp), warnings))
    start, length = actions.append(cubism.blocks(core, model, wave_path, Path(tmp), warnings))

# choice 决定显示哪个部件。phase 循环推进待机，perform 只推进本次反应。
selector = a.layer(-1, 'select', [
    a.key(0, src='takes', icon='idle', opa=255),
    a.key(1, src='takes', icon='actions', opa=255),
], 'choice', 1)
wave = a.timeline('wave', 'perform', length, start)
wave.update(diff=0, loop_begin=-1, loop_end=-1)
a.save(dest / 'model.nkm', core.canvas, sheets, a.part('base', [selector], idle_length),
       rig=rig, recorded_lips=any(a.recorded_lips(p) for p in (idle_path, wave_path)),
       extra_parts=[idle.finish('idle'), actions.finish('actions', 'perform')],
       timelines=[a.timeline('play', 'phase', idle_length), wave],
       extra_variables={'choice': 1, 'perform': actions.end - 1})

def switch(label, choice):
    return dict(main_timeline=label, difference_slots=['', '', '', 'play', '', ''],
                variables=[dict(label='choice', target=choice, author_frames=0, easing=0)])

doc = a.session(model.name.removesuffix('.model3.json'), rig.eye)
session = doc['session']
session['interaction']['regions'].append(dict(name='face', center=[0, rig.eye or 0], radius=[100, 100]))
session['reactions'].append(dict(label='wave', zones=['face'], action=switch('wave', 1),
                                 recovery=switch('', 0), beats=[], audio_path='',
                                 duration_ticks=2 * length, recovery_ticks=12))
(dest / 'session.nks.json').write_text(json.dumps(doc, indent=2) + '\n', encoding='utf-8')
print(sorted(warnings))
PY
```

## 检查命中和恢复

```bash
"$player" --model "$bundle/model.nkm" --session "$bundle/session.nks.json" \
    --mute --fit --no-save --show-touch-regions
```

示例只有一个区域，脸部显示为红色。短按并松开，检查动作只播一次、结束后回到待机、再次点击可重新触发。按住 300 ms 会进入拖拽。若点击无效，先用以下命令绕过命中检测，检查反应本身。

```bash
"$player" --model "$bundle/model.nkm" --session "$bundle/session.nks.json" \
    --mute --fit --no-save --reaction wave --steps 20 --capture "$work/reaction.png"
```

- **校正区域**。`center` 和 `radius` 使用模型坐标。示例只用眼线估计 Y，X 和半径是占位值。根据叠加图修改生成的会话，再把量好的值写回组装脚本。区域名可自定义。若有 `HitAreas`，优先保留原始网格和顺序，按下文核对每套服装。
- **增加动作**。在 `finish` 之前为每段反应调用 `actions.append`。用各自返回的 `start`、`length` 创建唯一的时间线和反应。`start` 是组内起点，`length` 是这段动作的采样间隔数，持续时间为 `2 * length` 个 tick。多个动作共享这组基底，不能把其他组已经编码的权重直接拼进来。
- **增加语音**。把 FLAC 放入型号目录的 `audio/`，用相对路径填写 `audio_path`，去掉 `--mute` 验收。若语音更长，同时延长 `duration_ticks` 和主时间线的 `last_time`，让反应覆盖整段语音。示例只要任一动作已录口型，就对整个模型禁用额外的 `face_talk`。需要按音量驱动时应选用未录口型的动作，并先确认模型探测到了嘴部响应。
- **发布**。本例直接写入 `bundle`，失败时可能留有部分文件。验收通过后将整个目录复制为 `assets/characters/hero/interactive/`，与其他型号并列。背景和语音目录见[资产格式](asset-format.md)，反应槽位和验收方法见[接入待机和触摸](model-authoring.md#7-接入待机和触摸)。

## 还原源模型的触摸区域

1. 逐项读取 `HitAreas`。以 `Id` 区分网格，以 `Name` 匹配外部事件。同名事件可能对应左右手两块网格，不能用单值字典按事件名去重。保留源文件的区域顺序作为重叠优先级，缺少网格或动作时单独报告。
2. 在 `core.names` 中按 `Id` 找到下标 `i`。三角形索引取 `core.faces[i].flatten().tolist()`，坐标取 `core.xy[i] * core.scale`。命中网格可能完全透明，不要只扫描裁出的图块。
3. 需要跟随待机时，在 `idle.append` 消费采样块期间提取 `xy[:, core.offsets[i]:core.offsets[i+1]]`。这些坐标已经转换到模型单位。用待机第一个姿态作 `vertices`，其余按 `phase` 的样本序号写[变形键](asset-format.md#交互会话-v2)。分块时累加前面所有样本数。检查简化后的顶点误差和循环边界。
4. 对每条反应，将对应事件的所有网格 ID 写入 `zones`。逐块测试，检查左右手、重叠边缘、缩放和镜像。反应播放和恢复期间不再接受触摸。若源应用另有优先级或命中算法，需要单独对照。
