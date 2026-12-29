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
            for name in ['idle', 'wave', 'smile', 'turn', 'speak', 'arm']:
                path = Path(root) / f'{name}.motion3.json'
                curves = []
                if name == 'speak':
                    curves = [dict(Target='Model', Id='LipSync')]
                if name == 'arm':
                    curves = [dict(Target='PartOpacity', Id='arm', Segments=[0, 0])]
                path.write_text(json.dumps({'Meta': {'Duration': 30}, 'Curves': curves}))
                motions[name] = path
            groups = import_live2d.motion_groups(motions, 'idle', preview=True)
            self.assertEqual([([name for name, _ in bank], lips) for bank, lips in groups],
                             [(['idle'], False), (['wave', 'smile'], False), (['turn'], False),
                              (['arm'], False), (['speak'], True)])
            groups = import_live2d.motion_groups(motions, 'idle', preview=False)
            self.assertIn(['turn', 'arm'], [[k for k, _ in bank] for bank, _ in groups])

    def test_sdk_decimal_numbers_preserve_strings_and_precision(self):
        from live2d_import.motion import sdk_json
        doc = dict(Id='星 "1e-6"', data=[-1e-6, 1e+20, 9.40561294555664e-05])
        text = sdk_json(doc)
        self.assertEqual(json.loads(text), doc)
        self.assertIn('-0.000001', text)
        self.assertNotIn('e+20', text)
        self.assertNotIn('e-05', text)
        with self.assertRaises(ValueError):
            sdk_json([float('nan')])

    def test_version_zero_requires_verified_stream_and_known_count_pattern(self):
        from live2d_import.motion import normalize
        def motion(version, count):
            return dict(Version=version, Meta=dict(Duration=1, CurveCount=1,
                        TotalSegmentCount=2, TotalPointCount=count),
                        Curves=[dict(Id='x', Target='Parameter',
                                     Segments=[0, 0, 1, .1, 0, .4, 1, .5, 1, 0, 1, 0])])
        doc = motion(0, 8)
        self.assertEqual(normalize(doc), [None])
        self.assertEqual(doc['Version'], 3)
        self.assertEqual(doc['Meta']['TotalPointCount'], 5)
        self.assertEqual(normalize(doc), [None])
        for version, count in ((3, 8), (0, 6), (1, 5)):
            with self.assertRaises(ValueError):
                normalize(motion(version, count))
        with self.assertRaisesRegex(ValueError, 'integer'):
            normalize(motion(3, 5.0))
        doc['Curves'][0]['Segments'].pop()
        with self.assertRaisesRegex(ValueError, 'Parameter/x.*truncated'):
            normalize(doc)

    def test_part_opacity_time_interpolation_and_boundaries(self):
        from live2d_import.motion import opacity_samples
        data = [0, 0, 0, 2/30, 1, 2, 4/30, .3, 3, 6/30, .8]
        self.assertEqual(list(opacity_samples(data, True, 8)), [0, .5, 1, 1, .8, .8, .8, .8])
        cubic = [0, 0, 1, 0, 0, 0, 1, 1, 1]
        self.assertAlmostEqual(list(opacity_samples(cubic, True, 16))[-1], .5)
        # x = u³ and y = 3u² - 2u³
        u = .5**(1/3)
        self.assertAlmostEqual(list(opacity_samples(cubic, False, 16))[-1], 3*u*u-2*u**3, 6)

    def test_idle_selection_without_application_rules(self):
        motions = {'wave': None, 'Idle2': None}
        self.assertEqual(import_live2d.select_idle(motions, None), 'Idle2')
        self.assertEqual(import_live2d.select_idle(motions, 'wave'), 'wave')
        with self.assertRaisesRegex(ValueError, 'unknown motion'):
            import_live2d.select_idle(motions, 'walk')


@unittest.skipIf(np is None, 'optional Live2D import dependencies unavailable')
class GeometryTests(unittest.TestCase):
    def test_constant_opacity_includes_control_points(self):
        from live2d_import.motion import constant_curve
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
            tiles, _ = geometry.make_tiles(core, [path])
            tile = tiles[0]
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
        from live2d_import.motion import recorded_lips
        session = author.session('test', 0)['session']
        self.assertEqual(session['reactions'], [])
        self.assertEqual(session['interaction']['regions'], [])
        self.assertEqual(session['interaction']['eye'], 0)
        for identifier, segments, expected in (
                ('LipSync', [0, 0], True),
                ('ParamMouthOpenY', [0, 0, 0, 1, 0], False),
                ('ParamMouthOpenY', [0, 0, 1, .3, .5, .7, .5, 1, 0], True)):
            self.assertEqual(recorded_lips([dict(Id=identifier, Segments=segments)]), expected)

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

    def test_full_basis_can_fit_peak_error_without_another_direction(self):
        from live2d_import import geometry
        from unittest.mock import patch
        shape = geometry.ShapeBasis((100, 100))
        shape.append(0, np.array([[0, 0], [3, 1]], dtype='f'))
        basis = shape.basis.copy()
        # The least-squares residual (-.12, .36) misses the .34 limit,
        # but moving a little along (3, 1) brings both coordinates inside.
        points = np.array([[0, 0], [2.88, 1.36]], dtype='f')
        with patch.object(geometry, '_MAX_RANK', 1):
            shape.append(2, points)
        np.testing.assert_array_equal(shape.basis, basis)
        times, weights = shape.keys[-1]
        np.testing.assert_array_equal(times, [2, 3])
        np.testing.assert_allclose(weights @ basis, points, atol=.34, rtol=0)

    def test_large_motion_uses_full_precision_before_rejecting_rounding_error(self):
        from live2d_import.geometry import ShapeBasis
        for shift in (4600, 7200, 15000):
            shape = ShapeBasis((100, 100))
            points = np.array([[0, 0], [shift, shift], [1, -1]], dtype='f')
            shape.append(0, points)
            if shift == 15000:
                with self.assertRaisesRegex(ValueError, 'weight rounding error'):
                    shape.encode(np.zeros((1, 2)), np.array([]))
                continue
            data = shape.encode(np.zeros((1, 2)), np.array([]))
            deltas = np.frombuffer(data['deltas'], '<f4').reshape(2, 2)
            origin = np.frombuffer(data['positions'], '<f4')
            np.testing.assert_allclose(origin + unpack_weights(data) @ deltas, points, atol=.1, rtol=0)
            self.assertEqual(data['positions'], shape.encode_shape()['positions'])

    def test_signed_weight_columns_cross_byte_boundaries(self):
        from live2d_import.geometry import pack_weights
        values = np.array([[0, -64, -32768, -1], [0, 63, 32767, 0]], dtype=np.int16)
        widths, packed = pack_weights(values)
        self.assertEqual(widths, [1, 7, 16, 1])
        np.testing.assert_array_equal(unpack_weights(dict(weight_bits=widths, weights=packed)),
                                      values)

    def test_empty_mask_members_and_late_oversized_layer(self):
        from live2d_import import author, geometry
        from PIL import Image
        uv = np.array([[0, 0], [1, 0], [0, 1]], dtype='f')
        face = np.array([[0, 1, 2]])
        core = SimpleNamespace(offsets=[0, 3, 6, 9, 12], flags=[0]*4, textures=np.zeros(4),
                               names=['target', 'source', 'blank', 'large'],
                               masks=[np.array([1, 2]), np.array([2]), [], []],
                               faces=[face, face, [], face], uv=[uv, uv, uv, uv*[512, 1]])
        with tempfile.TemporaryDirectory() as root:
            path = Path(root)/'tiles.png'
            Image.new('RGBA', (8, 8), 'white').save(path)
            tiles, oversized = geometry.make_tiles(core, [path])
        self.assertEqual(oversized, [3])
        xy = np.tile(uv, (2, 4, 1))
        opacity = np.array([[1., 1., 0., 0.]]*2)
        block = xy, opacity, np.zeros_like(opacity)
        bank = author.MotionBank(core, tiles, set(), oversized=oversized)
        bank.append([block])
        self.assertEqual(bank.masks[0], (1,))
        self.assertTrue(all(a == 0 for _, a, _ in bank.states[1]))
        opacity[-1, 3] = 1
        with self.assertRaisesRegex(ValueError, 'large exceeds atlas'):
            bank.append([block])
        opacity[-1, 3] = 0
        core.masks[0] = np.array([3])
        with self.assertRaisesRegex(ValueError, 'missing mask geometry'):
            author.MotionBank(core, tiles, set(), oversized=oversized).append([block])

    def test_inverse_mask_keeps_hidden_source_and_ignores_empty_union(self):
        from live2d_import import author, geometry
        from PIL import Image
        uv = np.array([[0, 0], [1, 0], [0, 1]], dtype='f')
        face = np.array([[0, 1, 2]])
        core = SimpleNamespace(count=3, offsets=[0, 3, 6, 6], flags=[8, 0, 0],
                               masks=[np.array([1, 2]), [], []], faces=[face, face, []])
        tiles = {i: geometry.Tile(Image.new('RGBA', (8, 8)), uv, 'sheet') for i in (0, 1)}
        block = np.tile(uv, (2, 2, 1)), np.array([[1., 0., 0.]]*2), np.zeros((2, 3))
        bank = author.MotionBank(core, tiles, set())
        bank.append([block])
        target, source = bank.finish()['layers']
        self.assertEqual(target['stencil_type'], 100)
        self.assertEqual(target['stencil_composite_mask_layers'], [source['label']])
        self.assertEqual(source['frame_list'][0]['content']['value']['opa']['value'], 0)
        core.masks[0] = np.array([2])
        bank = author.MotionBank(core, tiles, set())
        bank.append([block])
        target, = bank.finish()['layers']
        self.assertEqual(target['label'], 'mesh0')
        self.assertEqual(target['stencil_type'], 0)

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

    def test_single_take_replays_only_after_rank_overflow(self):
        from live2d_import import author, geometry
        from unittest.mock import Mock, patch
        core = SimpleNamespace(offsets=[0, 1], names=['arm'], flags=[0], masks=[np.array([])])
        tiles = {0: SimpleNamespace(image=SimpleNamespace(size=(100, 100)))}
        # Rank one around the first point cannot fit these rows within .34.
        # A line through the middle can. Exercise both sides of a block boundary.
        rows = np.array([[0, .29], [10, .29], [10, -.29], [0, -.29]], dtype='f')
        blocks = [(a[:, None, :], np.ones((2, 1)), np.zeros((2, 1))) for a in np.split(rows, 2)]
        replay = Mock(return_value=blocks)
        bank = author.MotionBank(core, tiles, set())
        with patch.object(geometry, '_MAX_RANK', 1):
            self.assertEqual(bank.append(blocks, replay=replay), (0, 3))
            replay.assert_called_once_with()
            shape = bank.shapes[0]
            self.assertEqual(len(shape.basis), 1)
            np.testing.assert_allclose(shape.origin + shape.keys[0][1] @ shape.basis, rows, atol=.34)
            with self.assertRaises(geometry.RankLimit):
                shape.refit(rows*5)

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
            tiles, _ = geometry.make_tiles(core, [source])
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


@unittest.skipIf(np is None, 'optional Live2D import dependencies unavailable')
class WallpaperTests(unittest.TestCase):
    def test_border_keeps_original_texels_for_bilinear_sampling(self):
        from live2d_import import geometry
        from PIL import Image
        uv = np.array([[0, 1], [1, 1], [0, 0]], dtype='f')
        core = SimpleNamespace(uv=[uv], textures=np.array([0]), flags=[0],
                               faces=[np.array([[0, 1, 2]])])
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)/'sheet.png'
            image = Image.new('RGBA', (16, 16), (30, 50, 70, 255))
            image.putpixel((9, 8), (111, 22, 33, 128))
            image.save(path)
            tiles, _ = geometry.make_tiles(core, [path])
            tile = tiles[0]
            self.assertEqual(tile.image.getpixel((10, 9)), (111, 22, 33, 128))
            self.assertEqual(tile.image.getpixel((14, 14))[3], 0)

    def test_touch_maps_both_hands_and_keeps_motion_across_blocks(self):
        from live2d_import import interactions
        core = SimpleNamespace(names=['L', 'R'], offsets=[0, 3, 6],
                               faces=[np.array([[0, 1, 2]])]*2)
        model = dict(HitAreas=[dict(Name='hand', Id=z) for z in ('R', 'L', 'missing')])
        warnings = set()
        areas = interactions.hit_areas(model, core, warnings)
        self.assertIn('missing', next(iter(warnings)))
        rules = {'reactions': {'hand': [{'motion': 'wave'}, {'motion': 'shake'}]}}
        choices = interactions.reactions(rules, Path('.'), areas, ['wave', 'shake'], 'idle')
        self.assertEqual([r.zones for r in choices], [('R', 'L')]*2)
        tracks = interactions.TouchTracks(core, areas)
        points = np.zeros((4, 6, 2), dtype='f')
        points[:, 3:, 0] = np.arange(4)[:, None]
        list(tracks.capture([(points[:2],), (points[2:],)]))
        moving, still = tracks.regions()
        self.assertEqual(moving['name'], 'R')
        self.assertEqual(moving['variable'], 'phase')
        keys = np.frombuffer(bytes.fromhex(moving['keys']), '>f4').reshape(-1, 7)
        self.assertEqual(keys[-1, :2].tolist(), [3, 3])
        self.assertNotIn('keys', still)

    def test_binding_rejects_bad_inputs(self):
        from live2d_import.interactions import reactions
        for mapping, error in [
                ({'head': [{'motion': 'wave'}]}, 'no matching'),
                ({'hand': [{'motion': 'typo'}]}, 'unknown'),
                ({'hand': [{'motion': 'idle'}]}, 'idle'),
                ({'hand': [{'motion': 'wave', 'audio': 'no-file.wav'}]}, 'missing audio'),
                ({'hand': [{'motion': 'wave', 'label': 'play'}]}, 'duplicate'),
                ({'hand': [{'motion': 'wave', 'label': 'same'}]*2}, 'duplicate')]:
            with self.subTest(mapping=mapping), self.assertRaisesRegex(ValueError, error):
                reactions(dict(reactions=mapping), Path('.'), {'L': ['hand']},
                          ['idle', 'wave'], 'idle')

    def test_action_keeps_idle_and_shares_take_and_long_voice(self):
        from live2d_import import author, interactions
        from unittest.mock import patch
        parts = [author.part('idle', [], 30), author.part('a', [], 56)]
        rules = {'reactions': []}
        audio = Path('voice.ogg')
        bindings = [interactions.Reaction(label, ('face',), 'nod', sound)
                    for label, sound in [('a', audio), ('b', audio), ('c', None)]]
        with patch.object(interactions, 'encode_voice', return_value=('audio/a.flac', 80)) as enc:
            base, variables, timelines = interactions.assemble(
                Path('.'), rules, parts, {'nod': (1, 24, 32)}, bindings)
        enc.assert_called_once()
        self.assertEqual(variables, dict(choice=1, perform=56))
        self.assertEqual(len(base['layers'][0]['frame_list']), 2)
        self.assertEqual([r['duration_ticks'] for r in rules['reactions']], [80, 80, 65])
        for rule, clip in zip(rules['reactions'], timelines[1:]):
            self.assertEqual(clip['loop_end'], -1)
            self.assertEqual(clip['last_time'], rule['duration_ticks'] + 2)
            self.assertEqual(clip['tracks'][0]['keys'][0]['value']['value'], 24)
            self.assertEqual(rule['action']['difference_slots'][3], 'play')
            self.assertEqual(rule['action']['transition'], dict(kind='mesh', ticks=12, curve='smooth'))
            self.assertEqual(rule['recovery']['transition']['ticks'], rule['recovery_ticks'])
            self.assertEqual(rule['recovery_ticks'], 18)
            self.assertEqual(rule['recovery']['difference_slots'][3], 'play')
            self.assertEqual(rule['recovery']['variables'][0]['target'], 0)

    def test_shared_edge_is_continuous_after_fit_and_quantization(self):
        from live2d_import import author, geometry
        from PIL import Image
        uv = [np.array(x, dtype='f') for x in (
            [[0, 0], [1, 0], [0, 1]], [[0, 1], [1, 0], [1, 1]])]
        core = SimpleNamespace(uv=uv, xy=uv, textures=[0, 0], scale=100,
                               faces=[np.array([[0, 1, 2]])]*2, offsets=[0, 3, 6],
                               names=['a', 'b'], flags=[0, 0], masks=[np.array([])]*2)
        tiles = {i: geometry.Tile(Image.new('RGBA', (110, 110)), uv[i], 'sheet')
                 for i in range(2)}
        seams = geometry.seams(core, tiles)
        self.assertEqual(seams[0].members, (0, 1))
        core.textures[1] = 1
        self.assertFalse(geometry.seams(core, tiles))
        core.textures[1] = 0
        core.xy = [uv[0], uv[1]+1]
        self.assertFalse(geometry.seams(core, tiles))
        points = np.tile(np.concatenate(uv)*100, (20, 1, 1))
        t = np.arange(20)
        points[:, [2, 3], 0] += (np.sin(t*.8)*5)[:, None]
        points[:, 3, 0] += .0001
        points[:, 5, 1] += t**2
        bank = author.MotionBank(core, tiles, set(), seams)
        bank.append([(points, np.ones((20, 2)), np.array([[0, 1]]*20))])
        meshes = [layer['morph'] for layer in bank.finish()['layers']]
        self.assertEqual(meshes[0]['times'], meshes[1]['times'])

        def poses(mesh):
            origin = np.frombuffer(mesh['positions'], '<f4').reshape(3, 2)
            basis = np.frombuffer(mesh['deltas'], '<f4').reshape(3, -1, 2)
            return origin + np.einsum('kr,vrd->kvd', unpack_weights(mesh), basis)

        left, right = map(poses, meshes)
        np.testing.assert_array_equal(left[:, [2, 1]], right[:, [0, 1]])
        self.assertGreater(np.ptp(right[:, 2, 1]), 350)

    def test_stitched_tracking_does_not_inherit_unrelated_near_match(self):
        from live2d_import import author, tracking
        sprites = [dict(author.layer(i, f'mesh{i}', []), morph={}) for i in range(3)]
        take = author.part('base', sprites, 1)
        rig = tracking.Tracking(stitched={1, 2}, offsets={
            i: {'body_UD': {1: (x, 0, 0)}} for i, x in enumerate([1.01, 1., 1.])})
        author.bind_tracking(take, rig, False)
        self.assertEqual([[child['label'] for child in layer['children']] for layer in take['layers']],
                         [['mesh0'], ['mesh1', 'mesh2']])

    def test_ellipse_requires_unique_name_and_positive_radii(self):
        from live2d_import.interactions import ellipses
        entry = dict(center=[10, -12], radius=[44, 25])
        config = dict(ellipses={'badge': entry})
        self.assertEqual(ellipses(config, {}), [dict(name='badge', **entry)])
        with self.assertRaisesRegex(ValueError, 'unique name'):
            ellipses(config, {'HitArea': ['badge']})
        entry['radius'][0] = 0
        with self.assertRaisesRegex(ValueError, 'positive'):
            ellipses(config, {})

    def sampler_fixture(self):
        # Exercise the real sampler loop without installing or shipping the SDK.
        import importlib.util
        from unittest.mock import patch
        path = Path(import_live2d.__file__).parent/'live2d_import'/'cubism.py'
        spec = importlib.util.spec_from_file_location('live2d_import.test_sampler', path)
        cubism = importlib.util.module_from_spec(spec)

        class Actor:
            def LoadModelJson(self, path, use_motions):
                self.value = 0

            def GetParamIds(self):
                return ['x']

            def LoadExtraMotion(self, group, path):
                return 0

            def StartMotion(self, group, index):
                pass

            def IsMotionFinished(self):
                return False

            def UpdateMotion(self, seconds):
                self.value += 1

            def UpdatePhysics(self, seconds):
                pass

            def GetParamValueByIndex(self, i):
                return self.value

        class Core:
            parameters = ['x']
            parts = {'arm': 0}
            part_opacity = np.ones(1)
            values = np.array([0.], dtype='f')
            count = 1
            offsets = [0, 1]
            scale = 1

            def update(self):
                x = self.values[0]
                self.xy = [np.array([[x, x*x]], dtype='f')]
                self.opacity, self.order = [self.part_opacity[0]], [int(x)]

        with patch.dict(sys.modules, live2d=SimpleNamespace(Model=Actor)):
            spec.loader.exec_module(cubism)
        return cubism, Actor, Core

    def test_drawable_visibility_overrides_stale_opacity_across_blinks(self):
        cubism, _, Core = self.sampler_fixture()

        class Rig(Core):
            opacity = cubism.Core.opacity
            _opacity = np.array([.75], dtype='f')
            _dynamic_flags = np.zeros(1, dtype='B')

            def update(self):
                self.xy = [np.array([[0, 0]], dtype='f')]
                self.order = [0]
                self._dynamic_flags[0] = next(self.flags)

        rig = Rig()
        # Hidden, visible, hidden with change bits set, then visible again.
        rig.flags = iter([0, 3, 2, 1])
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            path = folder/'blink.motion3.json'
            path.write_text(json.dumps(dict(
                Version=3, Meta=dict(Duration=.1, CurveCount=1, TotalSegmentCount=1,
                                     TotalPointCount=2),
                Curves=[dict(Target='Parameter', Id='x', Segments=[0, 0, 0, .1, 1])])))
            (_, opacity, _), = cubism.blocks(rig, path, path, folder, set())
        np.testing.assert_array_equal(opacity[:, 0], [0, .75, 0, .75])
        self.assertEqual(rig._opacity[0], .75)

    def test_idle_overlap_respects_source_loop_and_reaction_boundaries(self):
        cubism, _, Core = self.sampler_fixture()

        class Rig(Core):
            canvas = (1000, 1000)
            scale = np.array([1, -1])
            order = np.array([0])

            def update(self):
                self.xy = [np.array([[self.values[0], 0]], dtype='f')]
                self.opacity = np.ones(1)

        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            path = folder/'a.motion3.json'
            doc = dict(Version=3, Meta=dict(Duration=8, CurveCount=2, TotalSegmentCount=2,
                                            TotalPointCount=4, Loop=True),
                       Curves=[dict(Target='Parameter', Id='x', Segments=[0, 0, 0, 8, 1]),
                               dict(Target='PartOpacity', Id='arm', Segments=[0, 0, 0, 8, 0])])

            def sample(idle):
                path.write_text(json.dumps(doc))
                warnings = set()
                block, = cubism.blocks(Rig(), path, path, folder, warnings, idle=idle)
                return block[0][:, 0, 0], warnings

            raw, warnings = sample(False)
            self.assertFalse(warnings)
            self.assertEqual(len(raw), 241)
            loop, warnings = sample(True)
            self.assertTrue(any('blended over 45' in s for s in warnings))
            np.testing.assert_array_equal(loop[:-45], raw[45:-45])
            self.assertEqual(loop[-1], loop[0])
            self.assertLess(np.max(np.abs(np.diff(loop))), 8)
            doc['Meta']['Loop'] = False
            np.testing.assert_array_equal(sample(True)[0], raw)
            doc['Meta']['Loop'] = True
            doc['Curves'][1]['Segments'][-1] = 1
            unchanged, warnings = sample(True)
            np.testing.assert_array_equal(unchanged, raw)
            self.assertTrue(any('animated part opacity' in s for s in warnings))

    def test_idle_detector_ignores_hidden_motion_and_preserves_discrete_switches(self):
        cubism, _, Core = self.sampler_fixture()

        class Rig(Core):
            canvas = (1000, 1000)
            scale = np.array([1, -1])
            offsets = [0, 1, 2]
            opacity = np.array([1, 0])

            def update(self):
                x = self.values[0]
                self.xy = [np.array([[x, 0]]), np.array([[x*100, 0]])]
                self.order = np.array([int(x > 10), 0])

        rig = Rig()
        # A normal one-step wrap is larger than one pixel but within local speed.
        regular = np.zeros((25, 1), dtype='f')
        regular[-2:] = [[6], [3]]
        np.testing.assert_array_equal(
            cubism.close_idle(rig, regular.copy(), Path('test'), set()), regular)
        for delta in (0, .5, 30):
            poses = np.zeros((25, 1), dtype='f')
            poses[-2:] = delta
            warnings = set()
            result = cubism.close_idle(rig, poses.copy(), Path('test'), warnings)
            np.testing.assert_array_equal(result, poses)
            self.assertEqual(bool(warnings), delta == 30)

    def test_idle_faint_fade_primes_lazy_mesh_but_keeps_hard_switch(self):
        cubism, _, Core = self.sampler_fixture()

        class Rig(Core):
            canvas = (1000, 1000)
            scale = np.array([1, -1])
            offsets = [0, 1, 2, 3]
            order = np.arange(3)
            activated = False
            strength = .1

            def update(self):
                x = self.values[0]
                self.activated |= bool(x == 3)
                self.xy = [np.array([[v, 0]]) for v in (x, x, int(self.activated))]
                self.opacity = np.array([1, self.strength if x else 0, float(self.activated)])

        poses = np.zeros((25, 1), dtype='f')
        poses[12] = 3
        poses[-2:] = 8
        rig = Rig()
        rig.strength = 1
        np.testing.assert_array_equal(
            cubism.close_idle(rig, poses.copy(), Path('test'), set()), poses)
        self.assertFalse(rig.activated)
        rig.strength = .1
        loop = cubism.close_idle(rig, poses.copy(), Path('test'), set())
        self.assertTrue(rig.activated)
        self.assertLess(len(loop), len(poses))
        np.testing.assert_array_equal(loop[0], loop[-1])

    def test_sampler_ends_on_source_motion_without_baked_return(self):
        from unittest.mock import patch
        cubism, Actor, Core = self.sampler_fixture()
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            path = folder/'wave.motion3.json'
            doc = dict(Version=3, Meta=dict(Duration=256/30, CurveCount=2, TotalSegmentCount=2,
                                            TotalPointCount=4),
                       Curves=[dict(Target='Parameter', Id='x', Segments=[0, 0, 0, 256/30, 1]),
                               dict(Target='PartOpacity', Id='arm', Segments=[0, 1, 0, 256/30, 0])])
            path.write_text(json.dumps(doc))
            rig = dict(FileReferences=dict(Moc='角色.moc3', Textures=['atlas.png'],
                                           Motions={'idle': [{'File': 'broken.motion3.json'}]}))
            sanitized = cubism.actor_model(folder/'actor.model3.json', rig, folder)
            files = json.loads(sanitized.read_text())['FileReferences']
            self.assertEqual(files, dict(Moc='角色.moc3', Textures=['atlas.png']))
            self.assertIn('角色.moc3', sanitized.read_text())
            raw, tail = cubism.blocks(Core(), path, path, folder, set())
            self.assertEqual(raw[0][-1, 0, 0], 256)
            self.assertEqual(len(tail[0]), 1)
            np.testing.assert_array_equal(tail[0][0, 0], [257, 257**2])
            self.assertEqual(tail[2][0, 0], 257)

            self.assertEqual(raw[1][128, 0], .5)
            self.assertEqual(tail[1][0, 0], 0)
            rest, = cubism.blocks(Core(), path, None, folder, set())
            self.assertEqual(rest[1][0, 0], 1)
            with patch.object(Actor, 'IsMotionFinished', return_value=True):
                with self.assertRaisesRegex(ValueError, 'SDK failed to start'):
                    list(cubism.blocks(Core(), path, path, folder, set()))
            with patch.object(Actor, 'UpdateMotion', return_value=None):
                warnings = set()
                list(cubism.blocks(Core(), path, path, folder, warnings))
                self.assertTrue(any('stayed constant' in msg for msg in warnings))
