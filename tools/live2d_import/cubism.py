"""Offline sampling only. The native player never loads Cubism or the Python binding."""
import ctypes as ct
import json

import live2d
import numpy as np

from .author import constant_curve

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


# Nine samples at 30 Hz. Ease parameters (including sampled physics)
# before Core computes vertices, masks, draw order and opacity.
RETURN_SAMPLES = 9


def return_pose(last, idle, step):
    t = step / RETURN_SAMPLES
    weight = t * t * (3 - 2 * t)
    return (1 - weight) * last + weight * idle


def blocks(core, model_path, motion, scratch, warnings, *, capture=None, return_to=None):
    """One fresh physics state per take. Sample at 30 Hz for a 60 Hz NekoMote clock."""
    actor = live2d.Model()
    actor.LoadModelJson(str(model_path), False)
    if actor.GetParamIds() != core.parameters:
        raise ValueError(f'{model_path}: SDK parameter order mismatch')
    frames = 2
    if motion:
        document = json.loads(motion.read_text(encoding='utf-8-sig'))
        meta = document['Meta']
        if document['Version'] != 3 or not 0 < meta['Duration'] <= 600:
            raise ValueError(f'{motion}: expected motion3 with duration in (0, 600]')
        curves = document['Curves']
        if not curves or len(curves) != meta['CurveCount']:
            raise ValueError(f'{motion}: empty or inconsistent curve list')
        for curve in curves:
            target, name = curve['Target'], curve['Id']
            if target == 'Parameter':
                if name not in core.parameters:
                    warnings.add(f'{motion.name}: unbound parameter {name}')
            elif target == 'PartOpacity' or (target == 'Model' and name == 'Opacity'):
                # Only parameter values are transferred to the sampling Core.
                if constant_curve(curve['Segments']) != 1:
                    raise ValueError(f'{motion}: unsupported non-unit opacity {target}/{name}')
            elif target != 'Model' or name not in ('EyeBlink', 'LipSync'):
                raise ValueError(f'{motion}: unsupported curve {target}/{name}')
        frames = max(2, round(meta['Duration'] * 30) + 1)
        # Remove the SDK's implicit one-second start/end fades for standalone loops.
        meta.update(FadeInTime=0.0, FadeOutTime=0.0, Loop=False)
        path = scratch / 'take.motion3.json'
        path.write_text(json.dumps(document), encoding='utf-8')
        if actor.LoadExtraMotion('take', str(path)) != 0:
            raise ValueError(f'{motion}: SDK rejected motion')
        actor.StartMotion('take', 0)
    # Retain a bounded window, even for long clips. The same SDK actor and
    # physics state advance continuously across block boundaries.
    stride = int(core.offsets[-1] + core.count) * 8
    capacity = min(256, (16 << 20) // max(1, stride))
    if capacity < 2:
        raise ValueError(f'{motion}: model exceeds geometry workspace')
    total = frames + (RETURN_SAMPLES if return_to is not None else 0)
    for start in range(0, total, capacity):
        count = min(capacity, total - start)
        xy = np.empty((count, core.offsets[-1], 2), dtype='f')
        opacity = np.empty((count, core.count), dtype='f')
        order = np.empty((count, core.count), dtype='i')
        for frame in range(count):
            index = start + frame
            if index < frames:
                if motion:
                    actor.UpdateMotion(1 / 30)
                    actor.UpdatePhysics(1 / 30)
                core.values[:] = [actor.GetParamValueByIndex(i) for i in range(len(core.parameters))]
                if index == 0 and capture is not None:
                    capture[:] = core.values
                if index == frames - 1 and return_to is not None:
                    last = core.values.copy()
            else:
                core.values[:] = return_pose(last, return_to, index - frames + 1)
            core.update()
            np.concatenate(core.xy, out=xy[frame])
            xy[frame] *= core.scale
            opacity[frame] = core.opacity
            order[frame] = core.order
        if not np.isfinite(xy).all() or not np.isfinite(opacity).all():
            raise ValueError(f'{motion}: nonfinite Cubism samples')
        yield xy, opacity, order
