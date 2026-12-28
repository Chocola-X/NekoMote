"""Isolate ArtMesh triangles before rectangular sampling and fit bicubic patches."""
from dataclasses import dataclass

import numpy as np
from PIL import Image, ImageDraw


def basis(t):
    s = 1 - t
    return np.array([s**3, 3*t*s*s, 3*t*t*s, t**3]).T


def fit(unit):
    """Precompute a vertex-to-control map. Stabilize regions outside the UV hull
    towards the best affine map, so narrow or rotated pieces don't explode."""
    u, v = unit.T
    matrix = (basis(v)[:, :, None] * basis(u)[:, None, :]).reshape(-1, 16)
    grid = np.array([[x/3, y/3, 1] for y in range(4) for x in range(4)])
    affine = grid @ np.linalg.pinv(np.c_[unit, np.ones(len(unit))])
    penalty = 0.00035 * len(u) / 40
    return np.linalg.solve(matrix.T @ matrix + penalty * np.eye(16),
                           matrix.T + penalty * affine).astype('f')


def simplify(points, tolerance):
    """Bound linear interpolation error in each channel between retained keys."""
    count = len(points)
    keep = np.zeros(count, bool)
    keep[[0, -1]] = True
    stack = [(0, count - 1)]
    while stack:
        a, b = stack.pop()
        if b - a <= 1:
            continue
        step = (points[b] - points[a]) / (b - a)
        delta = points[a+1:b] - points[a] - np.arange(1, b-a, dtype='f')[:, None] * step
        j = np.argmax(abs(delta))
        if abs(delta.flat[j]) > tolerance:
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
    projection: np.ndarray
    sheet: str = ''


def make_tiles(core, paths):
    tiles = {}
    for index, path in enumerate(paths):
        with Image.open(path) as source:
            source = source.convert('RGBA')
        for i in np.flatnonzero(core.textures == index):
            if not len(core.faces[i]):
                continue
            uv = (core.uv[i] * [1, -1] + [0, 1]) * source.size
            if not np.isfinite(uv).all() or uv.min() < -1 or (uv - source.size).max() > 1:
                raise ValueError(f'{core.names[i]}: UV outside texture')
            if np.ptp(uv, axis=0).min() < 0.5:
                continue  # subpixel UVs used by non-drawing hit areas
            lo = np.floor(uv.min(0)).astype(int) - 1
            hi = np.ceil(uv.max(0)).astype(int) + 1
            tile = source.crop((*lo, *hi))
            coverage = Image.new('L', tile.size)
            draw = ImageDraw.Draw(coverage)
            for polygon in (uv - lo)[core.faces[i]]:
                draw.polygon(list(map(tuple, polygon)), fill=255)
            tile.putalpha(Image.composite(tile.getchannel('A'), Image.new('L', tile.size), coverage))
            if tile.getchannel('A').getbbox():
                tiles[int(i)] = Tile(bleed(tile, core.flags[i] & 1), fit((uv - lo) / tile.size))
    if not tiles:
        raise ValueError('no visible texture triangles')
    return tiles


def atlas(tiles, output):
    textures, icons = [], {}
    side = 4096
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
        if max(w, h) > side - 4:
            raise ValueError(f'drawable {i} exceeds atlas page size')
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
