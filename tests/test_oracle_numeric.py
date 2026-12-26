"""Round-30 regressions: oracle numeric guards and Python decimal literals.

- Decimal.adjusted() reflects the stored exponent for zero (0e19 -> 19), so the
  magnitude guards must not reject mathematical zero.
- The base oracle converts width/height to integers in stage 6 (after encoding
  and token checks), not in stage 3.
- abs(Decimal('1e1000000')) raises decimal.Overflow under the default context;
  the version guard uses copy_abs().
- Python numlit saturates exponents only past 18 digits, so a mantissa long
  enough to cancel a seven-digit exponent still yields the exact integer.
"""
import decimal
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "spec" / "conformance" / "v1" / "tools"))
sys.path.insert(0, str(ROOT / "compiler" / "python"))

import compiler_render_ref as v1  # noqa: E402
import pxl_render_ref as base  # noqa: E402
from texel_compiler import numlit  # noqa: E402

TEMPLATE = ('{"format":"PXL","version":1,"encoding":"char","width":1,"height":1,'
            '"palette":["B87333FF"],"layers":[{"name":"base","blend":"normal",'
            '"ops":[{"op":"fill","slot":1}]}]}')


def document(version="1", width="1", encoding="char", blend="normal", slot="1"):
    text = TEMPLATE
    text = text.replace('"version":1', '"version":' + version)
    text = text.replace('"width":1', '"width":' + width)
    text = text.replace('"encoding":"char"', '"encoding":"' + encoding + '"')
    text = text.replace('"blend":"normal"', '"blend":"' + blend + '"')
    text = text.replace('"slot":1', '"slot":' + slot)
    return text


class OracleNumericTest(unittest.TestCase):
    def assertCode(self, code, callable_, *args):
        with self.assertRaises(base.PxlRefError) as ctx:
            callable_(*args)
        self.assertEqual(code, ctx.exception.code)

    def test_base_zero_slot_with_huge_exponent_is_zero(self):
        base.render_text(document(slot="0e19").encode("utf-8"))
        base.render_text(document(slot="-0e1000000").encode("utf-8"))

    def test_v1_zero_slot_with_huge_exponent_is_zero(self):
        doc = {"width": 1, "height": 1, "encoding": "char",
               "layers": [{"ops": [{"op": "fill", "slot": decimal.Decimal("0e19")}]}]}
        v1._validate_numeric(doc)
        self.assertEqual(0, doc["layers"][0]["ops"][0]["slot"])

    def test_v1_zero_version_with_huge_exponent_is_unsupported(self):
        self.assertCode("PXL007", v1.render_text, document(version="0e7").encode("utf-8"))

    def test_base_numeric_range_runs_after_encoding_and_blend(self):
        self.assertCode("PXL003", base.render_text,
                        document(width="1e19", encoding="bad").encode("utf-8"))
        self.assertCode("PXL001", base.render_text,
                        document(width="1e19", blend="bad").encode("utf-8"))
        self.assertCode("PXL003", base.render_text,
                        document(width="4.5", encoding="bad").encode("utf-8"))

    def test_base_huge_version_is_pxl001_not_overflow(self):
        self.assertCode("PXL001", base.render_text,
                        document(version="1e1000000").encode("utf-8"))

    def test_python_numlit_compensating_exponents_are_exact(self):
        self.assertEqual(1, numlit.integer_value("0." + "0" * 999999 + "1e1000000"))
        self.assertEqual(1, numlit.integer_value("1" + "0" * 1000000 + "e-1000000"))


if __name__ == "__main__":
    unittest.main()