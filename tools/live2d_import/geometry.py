"""Triangle texture extraction and error-bounded morph target fitting."""
from dataclasses import dataclass

import numpy as np
from PIL import Image, ImageDraw


def simplify(points, tolerance):
    """Bound linear interpolation error in each channel between retained keys."""
    count = len(points)
    keep = np.zeros(count, bool)
    keep[[0, -1]] = True
    # Every subinterval starts at offset one. Reuse a view of the same ramp
    # without changing the Float32 subtraction/division order or pivot ties.
    offsets = np.arange(1, count, dtype='f')[:, None]
    stack = [(0, count - 1)]
    while stack:
        a, b = stack.pop()
        if b - a <= 1:
            continue
        start = points[a]
        step = (points[b] - start) / (b - a)
        delta = points[a+1:b] - start - offsets[:b-a-1] * step
        np.abs(delta, out=delta)
        j = delta.argmax()
        if delta.flat[j] > tolerance:
            t = a + 1 + j // points.shape[1]
            keep[t] = True
            stack.extend([(a, t), (t, b)])
    return np.flatnonzero(keep)


def bleed(image, additive):
    # Preserve straight alpha. Bilinear filtering into transparent black otherwise
    # outlines skin-coloured eyelid and lip covers with a dark line.
    rgba = np.array(image)
    if additive:
        # Approximate a light highlight with white coverage on the Over path.
        rgba[:, :, 3] = np.rint(rgba[:, :, :3].mean(2) * rgba[:, :, 3] / 255)
        rgba[:, :, :3] = 255
    else:
        padded = np.pad(rgba, ((1, 1), (1, 1), (0, 0)))
        nearby = [padded[y:y+image.height, x:x+image.width]
                  for y in range(3) for x in range(3) if (x, y) != (1, 1)]
        weight = np.zeros(rgba.shape[:2], 'B')
        for neighbor in nearby:
            select = (rgba[:, :, 3] == 0) & (neighbor[:, :, 3] > weight)
            rgba[select, :3] = neighbor[select, :3]
            weight[select] = neighbor[select, 3]
    return Image.fromarray(rgba)


@dataclass
class Tile:
    image: Image.Image
    uv: np.ndarray
    sheet: str = ''


_PAGE_SIZE = 4096
_TILE_LIMIT = _PAGE_SIZE - 4


def make_tiles(core, paths):
    tiles = {}
    for index, path in enumerate(paths):
        with Image.open(path) as source:
            source = source.convert('RGBA')
        for i in np.flatnonzero(core.textures == index):
            if not len(core.faces[i]):
                continue
            uv = (core.uv[i] * [1, -1] + [0, 1]) * source.size
            # Preserve modest UV overshoot with clamp-to-edge texels. Clamping
            # vertices instead would stretch the texture across whole triangles.
            if not np.isfinite(uv).all() or uv.min() < -_TILE_LIMIT or (uv - source.size).max() > _TILE_LIMIT:
                raise ValueError(f'{core.names[i]}: UV outside texture')
            if np.ptp(uv, axis=0).min() < 0.5:
                continue  # subpixel UVs used by non-drawing hit areas
            lo = np.floor(uv.min(0)).astype(int) - 1
            hi = np.ceil(uv.max(0)).astype(int) + 1
            if (hi - lo).max() > _TILE_LIMIT:
                raise ValueError(f'drawable {i} exceeds atlas page size')
            if (lo < 0).any() or (hi > source.size).any():
                xs, ys = (np.arange(a, b).clip(0, limit-1)
                          for a, b, limit in zip(lo, hi, source.size))
                tile = Image.fromarray(np.asarray(source)[np.ix_(ys, xs)])
            else:
                tile = source.crop((*lo, *hi))
            if np.max(core.faces[i]) >= len(uv):
                raise ValueError(f'{core.names[i]}: triangle index outside UV array')
            coverage = Image.new('L', tile.size)
            draw = ImageDraw.Draw(coverage)
            for polygon in (uv - lo)[core.faces[i]]:
                draw.polygon(list(map(tuple, polygon)), fill=255)
            tile.putalpha(Image.composite(tile.getchannel('A'), Image.new('L', tile.size), coverage))
            if tile.getchannel('A').getbbox():
                tiles[int(i)] = Tile(bleed(tile, core.flags[i] & 1), (uv - lo) / tile.size)
    if not tiles:
        raise ValueError('no visible texture triangles')
    return tiles


def atlas(tiles, output):
    textures, icons = [], {}
    side = _PAGE_SIZE
    page = Image.new('RGBA', (side, side))

    def flush(width, height):
        name = 'sheet' + str(len(textures))
        page.crop((0, 0, width, height)).save(output / (name + '.png'))
        textures.append(dict(name=name, path=name + '.png', format='RGBA8',
                             width=width, height=height))

    x = y = 2
    bottom = right = 0
    for i in sorted(tiles, key=lambda i: -tiles[i].image.height):
        tile = tiles[i]
        w, h = tile.image.size
        if x + w + 2 > side:
            x, y = 2, bottom + 2
        if y + h + 2 > side:
            flush(right, bottom)
            page.paste((0, 0, 0, 0), (0, 0, side, side))
            x = y = 2
            bottom = right = 0
        page.paste(tile.image, (x, y))
        tile.sheet = 'sheet' + str(len(textures))
        icons[f'{tile.sheet}/mesh{i}'] = dict(texture=tile.sheet, left=x, top=y, width=w,
                                              height=h, origin_x=0, origin_y=0, zorder=0, attr=1)
        x += w + 4
        right, bottom = max(right, x-2), max(bottom, y+h+2)
    flush(right, bottom)
    return textures, icons


# Bound temporal interpolation and projection separately in model pixels,
# per coordinate. A linear blend of vertex errors also bounds points inside
# a triangle. Neither step involves the output resolution or a target FPS.
_MAX_RANK = 64


def pack_weights(values):
    """Losslessly pack signed int16 columns, byte-aligning each sample."""
    if values.dtype != np.int16 or values.ndim != 2 or not len(values):
        raise ValueError('expected signed 16-bit weight rows')
    # Drop redundant sign bits. For negative x the magnitude to fit is ~x.
    peaks = np.max(values ^ (values >> 15), axis=0)
    widths = [int(x).bit_length() + 1 for x in peaks]
    stride = (sum(widths) + 7) // 8
    rows = np.zeros((len(values), stride), dtype=np.uint8)
    bit = 0
    for column, width in enumerate(widths):
        offset, shift = divmod(bit, 8)
        packed = (values[:, column].astype(np.int32) & ((1 << width) - 1)) << shift
        for byte in range((width + shift + 7) // 8):
            rows[:, offset + byte] |= (packed >> (8 * byte)).astype(np.uint8)
        bit += width
    # A final column can start at the last byte. The player reads three.
    return widths, rows.tobytes() + bytes(2)


class RankLimit(ValueError):
    """The next take needs a separate set of deformation targets."""


class ShapeBasis:
    """Incremental orthogonal blend shapes shared by all clips of one drawable."""

    def __init__(self, size):
        self.tolerance = .32 if max(size) < 90 else .68
        self.origin = None
        self.basis = None
        self.keys = []

    def append(self, start, points):
        # Discard linearly predictable poses *before* projecting. Every block
        # keeps its endpoints, including both sides of a motion boundary.
        rows = points.reshape(len(points), -1)
        keep = simplify(rows, self.tolerance)
        if self.origin is None:
            self.origin = rows[0].copy()
            self.basis = np.empty((0, rows.shape[1]), dtype='f')
        residual = rows[keep] - self.origin
        weights = residual @ self.basis.T
        residual -= weights @ self.basis
        columns = []
        while True:
            # Pivot on the worst coordinate, including small isolated features
            # that could disappear under a mean-square error criterion.
            peak = np.argmax(np.abs(residual))
            if abs(residual.flat[peak]) <= self.tolerance / 2:
                break
            if len(self.basis) == _MAX_RANK:
                raise RankLimit('shape rank exceeds 64; split the motion set')
            axis = residual[peak // rows.shape[1]].copy()
            axis -= (axis @ self.basis.T) @ self.basis
            norm = np.linalg.norm(axis)
            if not np.isfinite(norm) or norm < 1e-6:
                raise ValueError('ill-conditioned shape basis')
            axis /= norm
            column = residual @ axis
            residual -= column[:, None] * axis
            columns.append(column)
            self.basis = np.vstack((self.basis, axis))
        if columns:
            weights = np.column_stack([weights, *columns])
        self.keys.append((start + keep, weights))

    def truncate(self, start):
        """Discard blocks of an incomplete take, including any new directions."""
        while self.keys and self.keys[-1][0][0] >= start:
            self.keys.pop()
        if self.keys:
            self.basis = self.basis[:self.keys[-1][1].shape[1]]

    def encode(self, uv, indices):
        rank = len(self.basis)
        widths = []
        times, weights, deltas = b"", b"", b""
        if rank:
            # New directions are orthogonal to the old span. Earlier keys
            # implicitly have zero weight for them, without refitting history.
            ticks = np.concatenate([k for k, _ in self.keys])
            times = ticks.astype("<u4").tobytes()
            values = np.zeros((len(ticks), rank), dtype='f')
            first = 0
            for keys, block in self.keys:
                values[first:first+len(keys), :block.shape[1]] = block
                first += len(keys)
            scales = np.max(abs(values), axis=0) / 32767
            # Spend unused precision on a coarser binary grid. The sum of
            # absolute weighted displacements bounds error at every vertex.
            step = .15 / np.max(np.sum(abs(self.basis), axis=0))
            scales = np.maximum(scales, step)
            packed = np.rint(values / scales).clip(-32767, 32767)
            scaled = self.basis * scales[:, None]
            if np.max(np.sum(np.abs(scaled), axis=0)) * .5 > .1:
                raise ValueError('weight rounding error exceeds 0.1 model pixel')
            deltas = scaled.reshape(rank, -1, 2).transpose(1, 0, 2).astype("<f4").tobytes()
            widths, weights = pack_weights(packed.astype(np.int16))
        return dict(positions=self.origin.astype("<f4", copy=False).tobytes(),
                    uv=uv.astype("<f4", copy=False).tobytes(),
                    indices=indices.astype("<u4", copy=False).tobytes(), rank=rank,
                    times=times, weight_bits=widths, weights=weights, deltas=deltas)
