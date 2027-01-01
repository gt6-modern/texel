"""R19-2 / R20：阶段 P（全部 PXL012）必须抢先于阶段 4 的 params 名字/成员/类型域 PXL001。"""

import json
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "compiler/python"))

from texel_compiler import pxlcompile, resolver  # noqa: E402
from texel_compiler.errors import PxlError  # noqa: E402

FORBIDDEN = "参引 $n 出现在不允许的位置"
_OMIT = object()


def _compile(width, params):
    entry = (
        '{"format":"PXL","version":1,"encoding":"char","width":' + width
        + ',"height":1,"palette":["AABBCCFF"],"params":' + params
        + ',"layers":[{"name":"base","blend":"normal",'
        '"ops":[{"op":"fill","slot":1}]}]}'
    )
    root = resolver.MemoryResolver({"entry.pxl": entry.encode("utf-8")})
    return pxlcompile.compile_target("entry.pxl", root)


def _document(width=1, params=_OMIT, palette=None, assets=None):
    document = {
        "format": "PXL",
        "version": 1,
        "encoding": "char",
        "width": width,
        "height": 1,
        "palette": ["AABBCCFF"] if palette is None else palette,
        "layers": [{"name": "base", "blend": "normal",
                    "ops": [{"op": "fill", "slot": 1}]}],
    }
    if params is not _OMIT:
        document["params"] = params
    if assets is not None:
        document["assets"] = assets
    return document


def _run_document(document, bindings=None):
    entry = json.dumps(document, ensure_ascii=False, separators=(",", ":"))
    root = resolver.MemoryResolver({"entry.pxl": entry.encode("utf-8")})
    return pxlcompile.compile_target("entry.pxl", root, bindings or {})


def _params(count, last=_OMIT):
    params = {}
    for index in range(count):
        params["p%d" % index] = {"type": "integer", "default": index}
    if last is not _OMIT:
        params["p%d" % (count - 1)] = last
    return params


class ParamPhasePriorityTest(unittest.TestCase):
    def _assert_code(self, document, code):
        if code == "OK":
            compiled = _run_document(document)
            self.assertEqual(1, compiled.width)
            self.assertEqual(1, compiled.height)
            return
        with self.assertRaises(PxlError) as caught:
            _run_document(document)
        self.assertEqual(code, caught.exception.code)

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

    # ---- §11.2 行 3/4 的必需一致性矩阵（R20） ----

    def test_matrix_null_params_with_reference_is_pxl001(self):
        self._assert_code(_document(width="$n", params=None), "PXL001")

    def test_matrix_array_params_with_reference_is_pxl001(self):
        self._assert_code(_document(width="$n", params=[]), "PXL001")

    def test_matrix_invalid_reference_suffix_precedes_invalid_name(self):
        params = {"n": {"type": "integer", "default": 1},
                  "B": {"type": "integer", "default": 1}}
        self._assert_code(_document(params=params, palette=["$Invalid"]), "PXL012")

    def test_matrix_undeclared_reference_precedes_invalid_name(self):
        params = {"n": {"type": "integer", "default": 1},
                  "B": {"type": "integer", "default": 1}}
        self._assert_code(_document(params=params, palette=["$foo"]), "PXL012")

    def test_matrix_missing_required_precedes_invalid_name(self):
        params = {"B": {"type": "integer", "default": 1},
                  "n": {"type": "integer"}}
        self._assert_code(_document(params=params), "PXL012")

    def test_matrix_default_type_mismatch_precedes_invalid_name_b_first(self):
        params = {"B": {"type": "integer", "default": 1},
                  "n": {"type": "integer", "default": True}}
        self._assert_code(_document(params=params), "PXL012")

    def test_matrix_default_type_mismatch_precedes_invalid_name_n_first(self):
        params = {"n": {"type": "integer", "default": True},
                  "B": {"type": "integer", "default": 1}}
        self._assert_code(_document(params=params), "PXL012")

    def test_matrix_invalid_name_alone_is_pxl001(self):
        params = {"B": {"type": "integer", "default": 1}}
        self._assert_code(_document(params=params), "PXL001")

    def test_matrix_forbidden_reference_alone_is_pxl012(self):
        params = {"n": {"type": "integer", "default": 1}}
        self._assert_code(_document(width="$n", params=params), "PXL012")

    def test_matrix_256_valid_params_ok(self):
        self._assert_code(_document(params=_params(256)), "OK")

    def test_matrix_256_params_last_missing_type_is_pxl001(self):
        self._assert_code(_document(params=_params(256, {"default": 0})), "PXL001")

    def test_matrix_256_params_last_default_mismatch_is_pxl012(self):
        last = {"type": "integer", "default": True}
        self._assert_code(_document(params=_params(256, last)), "PXL012")

    def test_matrix_257_valid_params_is_pxl002(self):
        self._assert_code(_document(params=_params(257)), "PXL002")

    def test_matrix_257_params_last_missing_type_is_pxl001(self):
        self._assert_code(_document(params=_params(257, {"default": 0})), "PXL001")

    def test_matrix_257_params_last_default_mismatch_is_pxl012(self):
        last = {"type": "integer", "default": True}
        self._assert_code(_document(params=_params(257, last)), "PXL012")

    def test_matrix_4097_unused_assets_is_pxl002(self):
        assets = {}
        for index in range(4097):
            assets["a%d" % index] = {"kind": "png", "path": "a%d.png" % index}
        self._assert_code(_document(assets=assets), "PXL002")

    # ---- round-21 P2-2：只有形状严格的声明才按必需参数报 PXL012 ----

    def test_matrix_invalid_name_without_default_is_pxl001(self):
        params = {"B": {"type": "integer"}}
        self._assert_code(_document(params=params), "PXL001")

    def test_matrix_extra_member_without_default_is_pxl001(self):
        params = {"n": {"type": "integer", "extra": 1}}
        self._assert_code(_document(params=params), "PXL001")

    def test_matrix_extra_member_with_default_alone_is_pxl001(self):
        params = {"n": {"type": "integer", "default": 1, "extra": 1}}
        self._assert_code(_document(params=params), "PXL001")

    def test_matrix_malformed_default_does_not_hide_required_param(self):
        params = {"a": {"type": "integer", "default": 1, "extra": 1},
                  "z": {"type": "integer"}}
        with self.assertRaises(PxlError) as caught:
            _run_document(_document(params=params))
        self.assertEqual("PXL012", caught.exception.code)
        self.assertIn("缺少必需参数", caught.exception.message)
        self.assertIn("z", caught.exception.message)
        self.assertNotIn("a", caught.exception.message)

    def test_matrix_malformed_default_with_forbidden_reference_is_pxl012(self):
        params = {"a": {"type": "integer", "default": 1, "extra": 1},
                  "z": {"type": "integer"}}
        with self.assertRaises(PxlError) as caught:
            _run_document(_document(width="$n", params=params))
        self.assertEqual("PXL012", caught.exception.code)
        self.assertIn(FORBIDDEN, caught.exception.message)


if __name__ == "__main__":
    unittest.main()
