"""Offline sampling only. The native player never loads Cubism or the Python binding."""
import ctypes as ct
import json
import os

import live2d
import numpy as np

from .motion import normalize, opacity_samples, sdk_json

Int, Float, Ptr = ct.c_int, ct.c_float, ct.c_void_p
pointer = ct.POINTER


def aligned(size):
    storage = ct.create_string_buffer(size + 63)
    return storage, Ptr((ct.addressof(storage) + 63) & ~63)


class Core:
    """Own both aligned allocations for the lifetime of the borrowed NumPy views."""

    def __init__(self, path):
        # Model exposes motion/physics, but not UVs, masks or render order. Use the
        # same wheel's public Cubism Core C API on a second, synchronized instance.
        from live2d import _live2d
        self.lib = ct.CDLL(_live2d.__file__)
        data = path.read_bytes()
        if not data.startswith(b'MOC3') or not 64 <= len(data) <= 128 * 1024**2:
            raise ValueError(f'{path}: expected an unencrypted MOC3')
        self.moc_storage, moc = aligned(len(data))
        ct.memmove(moc, data, len(data))
        if not self.call('HasMocConsistency', Int, moc, len(data)):
            raise ValueError(f'{path}: Cubism consistency check failed')
        if not self.call('ReviveMocInPlace', Ptr, moc, len(data)):
            raise ValueError(f'{path}: unsupported MOC3')
        size = self.call('GetSizeofModel', ct.c_uint, moc)
        self.storage, self.model = aligned(size)
        if not self.call('InitializeModelInPlace', Ptr, moc, self.model, size):
            raise ValueError(f'{path}: model initialization failed')
        if self.get('OffscreenCount', Int):
            raise ValueError(f'{path}: offscreen effects are unsupported')
        self.update()
        self.count = self.get('DrawableCount', Int)
        n = self.get('ParameterCount', Int)
        self.parameters = self.ids('Parameter', n)
        self.values = self.array('ParameterValues', Float, n)
        self.minimum = self.array('ParameterMinimumValues', Float, n)
        self.maximum = self.array('ParameterMaximumValues', Float, n)
        parts = self.get('PartCount', Int)
        self.parts = {name: i for i, name in enumerate(self.ids('Part', parts))}
        self.part_opacity = self.array('PartOpacities', Float, parts)
        self.names = self.ids('Drawable', self.count)
        self.order = self.array('RenderOrders', Int)
        self.opacity = self.array('DrawableOpacities', Float)
        self.flags = self.array('DrawableConstantFlags', ct.c_ubyte)
        self.textures = self.array('DrawableTextureIndices', Int)
        counts = self.array('DrawableVertexCounts', Int)
        self.offsets = np.cumsum([0, *counts])
        self.xy = self.rows('VertexPositions', Float, counts * 2, 2)
        self.uv = self.rows('VertexUvs', Float, counts * 2, 2)
        self.faces = self.rows('Indices', ct.c_ushort, self.array('DrawableIndexCounts'), 3)
        self.masks = self.rows('Masks', Int, self.array('DrawableMaskCounts'), 1)
        size, origin, scale = (Float * 2)(), (Float * 2)(), Float()
        self.call('ReadCanvasInfo', None, self.model, size, origin, ct.byref(scale))
        self.canvas = [round(d) for d in size]
        self.scale = np.array([scale.value, -scale.value], dtype='f')

    def call(self, name, result, *args):
        fn = getattr(self.lib, 'csm' + name)
        fn.restype = result
        return fn(*args)

    def update(self):
        self.call('UpdateModel', None, self.model)

    def get(self, name, result):
        return self.call('Get' + name, result, self.model)

    def ids(self, name, count):
        if not count:
            return []
        return [s.decode() for s in self.get(name + 'Ids', pointer(ct.c_char_p))[:count]]

    def array(self, name, dtype=Int, count=None):
        size = self.count if count is None else count
        if not size:
            return np.empty(0, dtype=dtype)
        return np.ctypeslib.as_array(self.get(name, pointer(dtype)), (size,))

    def rows(self, name, dtype, counts, width):
        rows = self.get('Drawable' + name, pointer(pointer(dtype)))
        return [np.ctypeslib.as_array(rows[i], (n,)).reshape(-1, width)
                if n else np.empty((0, width), dtype=dtype) for i, n in enumerate(counts)]


def actor_model(model_path, model, scratch):
    """Load only the rig. The SDK otherwise preloads unvalidated motion files."""
    refs = model['FileReferences']
    if not refs.get('Motions'):
        return model_path
    files = {k: os.path.relpath(model_path.parent / refs[k], scratch)
             for k in ('Moc', 'Physics') if k in refs}
    files['Textures'] = [os.path.relpath(model_path.parent / p, scratch)
                         for p in refs['Textures']]
    path = scratch / 'rig.model3.json'
    path.write_text(sdk_json(dict(model, FileReferences=files)), encoding='utf-8')
    return path


def start_motion(actor, core, motion, scratch, warnings):
    document = json.loads(motion.read_text(encoding='utf-8-sig'))
    try:
        version = document['Version']
        constants = normalize(document)
        if version == 0:
            warnings.add(f'{motion.name}: normalized motion3 Version 0 and point count')
    except (KeyError, ValueError, TypeError, OverflowError) as exc:
        raise ValueError(f'{motion}: {exc}') from exc
    meta = document['Meta']
    frames = max(2, round(meta['Duration'] * 30) + 1)
    parts, watched = {}, []
    indices = {name: i for i, name in enumerate(core.parameters)}
    for curve, constant in zip(document['Curves'], constants):
        target, name = curve['Target'], curve['Id']
        if target == 'Parameter':
            if name not in indices:
                warnings.add(f'{motion.name}: unbound parameter {name}')
            elif constant is None:
                watched.append(indices[name])
        elif target == 'PartOpacity':
            index = core.parts.get(name)
            if index is None:
                warnings.add(f'{motion.name}: unbound part {name}')
            elif constant != 1:
                parts[index] = opacity_samples(
                    curve['Segments'], meta.get('AreBeziersRestricted', False), frames)
        elif target == 'Model' and name == 'Opacity':
            if constant != 1:
                raise ValueError(f'{motion}: unsupported non-unit opacity {target}/{name}')
        elif target != 'Model' or name not in ('EyeBlink', 'LipSync'):
            raise ValueError(f'{motion}: unsupported curve {target}/{name}')
    path = scratch / 'take.motion3.json'
    path.write_text(sdk_json(document), encoding='utf-8')
    if actor.LoadExtraMotion('take', str(path)) != 0:
        raise ValueError(f'{motion}: SDK rejected motion')
    actor.StartMotion('take', 0)
    return frames, parts, watched


def blocks(core, model_path, motion, scratch, warnings):
    """One fresh physics state per take. Sample at 30 Hz for a 60 Hz NekoMote clock."""
    actor = live2d.Model()
    actor.LoadModelJson(str(model_path), False)
    if actor.GetParamIds() != core.parameters:
        raise ValueError(f'{model_path}: SDK parameter order mismatch')
    core.part_opacity.fill(1)
    frames, parts, watched = 2, {}, []
    if motion:
        frames, parts, watched = start_motion(actor, core, motion, scratch, warnings)
    initial = None
    # Retain a bounded window, even for long clips. The same SDK actor and
    # physics state advance continuously across block boundaries.
    stride = int(core.offsets[-1] + core.count) * 8
    capacity = min(256, (16 << 20) // max(1, stride))
    if capacity < 2:
        raise ValueError(f'{motion}: model exceeds geometry workspace')
    for start in range(0, frames, capacity):
        count = min(capacity, frames - start)
        xy = np.empty((count, core.offsets[-1], 2), dtype='f')
        opacity = np.empty((count, core.count), dtype='f')
        order = np.empty((count, core.count), dtype='i')
        for frame in range(count):
            if motion:
                actor.UpdateMotion(1 / 30)
                # LoadExtraMotion may return success even on a JSON parse error.
                # Check before physics, which can animate a rejected take on its own.
                if initial is None:
                    if actor.IsMotionFinished():
                        raise ValueError(f'{motion}: SDK failed to start motion')
                    initial = [actor.GetParamValueByIndex(i) for i in watched]
                elif watched and any(actor.GetParamValueByIndex(i) != x
                                     for i, x in zip(watched, initial)):
                    watched.clear()
                for index, samples in parts.items():
                    value = next(samples)
                    core.part_opacity[index] = min(1., max(0., value))
                actor.UpdatePhysics(1 / 30)
            core.values[:] = [actor.GetParamValueByIndex(i) for i in range(len(core.parameters))]
            core.update()
            np.concatenate(core.xy, out=xy[frame])
            xy[frame] *= core.scale
            opacity[frame] = core.opacity
            order[frame] = core.order
        if not np.isfinite(xy).all() or not np.isfinite(opacity).all():
            raise ValueError(f'{motion}: nonfinite Cubism samples')
        yield xy, opacity, order
    if watched:
        warnings.add(f'{motion.name}: animated parameters stayed constant before physics')
