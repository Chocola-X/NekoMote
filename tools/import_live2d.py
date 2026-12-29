#!/usr/bin/env python3
"""Bake a trusted Cubism model3.json and its motions into native NekoMote assets."""
import argparse
import json
import os
from pathlib import Path
import sys
import tempfile

from asset_resources import publish_directory


def read(path):
    return json.loads(path.read_text(encoding='utf-8-sig'))


def write(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')


def discover(model, directory):
    refs = read(model)['FileReferences']
    folder = model.parent
    if directory:
        if not directory.is_dir():
            raise ValueError(f'{directory}: expected a motion directory')
        paths = sorted(directory.rglob('*.motion3.json'))
        if not paths:
            raise ValueError(f'{directory}: no motion3 files')
    else:
        paths = [folder / item['File'] for group in refs.get('Motions', {}).values()
                 for item in group]
        if not paths:
            paths = sorted(folder.rglob('*.motion3.json'))
    motions = {}
    for path in paths:
        name = path.name.removesuffix('.motion3.json')
        if not path.is_file() or not name:
            raise ValueError(f'{path}: missing or invalid motion')
        if name in motions and motions[name].resolve() != path.resolve():
            raise ValueError(f'duplicate motion name: {name}')
        motions[name] = path
    return refs, motions or {'rest': None}


def select_idle(motions, idle):
    if not idle:
        return next((k for k in motions if k.lower().startswith('idle')), next(iter(motions)))
    if idle not in motions:
        raise ValueError(f'unknown motion: {idle}')
    return idle


def motion_groups(motions, idle, recorded_lips):
    """Keep default playback independent of library size. Bound preview groups
    to one minute of source motion, without splitting a long take's physics."""
    yield [(idle, motions[idle])], recorded_lips(motions[idle])
    grouped = {False: [], True: []}
    for label, path in motions.items():
        if label != idle:
            grouped[recorded_lips(path)].append((label, path))
    for lips, items in grouped.items():
        group, duration = [], 0
        for label, path in items:
            seconds = read(path)['Meta']['Duration']
            if group and (duration + seconds > 60 or len(group) >= 16):
                yield group, lips
                group, duration = [], 0
            group.append((label, path))
            duration += seconds
        if group:
            yield group, lips


def convert(args, output, scratch):
    from live2d_import import cubism, geometry, author, tracking

    refs, motions = discover(args.model, args.motions)
    idle = select_idle(motions, args.idle)
    folder = args.model.parent
    cubism.live2d.enableLog(False)
    cubism.live2d.init()
    resources = [refs['Moc'], *refs['Textures']]
    if 'Physics' in refs:
        resources.append(refs['Physics'])
    for resource in resources:
        if not (folder / resource).is_file():
            raise FileNotFoundError(folder / resource)
    core = cubism.Core(folder / refs['Moc'])
    if any(t < 0 or t >= len(refs['Textures']) for t in core.textures):
        raise ValueError('model references a missing texture index')
    tiles = geometry.make_tiles(core, [folder / p for p in refs['Textures']])
    sheets = geometry.atlas(tiles, output)
    name = args.model.name.removesuffix('.model3.json')
    rig = tracking.measure(core, tiles)
    report = dict(model=name, idle=idle, tracking=sorted(rig.channels), sample_hz=30,
                  parameters=len(core.parameters), drawables=core.count, motions={})
    warnings = {key + ': not baked' for key in ('Pose', 'Expressions') if refs.get(key)}
    report['banks'] = {}

    def publish(bank, clips, lips):
        filename = 'model.nkm' if not report['banks'] else f"bank{len(report['banks']):03d}.nkm"
        timelines = []
        for label, start, length in clips:
            clip = 'play' if label == idle else f"take{len(report['motions']):03d}"
            session = 'session.nks.json' if label == idle else clip + '.nks.json'
            timelines.append(author.timeline(clip, 'phase', length, start))
            write(output / session, author.session(name, rig.eye, clip))
            report['motions'][label] = dict(file=filename, session=session, timeline=clip,
                                            ticks=length*2)
        report['banks'][filename] = author.save(output / filename, core.canvas, sheets,
                                                bank.finish(), rig=rig, recorded_lips=lips,
                                                timelines=timelines)

    def samples(path):
        return cubism.blocks(core, args.model, path, scratch, warnings)

    for group, lips in motion_groups(motions, idle, author.recorded_lips):
        bank = author.MotionBank(core, tiles, warnings)
        clips = []
        for label, path in group:
            number = len(report['motions']) + len(clips) + 1
            print(f'[{number}/{len(motions)}] {label}', flush=True)
            try:
                start, length = bank.append(samples(path))
            except geometry.RankLimit:
                if not clips:
                    raise
                # Only resample this take. Its physics must start from rest.
                publish(bank, clips, lips)
                bank = author.MotionBank(core, tiles, warnings)
                clips = []
                start, length = bank.append(samples(path))
            clips.append((label, start, length))
        publish(bank, clips, lips)
        del bank
    report['approximations'] = sorted(warnings)
    write(output / 'motions.json', report)
    for warning in sorted(warnings):
        print('warning:', warning, file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('model', type=Path, help='input .model3.json')
    parser.add_argument('output', type=Path, help='new output directory')
    parser.add_argument('--motions', type=Path, help='override model motion list with this directory')
    parser.add_argument('--idle', help='default motion basename without .motion3.json')
    args = parser.parse_args()
    if os.path.lexists(args.output):
        parser.error(f'{args.output}: output already exists')
    try:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=args.output.parent, prefix='.cubism-') as workspace:
            scratch = Path(workspace)
            staging = scratch / 'bundle'
            staging.mkdir()
            convert(args, staging, scratch)
            publish_directory(staging, args.output)
    except ImportError as exc:
        parser.error(f'{exc}. See docs/live2d-import.md for the optional offline dependencies')
    except (OSError, ValueError, KeyError, TypeError, AttributeError, RuntimeError) as exc:
        parser.error(f'{args.model}: {exc}')
    print(f'Created {args.output} (see motions.json)')


if __name__ == '__main__':
    main()
