"""Compile sampled meshes to native schema 6 layers, stencils and timelines."""
import msgpack
import numpy as np

from model_container import write_payload
from .geometry import RankLimit, ShapeBasis, mesh_streams
from .tracking import GAZE, Tracking


_MORPH_LAYER = 100  # model::kMorphLayer
_INVERSE_STENCIL = 100  # model::kInverseStencil
_INVERTED_MASK = 8  # Cubism drawable constant flag


def field(value=None):
    return {'state': 0} if value is None else {'state': 2, 'value': value}


def key(time, **values):
    fields = 'angle bm color coord flip icon mask mesh motion opa ox oy src zx zy'
    content = {k: field(values.get(k)) for k in fields.split()}
    return dict(time=int(time), type=3, content=field(content))


def layer(index, label, frames, variable='', end=0):
    bindings = []
    if variable:
        bindings.append(dict(id=variable, range_begin=0, range_end=end, enabled=True,
                             division=end, discretization=0))
    return dict(label=label, original_index=index, type=0, coordinate=0, export_self=0,
                ground_correction=0, inherit_mask=0x20007fc, join_target=1, mesh_combine=0,
                mesh_division=0, mesh_sync_child_mask=0, mesh_transform=0,
                motion_independent_layer_inherit=0, obj_tri_priority=2, transform_order=[0, 3, 2, 1],
                parameter=bindings, parameterize=field(0 if variable else None),
                frame_list=frames, shape=field(), stencil_type=0,
                stencil_composite_mask_layers=[], children=[])


def part(name, layers, length):
    return dict(group='takes', name=name, type=0, parameter=[], parameterize=field(),
                last_time=length+1, loop_time=-1, priority=[], layers=layers,
                layer_index_map={v['label']: i for i, v in enumerate(layers)})


class MotionBank:
    """One parameter domain for many takes. Clips reference disjoint ranges.

    append() consumes a stream of fixed-rate blocks, retaining shape coefficients
    and coverage/order changes. Its result is the clip start and duration in
    sample units. Only the caller knows which actions will be triggered together.
    """

    def __init__(self, core, tiles, warnings, seams=None, *, oversized=()):
        self.oversized = oversized
        self.seams = seams or {}
        self.core, self.tiles, self.warnings = core, tiles, warnings
        # An empty ArtMesh contributes no coverage to a Cubism mask union.
        # An empty union hides ordinary targets and leaves inverse targets intact.
        self.masks = {i: tuple(int(j) for j in core.masks[i].flat if len(core.faces[j]))
                      for i in tiles if len(core.masks[i])}
        self.empty_masks = [i for i, mask in self.masks.items()
                            if not mask and not core.flags[i] & _INVERTED_MASK]
        self.shapes = {}
        self.states = {}
        self.end = 0
        self._refitted = False

    def _points(self, i, xy):
        if i in self.seams:
            return self.seams[i].sample(xy, self.core.offsets)
        return xy[:, self.core.offsets[i]:self.core.offsets[i+1]]

    def append(self, blocks, *, replay=None):
        if self._refitted:
            raise RankLimit('keep the full-rank refit in its own bank')
        overflow = set()
        start = self.end
        for xy, opacity, order in blocks:
            if not len(xy) or self.end + len(xy) > 1 << 24:
                raise ValueError('invalid motion bank length')
            # Oversized export layers can stay out of the atlas only while
            # hidden in every take and unused by any visible mask.
            for i in self.oversized:
                if opacity[:, i].max() > 0:
                    raise ValueError(f'{self.core.names[i]} exceeds atlas page size')
            alpha = np.rint(opacity.astype(float)*255).astype(int)
            if self.empty_masks:
                alpha[:, self.empty_masks] = 0
            used = {i for i in self.tiles if alpha[:, i].max() > 0}
            sources = {j for i in used for j in self.masks.get(i, ())}
            if not sources.issubset(self.tiles):
                raise ValueError(f'missing mask geometry: {sources.difference(self.tiles)}')
            active = used | sources
            for i in list(active):
                if i in self.seams:
                    active.update(self.seams[i].members)
            for i in active:
                seam = self.seams.get(i)
                if i in overflow or (seam and i != seam.members[0]):
                    continue
                tile = self.tiles[i]
                if i not in self.shapes:
                    self.shapes[i] = ShapeBasis(tile.image.size)
                try:
                    self.shapes[i].append(self.end, self._points(i, xy))
                except ValueError as exc:
                    sample = self.end
                    if isinstance(exc, RankLimit):
                        if not start and replay is not None:
                            overflow.add(i)
                            continue
                        self._truncate(start)
                    raise type(exc)(f'{self.core.names[i]} at {sample}: {exc}') from exc
            for i in active:
                # Animate coverage and depth independently of shape. Retain
                # both sides of every change so short occlusions survive.
                a, z = alpha[:, i], order[:, i]
                changes = np.flatnonzero((a[1:] != a[:-1]) | (z[1:] != z[:-1]))
                times = np.unique(np.r_[0, changes, changes+1, len(a)-1])
                states = self.states.setdefault(i, [])
                for t in times:
                    states.append((int(self.end+t), int(a[t]), int(z[t])))
            for i in self.states.keys() - active:
                states = self.states[i]
                if states[-1][1]:
                    states.append((self.end, 0, states[-1][2]))
                if len(xy) > 1 or states[-1][0] < self.end:
                    states.append((self.end + len(xy) - 1, 0, states[-1][2]))
            self.end += len(xy)
        if self.end - start < 2:
            raise ValueError('motion must contain at least two samples')
        if overflow:
            self._refit(overflow, replay())
            self._refitted = True
        return start, self.end - start - 1

    def _refit(self, overflow, blocks):
        """Replay only a single failed take. Retain samples of overflowing meshes only."""
        rows = {}
        remaining = 16 << 20
        for i in sorted(overflow):
            width = self.shapes[i].origin.size
            remaining -= self.end * width * 4
            if remaining < 0 or min(self.end, width) > 1024:
                raise RankLimit(f'{self.core.names[i]}: shape refit exceeds workspace')
            rows[i] = np.empty((self.end, width), dtype='f')
        start = 0
        for xy, _, _ in blocks:
            for i, target in rows.items():
                points = self._points(i, xy)
                target[start:start+len(xy)] = points.reshape(len(xy), -1)
            start += len(xy)
        if start != self.end:
            raise ValueError('sample count changed during refit')
        for i, values in rows.items():
            try:
                self.shapes[i].refit(values)
            except RankLimit as exc:
                raise RankLimit(f'{self.core.names[i]}: {exc}') from exc

    def _truncate(self, start):
        # Blocks never straddle takes. Keep the completed prefix in place.
        for i in list(self.shapes):
            shape = self.shapes[i]
            shape.truncate(start)
            if not shape.keys:
                del self.shapes[i]
        for i in list(self.states):
            states = self.states[i]
            while states and states[-1][0] >= start:
                states.pop()
            if not states:
                del self.states[i]
        self.end = start

    def finish(self, name='base', variable='phase'):
        if not self.shapes:
            raise ValueError('no visible textured meshes in this motion bank')
        layers = []
        core = self.core
        length = self.end - 1
        joined = {}
        for i in sorted(self.states):
            tile = self.tiles[i]
            # Repeated holds across blocks and clips only need their two ends.
            # Collinear alpha ramps can be interpolated exactly by the player.
            states = []
            for sample in self.states[i]:
                t, a, z = sample
                if len(states) >= 2:
                    x, y, u = states[-2]
                    b, c, v = states[-1]
                    if u == v == z and (c-y)*(t-b) == (a-c)*(b-x):
                        states.pop()
                states.append(sample)
            if len(states) > 1 and states[-1][1:] == states[-2][1:]:
                states.pop()
            frames = [key(t, src=tile.sheet, icon=f'mesh{i}', coord=[0, 0, z], opa=a,
                          bm=19 if core.flags[i] & 2 else 0) for t, a, z in states]
            node = layer(i, f'mesh{i}', frames, variable, length)
            seam = self.seams.get(i)
            if seam:
                leader = seam.members[0]
                if leader not in joined:
                    joined[leader] = self.shapes[leader].encode_shape()
                morph = mesh_streams(joined[leader], tile.uv, core.faces[i], seam.ranges[i])
            else:
                morph = self.shapes[i].encode(tile.uv, core.faces[i])
            node.update(type=_MORPH_LAYER, morph=morph)
            if core.flags[i] & 1:
                self.warnings.add(f'{core.names[i]}: additive highlight approximated with white coverage')
            sources = self.masks.get(i)
            if sources and any(a for _, a, _ in states):
                stencil = _INVERSE_STENCIL if core.flags[i] & _INVERTED_MASK else 5
                mask = layer(core.count+i, f'clip{i}', [key(0, opa=255)])
                mask.update(type=12, stencil_type=stencil, children=[node],
                            stencil_composite_mask_layers=[f'mesh{j}' for j in sources])
                node = mask
            layers.append(node)
        return part(name, layers, length)


def timeline(label, phase, length, start=0):
    # Reset the cursor on every loop. Runtime transition duration is next - time - 1.
    ticks = length * 2
    keys = [dict(time=t, type=2, value=field(value), easing=field(0.0))
            for t, value in [(0, start), (1, start + length)]]
    keys.append(dict(time=ticks+2, type=0, value=field(), easing=field()))
    return dict(label=label, diff=1, last_time=ticks+2, loop_begin=0, loop_end=ticks,
                tracks=[dict(label=phase, keys=keys)])


def same_transform(first, second):
    """Compare to the shared parent, so rounding error cannot accumulate down a run."""
    if first.keys() != second.keys():
        return False
    for sign, (x, y, angle) in first.items():
        u, v, rotation = second[sign]
        # Model pixels and degrees at both ends of the tracking range.
        if max(abs(x-u), abs(y-v)) > .02 or abs(angle-rotation) > .0002:
            return False
    return True


def bind_tracking(take, rig, recorded_lips):
    """Wrap each drawable inside its own mask scope. Leave mask source labels intact."""
    serial = 0
    layers = []
    previous = []
    for root in take['layers']:
        sprite = root['children'][0] if root['type'] == 12 else root
        if 'morph' not in sprite:
            layers.append(root)
            previous = []
            continue
        # Adjacent meshes often have the same body/head parent in the source.
        # Reuse only a common outer chain, never changing order or mask scope.
        bucket = layers
        if root['type'] == 12:
            layers.append(root)
            root['children'] = []
            bucket = root['children']
            previous = []
        chain = []
        index = sprite['original_index']
        offsets = rig.offsets.get(index, {})
        for channel, response in reversed(offsets.items()):
            mouth = channel == 'face_talk'
            if mouth and recorded_lips:
                continue
            depth = len(chain)
            if depth < len(previous):
                name, ref, parent = previous[depth]
                # A near match with an unrelated neighbor would reopen a seam
                # when the other half is under a different parent or mask.
                if name == channel and (ref == response if index in rig.stitched
                                        else same_transform(ref, response)):
                    chain.append(previous[depth])
                    bucket = parent['children']
                    continue
                previous = []
            keys = []
            for sign in ([0, 1] if mouth else [-1, 0, 1]):
                x, y, angle = response.get(sign, (0, 0, 0))
                keys.append(key(sign*5 if mouth else (sign+1)*30,
                                coord=[x, y, 0], angle=angle, opa=255))
            serial += 1
            wrapper = layer(serial, f'offset{serial}', keys, channel, 5 if mouth else 60)
            if not mouth:
                wrapper['parameter'][0].update(range_begin=-30, range_end=30)
            wrapper['type'] = 2
            bucket.append(wrapper)
            bucket = wrapper['children']
            chain.append((channel, response, wrapper))
        bucket.append(sprite)
        previous = chain if root['type'] != 12 else []
    take['layers'] = layers
    take['layer_index_map'] = {n['label']: i for i, n in enumerate(take['layers'])}


def hair_spring():
    binding = dict(enabled=True, label='hair', preset='', source_path='hair', anchor='hairPin',
                   variable_x='hairX', variable_y='hairY', unsupported_fields=[])
    return dict(binding=binding, stiffness=0.012, gravity=0, friction=0.116, position=[0, 0, 0],
                velocity=[0, 0, 0], previous_anchor=[0, 0, 0], axis_scale=[1, 1], vertical_offset=0)


def save(path, canvas, sheets, base, *, rig=None, recorded_lips=False,
         extra_parts=(), timelines=None, extra_variables=None, lip_parts=()):
    rig = rig or Tracking()
    length = base['last_time'] - 1
    variables = {'phase': length, **(extra_variables or {})}
    clips = timelines if timelines is not None else [timeline('play', 'phase', length)]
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
        bind_tracking(take, rig, recorded_lips or take['name'] in lip_parts)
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
                 bp_nonnull=0, cc_nonnull=0, spec='ems', version=3.03, mirror=False, mirrored_parameters=[],
                 screen_width=canvas[0], screen_height=canvas[1], screen_origin_x=0, screen_origin_y=0,
                 instant_variables=[], chain_controls=[], spring_controls=springs, timelines=clips,
                 paired_clamps=[], variables=[dict(label=v, frames=[[-30, 'min'], [0, 'rest'], [30, 'max']]
                                              if v in rig.channels and v != 'face_talk'
                                              else [[0, 'start'], [end, 'end']])
                                              for v, end in variables.items()],
                 variable_controls=controls)
    data = msgpack.packb(dict(schema=6, model=model), use_single_float=True)
    write_payload(path, data, compression=2)
    meshes = [n['morph'] for n in nodes if 'morph' in n]
    return dict(layers=model['total_layers'], frames=model['total_frames'],
                shapes=sum(m['rank'] for m in meshes),
                mesh_keys=sum(len(m['times'])//4 for m in meshes),
                weights=sum(len(m['times'])//4 * m['rank'] for m in meshes), bytes=path.stat().st_size)


def session(name, eye, clip='play'):
    return dict(schema='nekomote.session', version=2,
                session=dict(model=name, interaction=dict(eye=eye, regions=[]),
                             idle_timeline=clip, talk_max=5, reactions=[]))
