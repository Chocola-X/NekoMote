"""Compile sampled meshes to native schema 6 layers, stencils and timelines."""
import json

import msgpack
import numpy as np

from model_container import write_payload
from .geometry import simplify
from .tracking import GAZE, Tracking


def field(value=None):
    return {'state': 0} if value is None else {'state': 2, 'value': value}


def key(time, **values):
    fields = 'angle bm color coord flip icon mask mesh motion opa ox oy src zx zy'
    content = {k: field(values.get(k)) for k in fields.split()}
    return dict(time=int(time), type=3, content=field(content))


def layer(index, label, frames, variable='', end=0, division=0):
    bindings = []
    if variable:
        bindings.append(dict(id=variable, range_begin=0, range_end=end, enabled=True,
                             division=end, discretization=0))
    return dict(label=label, original_index=index, type=0, coordinate=0, export_self=0,
                ground_correction=0, inherit_mask=0x20007fc, join_target=1, mesh_combine=0,
                mesh_division=division, mesh_sync_child_mask=0, mesh_transform=int(division > 0),
                motion_independent_layer_inherit=0, obj_tri_priority=2, transform_order=[0, 3, 2, 1],
                parameter=bindings, parameterize=field(0 if variable else None),
                frame_list=frames, shape=field(), stencil_type=0,
                stencil_composite_mask_layers=[], children=[])


def part(name, layers, length):
    return dict(group='takes', name=name, type=0, parameter=[], parameterize=field(),
                last_time=length+1, loop_time=-1, priority=[], layers=layers,
                layer_index_map={v['label']: i for i, v in enumerate(layers)})


def compile_take(core, tiles, samples, warnings):
    xy, opacity, order = samples
    length = len(xy) - 1
    used = {i for i in tiles if opacity[:, i].max() > 0}
    if not used:
        raise ValueError('no visible textured meshes in this take')
    sources = {int(j) for i in used for j in core.masks[i].flat if not core.flags[i] & 8}
    if not sources.issubset(tiles):
        raise ValueError(f'missing mask geometry: {sources.difference(tiles)}')
    layers = []
    for i in sorted(used | sources):
        tile = tiles[i]
        w, h = tile.image.size
        points = xy[:, core.offsets[i]:core.offsets[i+1]]
        controls = tile.projection @ points
        if not np.isfinite(controls).all():
            raise ValueError(f'{core.names[i]}: invalid patch')
        # Preserve draw order changes and approximately one alpha level at small scales.
        channels = np.column_stack([controls.reshape(len(xy), 32), opacity[:, i]*120,
                                    order[:, i]*3]).astype('f')
        keep = simplify(channels, 0.36 if max(w, h) < 90 else 0.86)
        frames = []
        for t in keep:
            patch = (controls[t] / tile.image.size).ravel().tolist()
            frames.append(key(t, src=tile.sheet, icon=f'mesh{i}', coord=[0, 0, int(order[t, i])],
                              opa=round(float(opacity[t, i])*255), bm=19 if core.flags[i] & 2 else 0,
                              mesh=dict(bp=field(patch), cc=field())))
        division = max(8, min(32, (w+h)//22 + 6))
        node = layer(i, f'mesh{i}', frames, 'phase', length, division)
        if core.flags[i] & 1:
            warnings.add(f'{core.names[i]}: additive highlight approximated with white coverage')
        if len(core.masks[i]):
            if core.flags[i] & 8:
                warnings.add(f'{core.names[i]}: inverted mask omitted')
            elif i in sources:
                raise ValueError(f'{core.names[i]}: nested mask source unsupported')
            else:
                mask = layer(core.count+i, f'clip{i}', [key(0, opa=255)])
                mask.update(type=12, stencil_type=5, children=[node],
                            stencil_composite_mask_layers=[f'mesh{j}' for j in core.masks[i].flat])
                node = mask
        layers.append(node)
    return part('base', layers, length)


def timeline(label, phase, length):
    # Reset the cursor on every loop. Runtime transition duration is next - time - 1.
    ticks = length * 2
    keys = [dict(time=t, type=2, value=field(value), easing=field(0.0))
            for t, value in [(0, 0), (1, length)]]
    keys.append(dict(time=ticks+2, type=0, value=field(), easing=field()))
    return dict(label=label, diff=1, last_time=ticks+2, loop_begin=0, loop_end=ticks,
                tracks=[dict(label=phase, keys=keys)])


def recorded_lips(path):
    """Keep recorded mouth animation independent of device audio."""
    if not path:
        return False
    for curve in json.loads(path.read_text(encoding='utf-8-sig'))['Curves']:
        if curve['Id'] == 'LipSync':
            return True
        if curve['Id'] == 'ParamMouthOpenY':
            segments = curve['Segments']
            i = 2
            while i < len(segments):
                end = i + (7 if segments[i] == 1 else 3)
                if end > len(segments):
                    raise ValueError(f'{path}: truncated mouth segment')
                if any(v != segments[1] for v in segments[i+2:end:2]):
                    return True
                i = end
    return False


def bind_tracking(take, rig, recorded_lips):
    """Wrap each drawable inside its own mask scope. Leave mask source labels intact."""
    serial = 0
    for index, root in enumerate(take['layers']):
        sprite = root['children'][0] if root['type'] == 12 else root
        if not sprite['mesh_transform']:
            continue
        node = sprite
        for channel, response in rig.offsets.get(sprite['original_index'], {}).items():
            mouth = channel == 'face_talk'
            if mouth and recorded_lips:
                continue
            keys = []
            for sign in ([0, 1] if mouth else [-1, 0, 1]):
                x, y, angle = response.get(sign, (0, 0, 0))
                keys.append(key(sign*5 if mouth else (sign+1)*30,
                                coord=[x, y, 0], angle=angle, opa=255))
            serial += 1
            wrapper = layer(serial, f'offset{serial}', keys, channel, 5 if mouth else 60)
            if not mouth:
                wrapper['parameter'][0].update(range_begin=-30, range_end=30)
            wrapper.update(type=2, children=[node])
            node = wrapper
        if root['type'] == 12:
            root['children'] = [node]
        else:
            take['layers'][index] = node
    take['layer_index_map'] = {n['label']: i for i, n in enumerate(take['layers'])}


def hair_spring():
    binding = dict(enabled=True, label='hair', preset='', source_path='hair', anchor='hairPin',
                   variable_x='hairX', variable_y='hairY', unsupported_fields=[])
    return dict(binding=binding, stiffness=0.012, gravity=0, friction=0.116, position=[0, 0, 0],
                velocity=[0, 0, 0], previous_anchor=[0, 0, 0], axis_scale=[1, 1], vertical_offset=0)


def save(path, canvas, sheets, base, *, rig=None, recorded_lips=False,
         extra_parts=(), extra_clips=(), extra_variables=None):
    rig = rig or Tracking()
    length = base['last_time'] - 1
    variables = {'phase': length, **(extra_variables or {})}
    clips = [timeline('play', 'phase', length), *extra_clips]
    parts = [base, *extra_parts]
    springs = []
    if rig.eye is not None:
        variables.update({name: 30 for name, _ in GAZE.values()})
    if 'face_talk' in rig.channels and not recorded_lips:
        variables['face_talk'] = 5
    if 'hairX' in rig.channels:
        variables.update(hairX=30, hairY=30)
        springs.append(hair_spring())
    for take in parts:
        bind_tracking(take, rig, recorded_lips)
    if springs:
        anchor = layer(len(base['layers']), 'hairPin', [key(0, opa=255)])
        anchor.update(type=1, export_self=1)
        base['layer_index_map']['hairPin'] = len(base['layers'])
        base['layers'].append(anchor)

    def flatten(nodes):
        for node in nodes:
            yield node
            yield from flatten(node['children'])

    nodes = [node for p in parts for node in flatten(p['layers'])]
    for index, node in enumerate(nodes):
        node['original_index'] = index
    controls = [dict(kind=0, variable=v, enabled=True, talk_variable='', options=[], edges=[],
                     junctions=[], begin_frame=0, end_frame=0, blink_enabled=False,
                     blink_frames=0, blink_interval_min=0, blink_interval_max=0) for v in variables]
    model = dict(author_scale=field(1), base_group='takes', base_motion='base', parts=parts,
                 parts_order=[], textures=sheets[0], icons=sheets[1], total_layers=len(nodes),
                 total_frames=sum(len(n['frame_list']) for n in nodes),
                 bp_nonnull=sum(f['content'].get('value', {}).get('mesh', {}).get('value', {})
                                .get('bp', {}).get('state') == 2
                                for n in nodes for f in n['frame_list']),
                 cc_nonnull=0, spec='ems', version=3.03, mirror=False, mirrored_parameters=[],
                 screen_width=canvas[0], screen_height=canvas[1], screen_origin_x=0, screen_origin_y=0,
                 instant_variables=[], chain_controls=[], spring_controls=springs, timelines=clips,
                 paired_clamps=[], variables=[dict(label=v, frames=[[-30, 'min'], [0, 'rest'], [30, 'max']]
                                              if v in rig.channels and v != 'face_talk'
                                              else [[0, 'start'], [end, 'end']])
                                              for v, end in variables.items()],
                 variable_controls=controls)
    data = msgpack.packb(dict(schema=6, model=model), use_single_float=True)
    write_payload(path, data, compression=2)


def session(name, eye):
    regions = dict(head=None, eye=None, face=None, bust=None, pant=None)
    return dict(schema='nekomote.session', version=1,
                session=dict(model=name, interaction=dict(eye=eye, regions=regions),
                             idle_timeline='play', talk_max=5, reactions=[]))
