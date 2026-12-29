"""Validate motion3 streams before passing them to the offline SDK."""
from decimal import Decimal
import json
import math
import re


# Cubism's JSON reader in the supported binding rejects exponential notation.
# Match whole strings first so that IDs and escaped user data stay untouched.
_JSON_TOKEN = re.compile(r'"(?:[^"\\]|\\.)*"|-?\d+(?:\.\d+)?[eE][+-]?\d+')


def sdk_json(document):
    def expand(match):
        token = match[0]
        return token if token.startswith('"') else format(Decimal(token), 'f')

    text = json.dumps(document, ensure_ascii=False, allow_nan=False)
    return _JSON_TOKEN.sub(expand, text) if 'e-' in text or 'e+' in text else text


def segments(data):
    """Yield each opcode index and the index immediately after its end point."""
    if not isinstance(data, list) or len(data) < 2:
        raise ValueError('missing initial curve point')
    if not all(type(x) in (int, float) and math.isfinite(x) for x in data):
        raise ValueError('expected finite curve coordinates')
    i = 2
    while i < len(data):
        kind = data[i]
        if kind not in (0, 1, 2, 3):
            raise ValueError(f'unknown curve segment type {kind}')
        end = i + (7 if kind == 1 else 3)
        if end > len(data):
            raise ValueError('truncated curve segment')
        if data[end-2] <= data[i-2]:
            raise ValueError('curve times must increase')
        yield i, end
        i = end


def _inspect(data):
    count = 0
    constant = True
    for i, end in segments(data):
        count += 1
        if constant and any(y != data[1] for y in data[i+2:end:2]):
            constant = False
    # One opcode per segment, all other elements are (time, value) pairs.
    return count, (len(data)-count)//2, data[1] if constant else None


def constant_curve(data):
    return _inspect(data)[2]


def normalize(document):
    """Verify stream sizes, normalize known exports and return constant values per curve."""
    version = document['Version']
    meta = document['Meta']
    curves = document['Curves']
    if type(version) is not int or version not in (0, 3):
        raise ValueError(f'unsupported motion3 Version {version}')
    if type(meta['Duration']) not in (float, int) or not 0 < meta['Duration'] <= 600:
        raise ValueError('expected motion3 duration in (0, 600]')
    for field in ('CurveCount', 'TotalSegmentCount', 'TotalPointCount'):
        if type(meta[field]) is not int:
            raise ValueError(f'expected integer {field}')
    if not isinstance(curves, list) or not curves or len(curves) != meta['CurveCount']:
        raise ValueError('empty or inconsistent curve list')
    count = points = 0
    constants = []
    for curve in curves:
        try:
            n, size, constant = _inspect(curve['Segments'])
            count += n
            points += size
            constants.append(constant)
        except ValueError as exc:
            raise ValueError(f"{curve['Target']}/{curve['Id']}: {exc}") from exc
    if count != meta['TotalSegmentCount']:
        raise ValueError('inconsistent TotalSegmentCount')
    # Some exporters count three surplus points per curve in version 0.
    extra = meta['TotalPointCount'] - points
    if extra and (version != 0 or extra != 3*len(curves)):
        raise ValueError('inconsistent TotalPointCount')
    document['Version'] = 3
    meta.update(TotalPointCount=points, FadeInTime=0.0, FadeOutTime=0.0, Loop=False)
    return constants


def _bezier(a, b, c, d, u):
    v = 1-u
    return v*v*v*a + 3*v*v*u*b + 3*v*u*u*c + u*u*u*d


def opacity_samples(data, restricted, frames):
    """The Python binding exposes no part opacity getter. Sample at motion time 0, 1/30, …"""
    spans = segments(data)
    span = next(spans, None)
    for frame in range(frames):
        t = frame / 30
        while span and t >= data[span[1]-2]:
            span = next(spans, None)
        if not span:
            yield data[-1]
            continue
        i, end = span
        t0, a, kind = data[i-2:i+1]
        t1, b = data[end-2:end]
        if t < t0 or kind == 2:
            yield a
        elif kind == 3:
            yield b
        elif kind == 0:
            yield a + (b-a)*(t-t0)/(t1-t0)
        else:
            x1, y1, x2, y2 = data[i+1:i+5]
            u = (t-t0)/(t1-t0)
            if not restricted:
                lo, hi = 0., 1.
                for _ in range(24):
                    u = (lo+hi)/2
                    if _bezier(t0, x1, x2, t1, u) < t:
                        lo = u
                    else:
                        hi = u
            yield _bezier(a, y1, y2, b, u)


def recorded_lips(curves):
    """Keep recorded mouth animation independent of device audio."""
    return any(c['Id'] == 'LipSync' or
               (c['Id'] == 'ParamMouthOpenY' and constant_curve(c['Segments']) is None)
               for c in curves)
