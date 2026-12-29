"""V1 reference oracle op-drawing coverage: all eight ops draw through base semantics."""
import json
import shutil
import sys
import unittest
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "spec" / "conformance" / "v1" / "tools"))
sys.path.insert(0, str(ROOT / "compiler" / "python"))

import compiler_render_ref as v1  # noqa: E402
import pxl_render_ref as base  # noqa: E402

PALETTE4 = ["FF0000FF", "00FF00FF", "0000FFFF", "FFFFFFFF"]


def _workdir():
    root = ROOT / "tests" / "_tmp"
    root.mkdir(parents=True, exist_ok=True)
    work = root / ("v1_oracle_ops_" + uuid.uuid4().hex)
    work.mkdir()
    return work


def _doc(palette, ops, width=2, height=2, encoding=None, sprites=None, assets=None):
    if encoding is None:
        encoding = "char" if len(palette) <= 61 else ("index" if len(palette) <= 255 else "index4")
    doc = {
        "format": "PXL",
        "version": 1,
        "encoding": encoding,
        "width": width,
        "height": height,
        "palette": palette,
        "layers": [{"name": "base", "blend": "normal", "ops": ops}],
    }
    if sprites is not None:
        doc["sprites"] = sprites
    if assets is not None:
        doc["assets"] = assets
    return doc


def _bytes(doc):
    return json.dumps(doc, separators=(",", ":")).encode("utf-8")


def _rgba(*colors):
    out = bytearray()
    for color in colors:
        out += bytes(base._tuple(color) if isinstance(color, str) else color)
    return bytes(out)


TRANSPARENT = (0, 0, 0, 0)


class V1OracleOpsTest(unittest.TestCase):
    def render_v1(self, doc):
        data = _bytes(doc)
        work = _workdir()
        try:
            (work / "entry.pxl").write_bytes(data)
            return v1.render_entry(str(work))
        finally:
            shutil.rmtree(str(work), ignore_errors=True)

    def assertMatchesBase(self, doc):
        data = _bytes(doc)
        self.assertEqual(base.render_text(data), self.render_v1(doc))

    def test_every_op_without_assets_matches_base(self):
        ops = [
            {"op": "fill", "slot": 1},
            {"op": "rect", "x": 0, "y": 0, "w": 2, "h": 1, "slot": 2},
            {"op": "pixel", "x": 1, "y": 1, "slot": 3},
            {"op": "line", "x0": 0, "y0": 1, "x1": 1, "y1": 1, "slot": 4},
            {"op": "grid", "x": 0, "y": 0, "grid": ["01", "23"]},
            {"op": "mirror", "from": {"x": 0, "y": 0, "w": 2, "h": 2},
             "to": {"x": 0, "y": 0}, "flipX": True, "flipY": False},
            {"op": "erase", "x": 1, "y": 0, "w": 1, "h": 1},
            {"op": "stamp", "sprite": "s", "x": 0, "y": 1,
             "flipX": True, "flipY": True},
        ]
        doc = _doc(PALETTE4, ops, sprites={"s": ["01", "23"]})
        self.assertMatchesBase(doc)

    def test_mirror_omitted_flip_fields_match_base(self):
        doc = _doc(PALETTE4, [
            {"op": "grid", "x": 0, "y": 0, "grid": ["01", "23"]},
            {"op": "mirror", "from": {"x": 0, "y": 0, "w": 2, "h": 2},
             "to": {"x": 0, "y": 0}},
        ])
        self.assertMatchesBase(doc)

    # F46-06：组合测试里后续的全画布 grid 会覆盖前面的绘制结果，fill/pixel/line 即使被
    # 静默忽略也测不出来。这里每个 op 单独成文档并要求独立的预期 RGBA8。
    def test_fill_op_expected_bytes(self):
        doc = _doc(PALETTE4, [{"op": "fill", "slot": 1}])
        expected = _rgba("FF0000FF", "FF0000FF", "FF0000FF", "FF0000FF")
        self.assertEqual((2, 2, expected), self.render_v1(doc))
        self.assertEqual(expected, base.render_text(_bytes(doc))[2])

    def test_pixel_op_expected_bytes(self):
        doc = _doc(PALETTE4, [{"op": "pixel", "x": 1, "y": 1, "slot": 3}])
        expected = _rgba(TRANSPARENT, TRANSPARENT, TRANSPARENT, "0000FFFF")
        self.assertEqual((2, 2, expected), self.render_v1(doc))
        self.assertEqual(expected, base.render_text(_bytes(doc))[2])

    def test_line_op_expected_bytes(self):
        doc = _doc(PALETTE4, [{"op": "line", "x0": 0, "y0": 1, "x1": 1, "y1": 1,
                              "slot": 4}])
        expected = _rgba(TRANSPARENT, TRANSPARENT, "FFFFFFFF", "FFFFFFFF")
        self.assertEqual((2, 2, expected), self.render_v1(doc))
        self.assertEqual(expected, base.render_text(_bytes(doc))[2])

    def test_rect_op_expected_bytes(self):
        doc = _doc(PALETTE4, [{"op": "rect", "x": 0, "y": 0, "w": 2, "h": 1,
                              "slot": 2}])
        expected = _rgba("00FF00FF", "00FF00FF", TRANSPARENT, TRANSPARENT)
        self.assertEqual((2, 2, expected), self.render_v1(doc))
        self.assertEqual(expected, base.render_text(_bytes(doc))[2])

    def test_sprite_stamp_without_flip_fields_matches_base(self):
        doc = _doc(PALETTE4, [
            {"op": "stamp", "sprite": "s", "x": 0, "y": 0},
        ], sprites={"s": ["01", "23"]})
        self.assertMatchesBase(doc)

    def test_index_encoding_grid_matches_base(self):
        palette = ["%02X%02X%02XFF" % (i, 255 - i, (i * 7) % 256) for i in range(1, 63)]
        doc = _doc(palette, [
            {"op": "grid", "x": 0, "y": 0, "grid": ["0102", "3E3D"]},
            {"op": "rect", "x": 0, "y": 0, "w": 1, "h": 1, "slot": 62},
        ], width=2, height=2, encoding="index")
        self.assertMatchesBase(doc)

    def test_mirror_2x2_flip_expected_bytes(self):
        doc = _doc(PALETTE4, [
            {"op": "grid", "x": 0, "y": 0, "grid": ["01", "23"]},
            {"op": "mirror", "from": {"x": 0, "y": 0, "w": 2, "h": 2},
             "to": {"x": 0, "y": 0}, "flipX": True, "flipY": True},
        ])
        expected = _rgba("FFFFFFFF", "0000FFFF", "00FF00FF", "FF0000FF")
        self.assertEqual((2, 2, expected), self.render_v1(doc))
        self.assertEqual(expected, base.render_text(_bytes(doc))[2])

    def test_sprite_stamp_flip_expected_bytes(self):
        doc = _doc(PALETTE4, [
            {"op": "stamp", "sprite": "s", "x": 0, "y": 0,
             "flipX": True, "flipY": True},
        ], sprites={"s": ["01", "23"]})
        expected = _rgba("FFFFFFFF", "0000FFFF", "00FF00FF", "FF0000FF")
        self.assertEqual((2, 2, expected), self.render_v1(doc))

    def test_apply_v1_op_does_not_mutate_input_op(self):
        buffer = bytearray(16)
        op = {"op": "stamp", "sprite": "s", "x": 0, "y": 0}
        values = [base.TRANSPARENT] + [bytes.fromhex(item) for item in PALETTE4]
        v1._apply_v1_op(buffer, 2, 2, op, values, {"s": ["01", "23"]}, "char",
                        {}, None, "entry.pxl", [])
        self.assertEqual({"op": "stamp", "sprite": "s", "x": 0, "y": 0}, op)
        self.assertEqual(_rgba("FF0000FF", "00FF00FF", "0000FFFF", "FFFFFFFF"), bytes(buffer))

    def test_asset_stamp_pxl_child_regression(self):
        child = _doc(PALETTE4, [{"op": "grid", "x": 0, "y": 0, "grid": ["01", "23"]}])
        entry = _doc(PALETTE4, [
            {"op": "stamp", "asset": "a", "x": 0, "y": 0},
        ], assets={"a": {"kind": "pxl", "path": "child.pxl"}})
        data = _bytes(entry)
        work = _workdir()
        try:
            (work / "entry.pxl").write_bytes(data)
            (work / "child.pxl").write_bytes(_bytes(child))
            got = v1.render_entry(str(work))
        finally:
            shutil.rmtree(str(work), ignore_errors=True)
        expected = _rgba("FF0000FF", "00FF00FF", "0000FFFF", "FFFFFFFF")
        self.assertEqual((2, 2, expected), got)
        self.assertEqual(base.render_text(_bytes(child)), got)


if __name__ == "__main__":
    unittest.main()
