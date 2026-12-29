#!/usr/bin/env python3
"""One-time conversion of v1 touch slots to ordered named v2 regions."""
import argparse
import json
from pathlib import Path
import tempfile

PRIORITY = ('bust', 'eye', 'face', 'head', 'pant')


def migrate(document):
    if document['schema'] != 'nekomote.session' or document['version'] != 1:
        raise ValueError('expected nekomote.session version 1')
    session = document['session']
    slots = session['interaction']['regions']
    if set(slots) != set(PRIORITY):
        raise ValueError('expected the five v1 touch slots')
    regions = [dict(name=name, **slots[name]) for name in PRIORITY if slots[name] is not None]
    for reaction in session['reactions']:
        # A null slot never accepted input. Keep explicit playback by label.
        reaction['zones'] = [name for name in reaction['zones'] if slots[name] is not None]
    session['interaction']['regions'] = regions
    document['version'] = 2


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path, help='v1 asset directory or single session file')
    args = parser.parse_args()
    files = sorted(args.root.rglob('*.nks.json')) if args.root.is_dir() else [args.root]
    if not files:
        parser.error('no session files found')
    pending = {}
    for path in files:
        try:
            document = json.loads(path.read_text(encoding='utf-8'))
            migrate(document)
            pending[path] = json.dumps(document, ensure_ascii=False, separators=(',', ':')) + '\n'
        except (ValueError, KeyError, TypeError, OSError) as exc:
            parser.error(f'{path}: {exc}')
    for path, data in pending.items():
        with tempfile.TemporaryDirectory(dir=path.parent) as scratch:
            tmp = Path(scratch) / path.name
            tmp.write_text(data, encoding='utf-8')
            tmp.chmod(path.stat().st_mode & 0o777)
            tmp.replace(path)
    print(f'Migrated {len(files)} sessions')


if __name__ == '__main__':
    main()
