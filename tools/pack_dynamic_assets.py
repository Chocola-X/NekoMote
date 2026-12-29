#!/usr/bin/env python3
"""One-time offline migration of sampled triangle weights and v2 touch tracks."""
import argparse
import json
from pathlib import Path
import struct
import tempfile

from model_container import read_payload, write_payload


def pack_touch_keys(keys, count):
    """Pack the time and XY pairs of each key, preserving runtime float precision."""
    row = struct.Struct(f'>{1 + 2 * count}f')
    return b''.join(row.pack(time, *(v for x, y in pose for v in (x, y)))
                    for time, pose in keys).hex()


def convert_session(path, output):
    data = json.loads(path.read_text(encoding='utf-8'))
    if data['schema'] != 'nekomote.session' or data['version'] != 2:
        raise ValueError('expected nekomote.session v2')
    changed = False
    for region in data['session']['interaction']['regions']:
        if isinstance(region.get('keys'), list):
            region['keys'] = pack_touch_keys(region['keys'], len(region['vertices']))
            changed = True
    if changed:
        output.write_text(json.dumps(data, ensure_ascii=False, separators=(',', ':'),
                                     allow_nan=False) + '\n', encoding='utf-8')


def convert_model(path, output):
    import msgpack
    import numpy as np
    from live2d_import.geometry import pack_weights

    def layers(nodes):
        for node in nodes:
            yield node
            yield from layers(node['children'])

    doc = msgpack.unpackb(read_payload(path))
    if doc['schema'] != 6:
        raise ValueError('expected schema 6')
    changed = False
    for part in doc['model']['parts']:
        for node in layers(part['layers']):
            mesh = node.get('morph')
            if mesh is None or 'weight_bits' in mesh:
                continue
            for key in ('positions', 'uv', 'indices'):
                mesh[key] = np.asarray(mesh[key], dtype='<u4' if key == 'indices' else '<f4').tobytes()
            rows = np.frombuffer(mesh['weights'], '<i2').reshape(len(mesh['times'])//4,
                                                                 mesh['rank'])
            if mesh['rank']:
                mesh['weight_bits'], mesh['weights'] = pack_weights(rows.astype(np.int16, copy=False))
            else:
                mesh['weight_bits'] = []
            changed = True
    if changed:
        write_payload(output, msgpack.packb(doc, use_single_float=True), compression=2)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path, help='copy of a trusted converted asset directory')
    args = parser.parse_args()
    if not args.root.is_dir():
        parser.error('expected a directory')
    for pattern, convert in [('*.nkm', convert_model), ('*.nks.json', convert_session)]:
        for path in sorted(args.root.rglob(pattern)):
            if path.is_symlink():
                continue
            with tempfile.TemporaryDirectory(dir=path.parent) as temp:
                out = Path(temp) / path.name
                convert(path, out)
                if out.exists():
                    out.chmod(path.stat().st_mode & 0o777)
                    out.replace(path)
                    print(path)


if __name__ == '__main__':
    main()
