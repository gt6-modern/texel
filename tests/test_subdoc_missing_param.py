"""P3 复核：子文档缺必需参数的诊断必须定位到 asset 声明，入口绑定保持原样。"""

import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "compiler/python"))

from texel_compiler import pxlcompile, resolver  # noqa: E402
from texel_compiler.errors import PxlError  # noqa: E402

TILE = (
    '{"format":"PXL","version":1,"width":1,"height":1,"encoding":"char",'
    '"params":{"n":{"type":"integer"}},"palette":["FF0000FF"],'
    '"layers":[{"name":"base","blend":"normal","ops":[{"op":"fill","slot":1}]}]}'
)


def _entry(blue_params, red_params):
    return (
        '{"format":"PXL","version":1,"width":1,"height":1,"encoding":"char",'
        '"palette":["FF0000FF"],"assets":{'
        '"blue":{"kind":"pxl","path":"tile.pxl"' + blue_params + '},'
        '"red":{"kind":"pxl","path":"tile.pxl"' + red_params + '}},'
        '"layers":[{"name":"base","blend":"normal","ops":['
        '{"op":"stamp","asset":"blue","x":0,"y":0},'
        '{"op":"stamp","asset":"red","x":0,"y":0}]}]}'
    )


def _resolver(entry):
    files = {
        "entry.pxl": entry.encode("utf-8"),
        "tile.pxl": TILE.encode("utf-8"),
    }
    return resolver.MemoryResolver(files)


class SubdocMissingParamTest(unittest.TestCase):
    def test_blue_missing_param_names_asset(self):
        root = _resolver(_entry("", ',"params":{"n":1}'))
        with self.assertRaises(PxlError) as caught:
            pxlcompile.compile_target("entry.pxl", root)
        self.assertEqual("PXL012", caught.exception.code)
        self.assertIn("assets.blue.params.n", caught.exception.message)
        self.assertEqual(["entry.pxl", "tile.pxl"], caught.exception.chain)

    def test_red_missing_param_names_asset(self):
        root = _resolver(_entry(',"params":{"n":1}', ""))
        with self.assertRaises(PxlError) as caught:
            pxlcompile.compile_target("entry.pxl", root)
        self.assertEqual("PXL012", caught.exception.code)
        self.assertIn("assets.red.params.n", caught.exception.message)
        self.assertEqual(["entry.pxl", "tile.pxl"], caught.exception.chain)

    def test_entry_missing_param_keeps_plain_name(self):
        entry = (
            '{"format":"PXL","version":1,"width":1,"height":1,"encoding":"char",'
            '"params":{"n":{"type":"integer"}},"palette":["FF0000FF"],'
            '"layers":[{"name":"base","blend":"normal","ops":'
            '[{"op":"fill","slot":1}]}]}'
        )
        root = resolver.MemoryResolver({"entry.pxl": entry.encode("utf-8")})
        with self.assertRaises(PxlError) as caught:
            pxlcompile.compile_target("entry.pxl", root)
        self.assertEqual("PXL012", caught.exception.code)
        self.assertEqual("缺少必需参数: n", caught.exception.message)


if __name__ == "__main__":
    unittest.main()
