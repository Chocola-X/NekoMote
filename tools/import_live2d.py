#!/usr/bin/env python3
"""Bake a trusted Cubism model3.json and its motions into native NekoMote assets."""
import argparse
import json
import os
from pathlib import Path
import sys
import tempfile

from asset_resources import publish_directory
from live2d_import.motion import constant_curve, recorded_lips


def read(path):
    return json.loads(path.read_text(encoding='utf-8-sig'))


def write(path, value):
    session = path.name.endswith('.nks.json')
    data = json.dumps(value, ensure_ascii=False, allow_nan=False,
                      **({'separators': (',', ':')} if session else {'indent': 2})) + '\n'
    if session and len(data.encode()) > 4 * 1024 * 1024:
        raise ValueError(f'{path.name}: session exceeds 4 MiB, reduce hit meshes or reactions')
    path.write_text(data, encoding='utf-8')


def discover(model, directory):
    document = read(model)
    refs = document['FileReferences']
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
    return document, motions or {'rest': None}


def select_idle(motions, idle):
    if not idle:
        return next((k for k in motions if k.lower().startswith('idle')), next(iter(motions)))
    if idle not in motions:
        raise ValueError(f'unknown motion: {idle}')
    return idle


def motion_groups(motions, idle, *, preview):
    """Keep idle independent. Bound groups without splitting a take's physics."""
    path = motions[idle]
    yield [(idle, path)], recorded_lips(read(path)['Curves']) if path else False
    grouped = {False: [], True: []}
    for label, path in motions.items():
        if label == idle:
            continue
        doc = read(path)
        curves = doc['Curves']
        # A preview loads one bank per session. Sharing mutually exclusive
        # limbs makes every preview evaluate the union of the deformation axes.
        separate = preview and any(c['Target'] == 'PartOpacity' and
                                   constant_curve(c['Segments']) != 1 for c in curves)
        grouped[recorded_lips(curves)].append((label, path, doc['Meta']['Duration'], separate))
    for lips, items in grouped.items():
        group, duration = [], 0
        for label, path, seconds, separate in items:
            if group and (separate or duration + seconds > 60 or len(group) >= 16):
                yield group, lips
                group, duration = [], 0
            if separate:
                yield [(label, path)], lips
            else:
                group.append((label, path))
                duration += seconds
        if group:
            yield group, lips


def convert(args, output, scratch):
    from live2d_import import cubism, geometry, author, tracking, interactions

    model, motions = discover(args.model, args.motions)
    refs = model['FileReferences']
    config = read(args.interactions) if args.interactions else {}
    if not isinstance(config, dict):
        raise ValueError('interactions must be an object')
    if 'idle' in config and (not isinstance(config['idle'], str) or not config['idle']):
        raise ValueError('interactions/idle: expected motion name')
    idle = select_idle(motions, args.idle or config.get('idle'))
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
    warnings = {key + ': not baked' for key in ('Pose', 'Expressions') if refs.get(key)}
    areas = interactions.hit_areas(model, core, warnings)
    bindings = []
    ellipses = interactions.ellipses(config, areas)
    if args.interactions:
        targets = {**areas, **{e['name']: [] for e in ellipses}}
        bindings = interactions.reactions(config, args.interactions.parent, targets, motions, idle)
        selected = {r.motion for r in bindings} | {idle}
        motions = {name: path for name, path in motions.items() if name in selected}
    tiles, oversized = geometry.make_tiles(core, [folder / p for p in refs['Textures']])
    sheets = geometry.atlas(tiles, output)
    seams = geometry.seams(core, tiles)
    rig = tracking.measure(core, tiles, seams)
    name = args.model.name.removesuffix('.model3.json')
    report = dict(model=name, idle=idle, tracking=sorted(rig.channels), sample_hz=30,
                  parameters=len(core.parameters), drawables=core.count, motions={}, banks={},
                  hit_areas=areas, stitched_drawables=len(seams))
    if not args.motions:
        report['groups'] = {group: [Path(item['File']).name.removesuffix('.motion3.json')
                                    for item in items]
                            for group, items in refs.get('Motions', {}).items()}
    bound = {z for binding in bindings for z in binding.zones}
    touch = interactions.TouchTracks(core, [z for z in areas if not bindings or z in bound])
    parts, takes, lip_parts = [], {}, set()

    def publish(bank, clips, lips):
        if bindings:
            index = len(parts)
            part_name = f'actions{index}' if index else 'idle'
            parts.append(bank.finish(part_name, 'perform' if index else 'phase'))
            if lips:
                lip_parts.add(part_name)
            for label, start, length in clips:
                takes[label] = index, start, length
                report['motions'][label] = dict(part=part_name, start=start, ticks=length*2)
            return
        filename = 'model.nkm' if not report['banks'] else f"bank{len(report['banks']):03d}.nkm"
        timelines = []
        for label, start, length in clips:
            clip = 'play' if label == idle else f"take{len(report['motions']):03d}"
            session = 'session.nks.json' if label == idle else clip + '.nks.json'
            timelines.append(author.timeline(clip, 'phase', length, start))
            doc = author.session(name, rig.eye, clip)
            if label == idle:
                doc['session']['interaction']['regions'] = touch.regions()
            write(output / session, doc)
            report['motions'][label] = dict(file=filename, session=session, timeline=clip,
                                            ticks=length*2)
        report['banks'][filename] = author.save(output / filename, core.canvas, sheets,
                                                bank.finish(), rig=rig, recorded_lips=lips,
                                                timelines=timelines)

    actor_path = cubism.actor_model(args.model, model, scratch)

    def append(bank, label, path):
        def sample():
            return cubism.blocks(core, actor_path, path, scratch, warnings, idle=label == idle)

        # Replaying a take for a mesh refit must not duplicate its hit tracks.
        blocks = touch.capture(sample()) if label == idle else sample()
        return bank.append(blocks, replay=sample)

    number = 0
    for group, lips in motion_groups(motions, idle, preview=not bindings):
        bank = author.MotionBank(core, tiles, warnings, seams, oversized=oversized)
        clips = []
        for label, path in group:
            number += 1
            print(f'[{number}/{len(motions)}] {label}', flush=True)
            try:
                start, length = append(bank, label, path)
            except geometry.RankLimit:
                if not clips:
                    raise
                # Only resample this take. Its physics must start from rest.
                publish(bank, clips, lips)
                bank = author.MotionBank(core, tiles, warnings, seams, oversized=oversized)
                clips = []
                start, length = append(bank, label, path)
            clips.append((label, start, length))
        publish(bank, clips, lips)
        del bank
    if bindings:
        doc = author.session(name, rig.eye)
        rules = doc['session']
        rules['interaction']['regions'] = touch.regions() + [e for e in ellipses if e['name'] in bound]
        base, variables, timelines = interactions.assemble(output, rules, parts, takes, bindings)
        report['banks']['model.nkm'] = author.save(
            output / 'model.nkm', core.canvas, sheets, base, rig=rig, extra_parts=parts,
            timelines=timelines, extra_variables=variables, lip_parts=lip_parts,
            recorded_lips=len(lip_parts) == len(parts))
        write(output / 'session.nks.json', doc)
        report['reactions'] = {r.label: r.motion for r in bindings}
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
    parser.add_argument('--interactions', type=Path, help='bind HitAreas to motions and audio in one model')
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
