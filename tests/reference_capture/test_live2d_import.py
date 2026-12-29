"""Test motion discovery without the SDK and exercise geometry with optional offline deps."""
from pathlib import Path
import json
import sys
import tempfile
import unittest
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import import_live2d
from model_container import read_model

try:
    import numpy as np
    import msgpack
    import PIL
except ImportError:
    np = None


def unpack_weights(mesh):
    widths = mesh['weight_bits']
    size = (sum(widths) + 7) // 8
    raw = mesh['weights']
    assert raw[-2:] == bytes(2)
    rows = []
    for start in range(0, len(raw)-2, size):
        value = int.from_bytes(raw[start:start+size], 'little')
        row = []
        for width in widths:
            x = value % (1 << width)
            row.append(x if x < 1 << (width-1) else x - (1 << width))
            value >>= width
        rows.append(row)
    return np.array(rows)


class DiscoveryTests(unittest.TestCase):
    def test_touch_track_migration_keeps_time_and_signed_coordinates(self):
        from pack_dynamic_assets import convert_session
        with tempfile.TemporaryDirectory() as temp:
            src, dst = Path(temp)/'source.json', Path(temp)/'packed.json'
            mesh = dict(vertices=[[0, 0], [1, 0], [0, 1]], variable='phase',
                        keys=[[1, [[-2, 0], [1, 0], [0, 1]]]])
            doc = dict(schema='nekomote.session', version=2,
                       session=dict(interaction=dict(regions=[mesh])))
            src.write_text(json.dumps(doc))
            convert_session(src, dst)
            mesh['keys'] = '3f800000c0000000000000003f80000000000000000000003f800000'
            self.assertEqual(json.loads(dst.read_text()), doc)
            convert_session(dst, Path(temp)/'again')
            self.assertFalse((Path(temp)/'again').exists())

    def test_model_list_and_external_override(self):
        with tempfile.TemporaryDirectory() as root:
            folder = Path(root)
            model = folder / 'example.model3.json'
            model.write_text(json.dumps({'FileReferences': {
                'Motions': {'Idle': [{'File': 'idle.motion3.json'}]}}}))
            (folder / 'idle.motion3.json').touch()
            external = folder / 'external'
            external.mkdir()
            path = external / 'pose.motion3.json'
            path.touch()
            self.assertEqual(list(import_live2d.discover(model, None)[1]), ['idle'])
            self.assertEqual(import_live2d.discover(model, external)[1], {'pose': path})
            (external / 'more').mkdir()
            (external / 'more' / path.name).touch()
            with self.assertRaisesRegex(ValueError, 'duplicate motion'):
                import_live2d.discover(model, external)

    def test_preview_groups_keep_idle_separate_and_respect_lip_tracks(self):
        with tempfile.TemporaryDirectory() as root:
            motions = {}
            for name in ['idle', 'wave', 'smile', 'turn', 'speak']:
                path = Path(root) / f'{name}.motion3.json'
                path.write_text(json.dumps({'Meta': {'Duration': 30}}))
                motions[name] = path
            groups = import_live2d.motion_groups(motions, 'idle', lambda p: p == motions['speak'])
            self.assertEqual([([name for name, _ in bank], lips) for bank, lips in groups],
                             [(['idle'], False), (['wave', 'smile'], False), (['turn'], False),
                              (['speak'], True)])

    def test_idle_selection_without_application_rules(self):
        motions = {'wave': None, 'Idle2': None}
        self.assertEqual(import_live2d.select_idle(motions, None), 'Idle2')
        self.assertEqual(import_live2d.select_idle(motions, 'wave'), 'wave')
        with self.assertRaisesRegex(ValueError, 'unknown motion'):
            import_live2d.select_idle(motions, 'walk')


@unittest.skipIf(np is None, 'optional Live2D import dependencies unavailable')
class GeometryTests(unittest.TestCase):
    def test_constant_opacity_includes_control_points(self):
        from live2d_import.author import constant_curve
        self.assertEqual(constant_curve([0, 1, 0, 1, 1, 1, 1.2, 1, 1.5, 1, 2, 1]), 1)
        self.assertEqual(constant_curve([0, 0]), 0)
        self.assertIsNone(constant_curve([0, 1, 1, .2, 0, .6, 1, 1, 1]))
        self.assertIsNone(constant_curve([0, 1, 3, 1, .5]))
        for data in ([0], [0, 1, 0, 2], [0, 1, 4, 1, 1]):
            with self.assertRaises(ValueError):
                constant_curve(data)

    def test_uv_overshoot_extends_edge_without_moving_vertices(self):
        from live2d_import import geometry
        from PIL import Image
        uv = np.array([[-.5, 1], [1, 1], [-.5, 0]])
        core = SimpleNamespace(textures=np.array([0]), flags=[0], names=['test'],
                               uv=[uv], faces=[np.array([[0, 1, 2]])])
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / 'atlas.png'
            Image.new('RGBA', (8, 8), (10, 20, 30, 255)).save(path)
            tile = geometry.make_tiles(core, [path])[0]
            self.assertEqual(tile.image.getpixel((2, 2)), (10, 20, 30, 255))
            np.testing.assert_allclose(tile.uv * tile.image.size, [[1, 1], [13, 1], [1, 9]])
            uv[0, 0] = -1000
            with self.assertRaisesRegex(ValueError, 'UV outside'):
                geometry.make_tiles(core, [path])

    def test_simplification_uses_local_offsets_and_strict_threshold(self):
        from live2d_import.geometry import simplify

        points = np.array([[0, 0], [1, 1], [2, 2], [3, 1], [4, 0], [5, 1], [6, 2]], dtype='f')
        original = points.copy()
        np.testing.assert_array_equal(simplify(points, .1), [0, 2, 4, 6])
        np.testing.assert_array_equal(simplify(points[1:4], 1), [0, 2])
        np.testing.assert_array_equal(simplify(points[:1], .1), [0])
        np.testing.assert_array_equal(points, original)

    def test_tracking_axes_and_restore(self):
        from live2d_import import tracking

        class FakeCore:
            parameters = ['ParamEyeBallX', 'ParamEyeBallY', 'ParamOther']
            values = np.array([0., 0., 7.])
            minimum = np.array([-1., -1., 0.])
            maximum = np.array([1., 1., 10.])
            scale = np.array([10., -10.])
            opacity = np.array([1., 1.])
            canvas = [200, 400]

            def update(self):
                self.xy = [np.array([[0, -4], [2, -6]]) + self.values[:2],
                           np.array([[0, -7], [1, -8]])]

        core = FakeCore()
        core.update()
        rig = tracking.measure(core, [0, 1])
        self.assertEqual(rig.eye, 50)
        self.assertNotIn(1, rig.offsets)
        self.assertGreater(rig.offsets[0]['face_eye_LR'][1][0], 0)
        self.assertGreater(rig.offsets[0]['face_eye_UD'][1][1], 0)
        self.assertLess(rig.offsets[0]['face_eye_UD'][-1][1], 0)
        np.testing.assert_equal(core.values, [0, 0, 7])
        np.testing.assert_equal(core.xy[0], [[0, -4], [2, -6]])

    def test_recorded_lips_and_no_inferred_touch(self):
        from live2d_import import author
        session = author.session('test', 0)['session']
        self.assertEqual(session['reactions'], [])
        self.assertEqual(session['interaction']['regions'], [])
        self.assertEqual(session['interaction']['eye'], 0)
        with tempfile.TemporaryDirectory() as root:
            motion = Path(root) / 'wave.motion3.json'
            for identifier, segments, expected in (
                    ('LipSync', [0, 0], True),
                    ('ParamMouthOpenY', [0, 0, 0, 1, 0], False),
                    ('ParamMouthOpenY', [0, 0, 1, .3, .5, .7, .5, 1, 0], True)):
                motion.write_text(json.dumps({'Curves': [{'Id': identifier, 'Segments': segments}]}))
                self.assertEqual(author.recorded_lips(motion), expected)

    def test_tracking_respects_stencil_and_recorded_mouth(self):
        from live2d_import import author, tracking
        rig = tracking.Tracking(eye=0, offsets={
            3: {'head_LR': {1: (2, 0, 0)}},
            4: {'face_eye_LR': {-1: (-3, 0, 0)}, 'face_talk': {1: (0, 2, 0)}}})
        for recorded in (False, True):
            source = dict(author.layer(3, 'white', []), morph={})
            pupil = dict(author.layer(4, 'pupil', []), morph={})
            stencil = author.layer(5, 'clip', [])
            stencil.update(type=12, children=[pupil], stencil_composite_mask_layers=['white'])
            take = author.part('base', [source, stencil], 2)
            author.bind_tracking(take, rig, recorded)
            wrapper, mask = take['layers']
            self.assertEqual(wrapper['children'][0]['label'], mask['stencil_composite_mask_layers'][0])
            self.assertEqual(mask['type'], 12)
            offset = mask['children'][0]
            if not recorded:
                self.assertEqual(offset['parameter'][0]['id'], 'face_talk')
                offset = offset['children'][0]
            self.assertEqual(offset['parameter'][0]['id'], 'face_eye_LR')
            self.assertIs(offset['children'][0], pupil)
            coords = [f['content']['value']['coord']['value'] for f in offset['frame_list']]
            self.assertEqual(coords, [[-3, 0, 0], [0, 0, 0], [0, 0, 0]])

    def test_shape_basis_reuses_directions_and_preserves_sparse_detail(self):
        from live2d_import.geometry import ShapeBasis
        shape = ShapeBasis((200, 140))
        uv = np.array([[0, 0], [0, 1], [1, 0]], dtype='f')
        axes = np.array([[[0, 0], [0, 0], [0, 50]], [[10, 0], [10, 0], [10, 0]]], dtype='f')
        a = uv + np.linspace(0, 1, 25, dtype='f')[:, None, None] * axes[0]
        b = a[::-1] + axes[1]
        b[12] += axes[0]
        shape.append(0, a)
        shape.append(25, b)
        shape.append(50, a)
        data = shape.encode(uv, np.arange(3))
        self.assertEqual(data['rank'], 2)
        times = np.frombuffer(data['times'], '<u4')
        self.assertLess(len(times), 15)
        self.assertTrue(set((0, 24, 25, 37, 49, 50, 74)).issubset(times))
        deltas = np.frombuffer(data['deltas'], '<f4').reshape(3, 2, 2)
        values = unpack_weights(data)
        weights = np.stack([np.interp(np.arange(75), times, v) for v in values.T])
        restored = uv + np.einsum('kt,vkc->tvc', weights, deltas)
        np.testing.assert_allclose(restored, np.concatenate((a, b, a)), atol=.1)

    def test_signed_weight_columns_cross_byte_boundaries(self):
        from live2d_import.geometry import pack_weights
        values = np.array([[0, -64, -32768, -1], [0, 63, 32767, 0]], dtype=np.int16)
        widths, packed = pack_weights(values)
        self.assertEqual(widths, [1, 7, 16, 1])
        np.testing.assert_array_equal(unpack_weights(dict(weight_bits=widths, weights=packed)),
                                      values)

    def test_rank_limit_rolls_back_only_the_incomplete_take(self):
        from live2d_import import author, geometry
        from unittest.mock import patch
        from PIL import Image
        core = SimpleNamespace(offsets=[0, 3], names=['arm'], flags=[0],
                               masks=[np.array([])], faces=[np.array([[0, 1, 2]])])
        uv = np.array([[0, 0], [1, 0], [0, 1]], dtype='f')
        tiles = {0: geometry.Tile(Image.new('RGBA', (20, 20)), uv, 'sheet')}

        def block(dx, dy, depth):
            xy = np.stack([uv, uv + [dx, dy]]).astype('f')
            return xy, np.ones((2, 1)), np.full((2, 1), depth)

        first = block(2, 0, 0)
        second = [block(3, 0, 1), block(0, 3, 2)]
        bank = author.MotionBank(core, tiles, set())
        bank.append([first])
        expected = bank.finish()
        with patch.object(geometry, '_MAX_RANK', 1):
            with self.assertRaisesRegex(geometry.RankLimit, 'arm at 4'):
                bank.append(second)
        self.assertEqual(bank.end, 2)
        self.assertEqual(bank.finish(), expected)
        self.assertEqual(bank.append(second), (2, 3))

    def test_static_mesh_has_no_animation_payload(self):
        from live2d_import.geometry import ShapeBasis
        shape = ShapeBasis((64, 64))
        points = np.zeros((100, 3, 2), dtype='f')
        shape.append(0, points)
        record = shape.encode(points[0], np.arange(3))
        self.assertEqual(record['rank'], 0)
        for key in ['times', 'weights', 'deltas']:
            self.assertEqual(record[key], b'')

    def test_bank_isolates_hidden_takes_and_preserves_depth_and_mask_sources(self):
        from live2d_import import author, geometry
        from PIL import Image
        uv = np.array([[0, 0], [1, 0], [0, 1]], dtype='f')
        core = SimpleNamespace(count=2, offsets=[0, 3, 6], names=['a', 'b'],
                               faces=[np.array([[0, 1, 2]])]*2,
                               flags=[4, 4], masks=[np.array([]), np.array([0])])
        tiles = {i: geometry.Tile(Image.new('RGBA', (20, 20)), uv, 'sheet') for i in range(2)}
        bank = author.MotionBank(core, tiles, set())
        points = np.zeros((4, 6, 2), dtype='f')
        points[1, 1, 0] = 12
        alpha = np.array([[0, 1]]*4)
        depth = np.array([[0, 1], [0, 1], [0, 3], [0, 3]])
        self.assertEqual(bank.append([(points, alpha, depth)]), (0, 3))
        self.assertEqual(bank.append([(points, 1-alpha, depth)]), (4, 3))
        self.assertEqual(bank.append([(points, alpha, depth)]), (8, 3))
        source, stencil = bank.finish()['layers']
        self.assertIn(1, np.frombuffer(source['morph']['times'], '<u4'))
        frames = stencil['children'][0]['frame_list']
        def state(frame):
            c = frame['content']['value']
            return frame['time'], c['opa']['value'], c['coord']['value'][2]
        states = [state(f) for f in frames]
        for expected in [(1, 255, 1), (2, 255, 3), (4, 0, 3), (7, 0, 3), (8, 255, 1)]:
            self.assertIn(expected, states)
        track = author.timeline('clip', 'phase', 3, 8)['tracks'][0]
        self.assertEqual([k['value']['value'] for k in track['keys'][:2]], [8, 11])

    def test_tracking_shares_only_adjacent_outer_transforms(self):
        from live2d_import import author, tracking
        sprites = [dict(author.layer(i, f'mesh{i}', []), morph={}) for i in range(4)]
        rig = tracking.Tracking(offsets={
            i: {'head_LR': {1: (i, 0, 0)}, 'body_LR': {1: (x, 0, 0)}}
            for i, x in enumerate([1, 1.015, 1.03, 1])})
        take = author.part('base', list(sprites), 2)
        author.bind_tracking(take, rig, False)
        # Adjacent rounding must not accumulate, and the last sibling must
        # not move ahead of the distinct transform just before it.
        self.assertEqual([len(root['children']) for root in take['layers']], [2, 1, 1])
        leaves = [inner['children'][0] for root in take['layers'] for inner in root['children']]
        self.assertEqual(leaves, sprites)

    def test_mesh_mask_and_motion_container(self):
        from live2d_import import author, geometry
        from PIL import Image
        with tempfile.TemporaryDirectory() as root:
            folder = Path(root)
            source = folder / 'source.png'
            Image.new('RGBA', (16, 16), 'red').save(source)
            uv = np.array([[0, 0], [1, 0], [0, 1]], dtype='f')
            core = SimpleNamespace(count=2, offsets=[0, 3, 6], textures=np.array([0, 0]),
                                   faces=[np.array([[0, 1, 2]])]*2, uv=[uv]*2,
                                   flags=[4, 4], masks=[np.array([]), np.array([0])])
            tiles = geometry.make_tiles(core, [source])
            self.assertEqual(tiles[0].image.getpixel((14, 3))[3], 0)
            self.assertEqual(tiles[0].image.getpixel((3, 14))[3], 255)
            sheets = geometry.atlas(tiles, folder)
            xy = np.vstack([uv, uv])
            samples = np.stack([xy, xy+2]), np.ones((2, 2)), np.array([[0, 1], [0, 1]])
            bank = author.MotionBank(core, tiles, set())
            bank.append([samples])
            take = bank.finish()
            path = folder / 'model.nkm'
            stats = author.save(path, [16, 16], sheets, take)
            self.assertEqual(stats['mesh_keys'], 4)
            self.assertEqual(stats['bytes'], path.stat().st_size)
            result = read_model(path)
            self.assertEqual(result['schema'], 6)
            mask = result['model']['parts'][0]['layers'][1]
            self.assertEqual(mask['stencil_composite_mask_layers'], ['mesh0'])
            self.assertEqual(mask['children'][0]['label'], 'mesh1')
            mesh = mask['children'][0]['morph']
            self.assertEqual(np.frombuffer(mesh['indices'], '<u4').tolist(), [0, 1, 2])
            self.assertEqual(mesh['rank'], 1)
            self.assertEqual(unpack_weights(mesh).shape, (2, 1))
            self.assertEqual(result['model']['timelines'][0]['loop_end'], 2)
