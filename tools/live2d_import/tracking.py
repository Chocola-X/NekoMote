"""Measure local responses in the SDK, then apply bounded offsets over the authored pose."""
from dataclasses import dataclass, field
import math

import numpy as np


# Cubism positive Y looks up. NekoMote pointer coordinates increase downwards.
# Only use a fraction of head/body travel, leaving room for authored turns.
GAZE = {
    'ParamEyeBallX': ('face_eye_LR', 0.84),
    'ParamEyeBallY': ('face_eye_UD', -0.78),
    'ParamAngleX': ('head_LR', 0.14),
    'ParamAngleY': ('head_UD', -0.16),
    'ParamAngleZ': ('head_slant', 0.09),
    'ParamBodyAngleX': ('body_LR', 0.08),
    'ParamBodyAngleY': ('body_UD', -0.12),
    'ParamBodyAngleZ': ('body_slant', 0.034),
}
HAIR = {'ParamHairFront', 'ParamHairSide', 'ParamHairSideL', 'ParamHairSideR', 'ParamHairBack'}


@dataclass
class Tracking:
    eye: float | None = None
    offsets: dict = field(default_factory=dict)
    channels: set = field(default_factory=set)
    stitched: set = field(default_factory=set)


def rigid_delta(points, target, rotate):
    """Least-squares 2D rigid motion, preserving the original mesh and its timeline."""
    center = points.mean(0)
    dest = target.mean(0)
    sine, cosine, angle = 0., 1., 0.
    if rotate:
        a, b = points - center, target - dest
        cross = np.sum(a[:, 0]*b[:, 1] - a[:, 1]*b[:, 0])
        angle = np.clip(math.atan2(cross, np.sum(a*b)), -0.045, 0.045)
        sine, cosine = math.sin(angle), math.cos(angle)
    shift = dest - np.array([[cosine, -sine], [sine, cosine]]) @ center
    return float(shift[0]), float(shift[1]), math.degrees(angle)


def measure(core, tiles, seams=None):
    seams = seams or {}
    result = Tracking(stitched=set(seams))
    rest = core.values.copy()

    def positions(i):
        if i in seams:
            return np.concatenate([core.xy[j] for j in seams[i].members]) * core.scale
        return core.xy[i] * core.scale

    geometry = {i: positions(i) for i in tiles if i not in seams or i == seams[i].members[0]}
    visible = core.opacity.copy()
    eye_heights = []
    try:
        for index, name in enumerate(core.parameters):
            if name in GAZE:
                channel, fraction = GAZE[name]
            elif name in HAIR:
                channel, fraction = 'hairX', 0.15
            elif name == 'ParamMouthOpenY':
                channel, fraction = 'face_talk', 0.85
            else:
                continue
            responses = {}
            for sign in (-1, 1):
                core.values[:] = rest
                end = core.maximum[index] if sign*fraction > 0 else core.minimum[index]
                core.values[index] += abs(fraction) * (end - rest[index])
                core.update()
                for i, points in geometry.items():
                    target = positions(i)
                    if np.linalg.norm((target - points).mean(0)) < core.canvas[1] * 0.000025:
                        continue
                    rotate = channel.endswith('_slant') or channel == 'hairX'
                    responses.setdefault(i, {})[sign] = rigid_delta(points, target, rotate)
                    if channel.startswith('face_eye') and visible[i] > 0:
                        eye_heights.append(float(points[:, 1].mean()))
            for i, response in responses.items():
                # Some rigs have multiple hair controls on the same mesh. Don't
                # accumulate simultaneous full travel from every hair segment.
                result.offsets.setdefault(i, {}).setdefault(channel, response)
                result.channels.add(channel)
    finally:
        core.values[:] = rest
        core.update()
    for i, seam in seams.items():
        result.offsets[i] = result.offsets.get(seam.members[0], {})
    if result.channels.intersection(v[0] for v in GAZE.values()):
        result.eye = float(np.median(eye_heights)) if eye_heights else 0.
    return result
