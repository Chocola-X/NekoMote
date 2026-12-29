"""Compile an explicit HitArea-to-motion mapping into one native wallpaper session."""
from dataclasses import dataclass
import json
from pathlib import Path
import subprocess

import numpy as np

from model_container import pack_touch_keys
from . import author, geometry


@dataclass(frozen=True)
class Reaction:
    label: str
    zones: tuple
    motion: str
    audio: Path | None


def hit_areas(model, core, warnings):
    """Resolve model3 names to drawable IDs, preserving declared overlap priority."""
    result = {}
    drawables = dict(zip(core.names, core.faces))
    for hit in model.get('HitAreas', []):
        name, zone = hit['Name'], hit['Id']
        if not zone or zone not in drawables or not len(drawables[zone]):
            warnings.add(f'HitAreas/{name}: missing drawable or triangles for {zone}')
            continue
        result.setdefault(zone, []).append(name)
    return result


def ellipses(config, areas):
    """Optional model-space regions for exports without usable HitAreas."""
    regions = config.get('ellipses', {})
    if not isinstance(regions, dict):
        raise ValueError('ellipses must be an object')
    result = []
    for name, entry in regions.items():
        if (not name or len(name.encode()) > 1024 or '\0' in name or name in areas or
                any(name in aliases for aliases in areas.values()) or
                not isinstance(entry, dict) or set(entry) != {'center', 'radius'}):
            raise ValueError(f'ellipses/{name}: expected unique name, center and radius')
        for key, point in entry.items():
            if (not isinstance(point, list) or len(point) != 2 or
                    any(type(v) not in (int, float) or not -1e30 < v < 1e30 for v in point)):
                raise ValueError(f'ellipses/{name}/{key}: expected two finite coordinates')
        if min(entry['radius']) <= 0:
            raise ValueError(f'ellipses/{name}: radius must be positive')
        result.append(dict(name=name, **entry))
    return result


def reactions(config, directory, areas, motions, idle):
    if not isinstance(config, dict) or set(config) - {'idle', 'reactions', 'ellipses'}:
        raise ValueError('expected interactions object with reactions, optional idle and ellipses')
    mapping = config.get('reactions')
    if not isinstance(mapping, dict) or not mapping:
        raise ValueError('expected nonempty reactions mapping')
    result = []
    labels = {'play'}
    for name, entries in mapping.items():
        zones = (name,) if name in areas else tuple(z for z, names in areas.items() if name in names)
        if not zones or not name:
            raise ValueError(f'reactions/{name}: no matching HitArea drawable')
        if not isinstance(entries, list) or not entries:
            raise ValueError(f'reactions/{name}: expected nonempty array')
        for index, entry in enumerate(entries):
            source = f'reactions/{name}/{index}'
            if not isinstance(entry, dict) or set(entry) - {'label', 'motion', 'audio'}:
                raise ValueError(f'{source}: expected motion, optional label and audio')
            motion = entry.get('motion')
            if not isinstance(motion, str) or motion not in motions or motion == idle:
                raise ValueError(f'{source}: unknown or idle motion {motion!r}')
            label = entry.get('label', f'{name}_{index+1}')
            if (not isinstance(label, str) or not label or '\0' in label or
                    len(label.encode()) > 1024 or label in labels):
                raise ValueError(f'{source}: invalid or duplicate label {label!r}')
            labels.add(label)
            audio = None
            if 'audio' in entry:
                if not isinstance(entry['audio'], str):
                    raise ValueError(f'{source}: expected audio file path')
                audio = (directory / entry['audio']).resolve()
                if not audio.is_file():
                    raise ValueError(f'{source}: missing audio file {audio}')
            result.append(Reaction(label, zones, motion, audio))
    if len(result) > 4096:
        raise ValueError('too many reactions (limit 4096)')
    return result


class TouchTracks:
    """Collect only idle hit meshes. Session input is locked during a reaction."""

    def __init__(self, core, zones):
        self.core = core
        self.frames = {core.names.index(z): [] for z in zones}

    def capture(self, blocks):
        offsets = self.core.offsets
        for block in blocks:
            for i, frames in self.frames.items():
                frames.append(block[0][:, offsets[i]:offsets[i+1]].copy())
            yield block

    def regions(self):
        result = []
        for i, blocks in self.frames.items():
            xy = np.concatenate(blocks)
            region = dict(name=self.core.names[i], vertices=xy[0].tolist(),
                          indices=self.core.faces[i].flatten().tolist())
            if np.max(np.abs(xy - xy[0])) > .05:
                keys = geometry.simplify(xy.reshape(len(xy), -1), .05)
                region.update(variable='phase', keys=pack_touch_keys(
                    ((t, xy[t]) for t in keys[1:]), len(xy[0])))
            result.append(region)
        return result


def encode_voice(source, output, number):
    path = f'audio/voice{number:04d}.flac'
    target = output / path
    target.parent.mkdir(exist_ok=True)
    try:
        subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-i', str(source), '-map', '0:a:0',
                        '-map_metadata', '-1', '-sample_fmt', 's16', '-c:a', 'flac',
                        str(target)], check=True)
        stream, = json.loads(subprocess.check_output([
            'ffprobe', '-v', 'error', '-show_entries',
            'stream=channels,sample_rate,time_base,duration_ts', '-of', 'json', str(target)
        ]))['streams']
        rate, channels = int(stream['sample_rate']), stream['channels']
        frames = stream['duration_ts']
        # Match the native FLAC decoder's channel, sample rate and PCM budget.
        if (channels not in (1, 2) or not 8000 <= rate <= 192000 or
                stream['time_base'] != f'1/{rate}' or not 0 < frames * channels <= 64 * 1024**2):
            raise ValueError('unsupported FLAC channel count, sample rate or duration')
    except (OSError, subprocess.SubprocessError, ValueError, KeyError) as exc:
        raise ValueError(f'{source}: audio conversion requires ffmpeg and ffprobe: {exc}') from exc
    return path, (frames * 60 + rate - 1) // rate


_RECOVERY_TICKS = 18


def action(label='', choice=0, ticks=_RECOVERY_TICKS):
    # Keep the idle phase running behind the selected take. The selector and
    # sample cursor are discrete controls, so blend the resulting meshes.
    return dict(main_timeline=label, difference_slots=['', '', '', 'play', '', ''],
                transition=dict(kind='mesh', ticks=ticks, curve='smooth'),
                variables=[dict(label='choice', target=choice, author_frames=0, easing=0)])


def assemble(output, rules, parts, clips, bindings):
    """Reference each take once even when several reactions use different audio."""
    length = parts[0]['last_time'] - 1
    timelines = [author.timeline('play', 'phase', length)]
    voices = {}
    for binding in bindings:
        bank, start, size = clips[binding.motion]
        if binding.audio and binding.audio not in voices:
            voices[binding.audio] = encode_voice(binding.audio, output, len(voices)+1)
        path, ticks = voices.get(binding.audio, ('', 0))
        # Session recovery runs before advancing the tick. Show the exact last sample first.
        duration = max(size * 2 + 1, ticks)
        clip = author.timeline(binding.label, 'perform', size, start)
        clip.update(diff=0, loop_begin=-1, loop_end=-1, last_time=duration+2)
        timelines.append(clip)
        rules['reactions'].append(dict(
            label=binding.label, zones=binding.zones,
            action=action(binding.label, bank, min(12, size)),
            recovery=action(), audio_path=path, beats=[], duration_ticks=duration,
            recovery_ticks=_RECOVERY_TICKS))
    keys = [author.key(i, src='takes', icon=p['name'], opa=255) for i, p in enumerate(parts)]
    selector = author.layer(0, 'select', keys, 'choice', len(parts)-1)
    variables = dict(choice=len(parts)-1, perform=max(p['last_time']-1 for p in parts[1:]))
    return author.part('base', [selector], length), variables, timelines
