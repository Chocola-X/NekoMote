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


class DiscoveryTests(unittest.TestCase):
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

    def test_idle_selection_without_application_rules(self):
        motions = {'wave': None, 'Idle2': None}
        self.assertEqual(import_live2d.select_idle(motions, None), 'Idle2')
        self.assertEqual(import_live2d.select_idle(motions, 'wave'), 'wave')
        with self.assertRaisesRegex(ValueError, 'unknown motion'):
            import_live2d.select_idle(motions, 'walk')


@unittest.skipIf(np is None, 'optional Live2D import dependencies unavailable')
class GeometryTests(unittest.TestCase):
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
        self.assertTrue(all(r is None for r in session['interaction']['regions'].values()))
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
            source = author.layer(3, 'white', [], division=8)
            pupil = author.layer(4, 'pupil', [], division=8)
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

    def test_affine_and_peak(self):
        from live2d_import.geometry import fit, simplify
        corners = np.array([[0, 0], [1, 0], [0, 1], [1, 1]])
        world = corners * [30, -15] + [5, 20]
        controls = fit(corners) @ world
        np.testing.assert_allclose(controls[[0, 3, 12, 15]], world, atol=1e-4)
        np.testing.assert_allclose(controls[5], [15, 15], atol=1e-4)
        points = np.array([[0], [1], [2], [1], [0]], dtype='f')
        self.assertEqual(simplify(points, 0.01).tolist(), [0, 2, 4])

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
            take = author.compile_take(core, tiles, samples, set())
            path = folder / 'model.nkm'
            author.save(path, [16, 16], sheets, take)
            result = read_model(path)
            self.assertEqual(result['schema'], 6)
            mask = result['model']['parts'][0]['layers'][1]
            self.assertEqual(mask['stencil_composite_mask_layers'], ['mesh0'])
            self.assertEqual(mask['children'][0]['label'], 'mesh1')
            self.assertEqual(result['model']['timelines'][0]['loop_end'], 2)
