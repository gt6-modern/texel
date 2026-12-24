"""R19-2：阶段 P 的白名单外参引必须抢先于阶段 4 的 params 名字/成员集合检查。"""

import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "compiler/python"))

from texel_compiler import pxlcompile, resolver  # noqa: E402
from texel_compiler.errors import PxlError  # noqa: E402

FORBIDDEN = "参引 $n 出现在不允许的位置"


def _compile(width, params):
    entry = (
        '{"format":"PXL","version":1,"encoding":"char","width":' + width
        + ',"height":1,"palette":["AABBCCFF"],"params":' + params
        + ',"layers":[{"name":"base","blend":"normal",'
        '"ops":[{"op":"fill","slot":1}]}]}'
    )
    root = resolver.MemoryResolver({"entry.pxl": entry.encode("utf-8")})
    return pxlcompile.compile_target("entry.pxl", root)


class ParamPhasePriorityTest(unittest.TestCase):
    def test_combined_invalid_name_and_forbidden_reference_is_pxl012(self):
        params = '{"n":{"type":"integer","default":1},"B":{"type":"integer","default":1}}'
        with self.assertRaises(PxlError) as caught:
            _compile('"$n"', params)
        self.assertEqual("PXL012", caught.exception.code)
        self.assertIn(FORBIDDEN, caught.exception.message)

    def test_forbidden_reference_precedes_extra_param_member(self):
        params = '{"n":{"type":"integer","default":1,"required":true}}'
        with self.assertRaises(PxlError) as caught:
            _compile('"$n"', params)
        self.assertEqual("PXL012", caught.exception.code)
        self.assertIn(FORBIDDEN, caught.exception.message)

    def test_invalid_name_alone_is_pxl001(self):
        params = '{"B":{"type":"integer","default":1}}'
        with self.assertRaises(PxlError) as caught:
            _compile("1", params)
        self.assertEqual("PXL001", caught.exception.code)

    def test_forbidden_reference_alone_is_pxl012(self):
        params = '{"n":{"type":"integer","default":1}}'
        with self.assertRaises(PxlError) as caught:
            _compile('"$n"', params)
        self.assertEqual("PXL012", caught.exception.code)
        self.assertIn(FORBIDDEN, caught.exception.message)

    def test_valid_control_compiles(self):
        params = '{"n":{"type":"integer","default":1}}'
        compiled = _compile("1", params)
        self.assertEqual(1, compiled.width)
        self.assertEqual(1, compiled.height)


if __name__ == "__main__":
    unittest.main()
