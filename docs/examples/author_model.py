"""Build a synthetic schema 6 rig with a hinged ear and a flexible tail."""
import argparse
import json
import math
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from model_container import write_model
from reference_capture.synthetic_model import png_rgba


def field(value=None):
    return {"state": 0} if value is None else {"state": 2, "value": value}


# name -> atlas left, top, width, height, RGBA. Keep padding between icons.
TILES = {
    "head": (2, 2, 80, 72, (66, 99, 159, 255)),
    "ear": (90, 2, 20, 40, (253, 168, 113, 255)),
    "tail": (2, 82, 108, 16, (61, 183, 164, 255)),
}


def atlas():
    pixels = bytearray(128 * 128 * 4)
    icons = {}
    for name, (left, top, width, height, color) in TILES.items():
        for row in range(top, top + height):
            offset = 4 * (128 * row + left)
            pixels[offset:offset + 4 * width] = bytes(color) * width
        icons["sheet/" + name] = dict(texture="sheet", width=width, height=height,
                                      left=left, top=top, origin_x=0, origin_y=0,
                                      zorder=0, attr=1)
    return png_rgba(128, 128, pixels), icons


def ear(t):
    # Rotate a top-left-origin sprite around its bottom center at (-44, -28).
    angle = 24 * t
    rad = math.radians(angle)
    x = -44 - (10 * math.cos(rad) - 40 * math.sin(rad))
    y = -28 - (10 * math.sin(rad) + 40 * math.cos(rad))
    return dict(coord=[x, y, 0], angle=angle)


def tail(t):
    # Cubic Bernstein coefficients for u squared. Root position and tangent stay fixed.
    bp = []
    for row in range(4):
        for col, weight in enumerate((0, 0, 1 / 3, 1)):
            bp.extend([col / 3, row / 3 + 24 * t * weight / 16])
    return dict(coord=[-2, 12, 0], mesh=dict(bp=field(bp), cc=field()))


def layer(index, name, pose, variable=None, division=0):
    parameters = []
    if variable:
        parameters.append(dict(id=variable, range_begin=-1, range_end=1,
                               enabled=True, division=120, discretization=0))
    frames = []
    for time in (range(0, 121, 15) if variable else [0]):
        values = dict(src="sheet", icon=name, opa=255, **pose(time / 60 - 1))
        fields = "angle bm color coord flip icon mask mesh motion opa ox oy src zx zy"
        content = {key: field(values.get(key)) for key in fields.split()}
        frames.append(dict(time=time, type=3, content=field(content)))
    return dict(label=name, original_index=index, type=0, coordinate=0, export_self=0,
                ground_correction=0, inherit_mask=0x20007fc, join_target=1, mesh_combine=0,
                mesh_division=division, mesh_sync_child_mask=0, mesh_transform=int(division > 0),
                motion_independent_layer_inherit=0, obj_tri_priority=2, transform_order=[0, 3, 2, 1],
                parameter=parameters, parameterize=field(0 if variable else None),
                frame_list=frames, shape=field(), stencil_type=0,
                stencil_composite_mask_layers=[], children=[])


def timeline(label, variable, points, loop):
    # Each key targets the value at the end of its interval.
    keys = [dict(time=start, type=2, value=field(target), easing=field(0.0))
            for (start, _), (_, target) in zip(points, points[1:])]
    end = points[-1][0]
    keys.append(dict(time=end, type=0, value=field(), easing=field()))
    return dict(label=label, diff=1, last_time=end, loop_begin=0 if loop else -1,
                loop_end=end if loop else -1, tracks=[dict(label=variable, keys=keys)])


def model(icons):
    layers = [layer(0, "ear", ear, "earTurn"),
              layer(1, "tail", tail, "tailBend", division=16),
              layer(2, "head", lambda _: dict(coord=[-60, -36, 1]))]
    part = dict(group="demo", name="base", type=0, parameter=[], parameterize=field(),
                last_time=121, loop_time=-1, priority=[], layers=layers,
                layer_index_map={node["label"]: i for i, node in enumerate(layers)})
    names = ["earTurn", "tailBend"]
    controls = [dict(kind=0, variable=name, enabled=True, talk_variable="", options=[],
                     edges=[], junctions=[], begin_frame=0, end_frame=0, blink_enabled=False,
                     blink_frames=0, blink_interval_min=0, blink_interval_max=0) for name in names]
    clips = [timeline("idle", "tailBend", [(0, 0), (30, 1), (90, -1), (120, 0)], True),
             timeline("twitch", "earTurn", [(0, 0), (10, 1), (22, -0.5), (36, 0)], False)]
    frames = [f for node in layers for f in node["frame_list"]]
    return dict(author_scale=field(1), base_group="demo", base_motion="base", parts=[part],
                parts_order=[], textures=[dict(name="sheet", path="textures/0.png",
                                               format="RGBA8", width=128, height=128)],
                icons=icons, total_layers=len(layers), total_frames=len(frames),
                bp_nonnull=sum(f["content"]["value"]["mesh"]["state"] == 2 for f in frames),
                cc_nonnull=0, spec="ems", version=3.03, mirror=False, mirrored_parameters=[],
                screen_width=256, screen_height=256, screen_origin_x=0, screen_origin_y=0,
                instant_variables=[], chain_controls=[], spring_controls=[], timelines=clips,
                paired_clamps=[], variables=[dict(label=n, frames=[[-1, "min"], [0, "rest"],
                                                                   [1, "max"]]) for n in names],
                variable_controls=controls)


def action(name):
    return dict(main_timeline="", difference_slots=[name, "", "", "idle", "", ""], variables=[])


def main(out):
    png, icons = atlas()
    regions = dict(head=dict(center=[-20, 0], radius=[40, 36]),
                   eye=None, face=None, bust=None, pant=None)
    reaction = dict(label="twitch", zones=["head"], action=action("twitch"), recovery=action(""),
                    beats=[], audio_path="", duration_ticks=36, recovery_ticks=12)
    session = dict(model="demo", interaction=dict(eye=None, regions=regions),
                   idle_timeline="idle", talk_max=5, reactions=[reaction])
    out.mkdir(parents=True, exist_ok=False)
    (out / "textures").mkdir()
    (out / "textures/0.png").write_bytes(png)
    write_model(out / "model.nkm", dict(schema=6, model=model(icons)))
    document = dict(schema="nekomote.session", version=1, session=session)
    (out / "session.nks.json").write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="new model directory")
    main(parser.parse_args().output)
