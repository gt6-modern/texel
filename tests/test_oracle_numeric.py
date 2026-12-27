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
import os
import shutil
import subprocess
import sys
import uuid
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "spec" / "conformance" / "v1" / "tools"))
sys.path.insert(0, str(ROOT / "compiler" / "python"))

import compiler_render_ref as v1  # noqa: E402
import pxl_render_ref as base  # noqa: E402
from texel_compiler import compile_target, encode_png, numlit  # noqa: E402
from texel_compiler import PxlError  # noqa: E402
from texel_compiler.resolver import MemoryResolver  # noqa: E402

TEMPLATE = ('{"format":"PXL","version":1,"encoding":"char","width":1,"height":1,'
            '"palette":["B87333FF"],"layers":[{"name":"base","blend":"normal",'
            '"ops":[{"op":"fill","slot":1}]}]}')


def _workdir():
    root = ROOT / "tests" / "_tmp"
    root.mkdir(parents=True, exist_ok=True)
    work = root / ("oracle_numeric_" + uuid.uuid4().hex)
    work.mkdir()
    return work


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

    # R31-01: the base oracle must not depend on the interpreter-wide int<->str limit
    # (the v1 oracle disables it at import; a standalone base import must behave the same).
    def test_base_standalone_large_integer_is_independent_of_import_order(self):
        script = (
            "import sys\n"
            "if hasattr(sys, 'set_int_max_str_digits'):\n"
            "    sys.set_int_max_str_digits(4300)\n"
            "sys.path.insert(0, " + repr(str(ROOT / "spec" / "conformance" / "tools")) + ")\n"
            "import pxl_render_ref as base\n"
            "def run(width, enc):\n"
            "    data = ('{\"format\":\"PXL\",\"version\":1,\"encoding\":\"' + enc + '\",\"width\":' + width + ',\"height\":1,\"palette\":[\"B87333FF\"],\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}').encode()\n"
            "    try:\n"
            "        base.render_text(data)\n"
            "        return 'OK'\n"
            "    except base.PxlRefError as exc:\n"
            "        return exc.code + ('+' if ('1' * 4301) in exc.message else '-')\n"
            "print(run('1' * 4301, 'char'), run('1' * 4301, 'bad'))\n"
        )
        env = dict(os.environ, PYTHONIOENCODING="utf-8")
        completed = subprocess.run([sys.executable, "-X", "utf8", "-c", script],
                                   capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", env=env)
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertEqual("PXL002+ PXL003-", completed.stdout.strip())

    # R31-02: PNG bytes at the PXL entry are a resource-type mismatch (PXL009), not JSON.
    def test_v1_png_entry_bytes_are_pxl009(self):
        work = _workdir()
        try:
            (work / "entry.pxl").write_bytes(encode_png(1, 1, bytes([255, 0, 0, 255])))
            with self.assertRaises(base.PxlRefError) as ctx:
                v1.render_entry(str(work))
            self.assertEqual("PXL009", ctx.exception.code)
        finally:
            shutil.rmtree(str(work), ignore_errors=True)

    # R31-03: malformed params/assets in a subdocument keep the full ancestor chain.
    def test_python_subdocument_malformed_declaration_keeps_full_chain(self):
        def doc(assets, ops):
            return ('{"format":"PXL","version":1,"width":1,"height":1,"encoding":"char",'
                    '"palette":["FFFFFFFF"],"assets":%s,"layers":[{"name":"base",'
                    '"blend":"normal","ops":%s}]}' % (assets, ops)).encode("utf-8")
        entry = doc('{"a":{"kind":"pxl","path":"a.pxl"}}',
                    '[{"op":"stamp","asset":"a","x":0,"y":0}]')
        mid = doc('{"b":{"kind":"pxl","path":"b.pxl"}}',
                  '[{"op":"stamp","asset":"b","x":0,"y":0}]')
        leaf = doc('{}', '[{"op":"fill","slot":1}]')
        for label, broken in (
                ("params", leaf.replace(b'"version":1,', b'"version":1,"params":null,')),
                ("assets", leaf.replace(b'"assets":{}', b'"assets":null'))):
            with self.assertRaises(PxlError) as ctx:
                compile_target("entry.pxl", MemoryResolver(
                    {"entry.pxl": entry, "a.pxl": mid, "b.pxl": broken}), {})
            self.assertEqual("PXL001", ctx.exception.code, label)
            self.assertEqual(["entry.pxl", "a.pxl", "b.pxl"], ctx.exception.chain, label)

    # R31-04: a failed edge back to the current file still records that final hop.
    def test_python_self_referencing_png_edge_keeps_final_hop(self):
        doc = ('{"format":"PXL","version":1,"width":1,"height":1,"encoding":"char",'
               '"palette":["FFFFFFFF"],"assets":{"a":{"kind":"png","path":"entry.pxl"}},'
               '"layers":[{"name":"base","blend":"normal",'
               '"ops":[{"op":"stamp","asset":"a","x":0,"y":0}]}]}').encode("utf-8")
        with self.assertRaises(PxlError) as ctx:
            compile_target("entry.pxl", MemoryResolver({"entry.pxl": doc}), {})
        self.assertEqual("PXL009", ctx.exception.code)
        self.assertEqual(["entry.pxl", "entry.pxl"], ctx.exception.chain)

    def test_python_depth_boundary_self_reference_keeps_final_hop(self):
        def doc(assets, ops):
            return ('{"format":"PXL","version":1,"width":1,"height":1,"encoding":"char",'
                    '"palette":["FFFFFFFF"],"assets":%s,"layers":[{"name":"base",'
                    '"blend":"normal","ops":%s}]}' % (assets, ops)).encode("utf-8")
        files = {}
        for index in range(1, 65):
            if index < 64:
                files["n%d.pxl" % index] = doc(
                    '{"next":{"kind":"pxl","path":"n%d.pxl"}}' % (index + 1),
                    '[{"op":"stamp","asset":"next","x":0,"y":0}]')
            else:
                files["n64.pxl"] = doc(
                    '{"self":{"kind":"pxl","path":"n64.pxl"}}',
                    '[{"op":"stamp","asset":"self","x":0,"y":0}]')
        with self.assertRaises(PxlError) as ctx:
            compile_target("n1.pxl", MemoryResolver(files), {})
        self.assertEqual("PXL011", ctx.exception.code)
        self.assertEqual(65, len(ctx.exception.chain))
        self.assertEqual(["n63.pxl", "n64.pxl", "n64.pxl"], ctx.exception.chain[-3:])

    # R32-01: huge integer literals stay as raw text; they are never expanded into int.
    def test_base_huge_integer_literal_is_not_expanded(self):
        huge = "1" * 160000
        parsed = base._parse_int(huge)
        self.assertIsInstance(parsed, base._BigInt)
        self.assertEqual(huge, parsed.text)
        self.assertEqual(huge, base._int_text(parsed))
        with self.assertRaises(base.PxlRefError) as ctx:
            base.render_text(document(width=huge).encode("utf-8"))
        self.assertEqual("PXL002", ctx.exception.code)
        self.assertIn(huge, ctx.exception.message)
        with self.assertRaises(base.PxlRefError) as ctx:
            base.render_text(document(width=huge, encoding="bad").encode("utf-8"))
        self.assertEqual("PXL003", ctx.exception.code)

    # R32-02: v1 diagnostics must not depend on the interpreter-wide int<->str limit.
    def test_v1_large_integer_diagnostics_ignore_restored_limit(self):
        huge = "1" * 4301
        if hasattr(sys, "set_int_max_str_digits"):
            previous = (sys.get_int_max_str_digits()
                        if hasattr(sys, "get_int_max_str_digits") else 0)
            sys.set_int_max_str_digits(4300)
            # 先注册恢复:随后任何准备步骤(建目录)失败也不会污染解释器全局限制。
            self.addCleanup(sys.set_int_max_str_digits, previous)
        work = _workdir()
        try:
            for label, kwargs, code in (
                    ("version", {"version": huge}, "PXL001"),
                    ("width", {"width": huge}, "PXL002"),
                    ("slot", {"slot": huge}, "PXL002")):
                (work / "entry.pxl").write_text(document(**kwargs), encoding="utf-8")
                with self.assertRaises(base.PxlRefError) as ctx:
                    v1.render_entry(str(work))
                self.assertEqual(code, ctx.exception.code, label)
                self.assertIn(huge, ctx.exception.message, label)
        finally:
            shutil.rmtree(str(work), ignore_errors=True)

    # R32-03: the base oracle must not depend on the C decimal accelerator.
    # -I -S keeps site/.pth/sitecustomize importers from preloading the C decimal module,
    # and the script asserts the pure-Python implementation is really the one in use.
    def test_base_large_integer_without_c_decimal(self):
        script = (
            "import sys\n"
            "sys.modules['_decimal'] = None\n"
            "import _pydecimal, decimal\n"
            "if hasattr(sys, 'set_int_max_str_digits'):\n"
            "    sys.set_int_max_str_digits(4300)\n"
            "sys.path.insert(0, " + repr(str(ROOT / "spec" / "conformance" / "tools")) + ")\n"
            "import pxl_render_ref as base\n"
            "pure = base.decimal.Decimal is _pydecimal.Decimal\n"
            "def run(width, enc):\n"
            "    data = ('{\"format\":\"PXL\",\"version\":1,\"encoding\":\"' + enc + '\",\"width\":' + width + ',\"height\":1,\"palette\":[\"B87333FF\"],\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}').encode()\n"
            "    try:\n"
            "        base.render_text(data)\n"
            "        return 'OK'\n"
            "    except base.PxlRefError as exc:\n"
            "        return exc.code\n"
            "print(run('1' * 4301, 'char'), run('1' * 4301, 'bad'), pure)\n"
        )
        env = dict(os.environ, PYTHONIOENCODING="utf-8")
        completed = subprocess.run([sys.executable, "-I", "-S", "-X", "utf8", "-c", script],
                                   capture_output=True, text=True, encoding="utf-8",
                                   errors="replace", env=env)
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertEqual("PXL002 PXL003 True", completed.stdout.strip())

    # R32-05: the v1 CLI entry goes through render_entry (resolver + PNG classification).
    def test_v1_cli_entry_uses_render_entry(self):
        script = str(ROOT / "spec" / "conformance" / "v1" / "tools" / "compiler_render_ref.py")
        work = _workdir()
        env = dict(os.environ, PYTHONIOENCODING="utf-8")
        digest = base.pixels_sha256(1, 1, bytes.fromhex("B87333FF"))
        try:
            entry = work / "entry.pxl"
            entry.write_text(TEMPLATE, encoding="utf-8")
            ok = subprocess.run([sys.executable, "-X", "utf8", script, str(entry)],
                                capture_output=True, text=True, encoding="utf-8",
                                errors="replace", env=env)
            self.assertEqual(0, ok.returncode, ok.stderr)
            self.assertEqual("%s: 1x1  sha256=%s\n" % (entry.as_posix(), digest),
                             ok.stdout)
            entry.write_bytes(encode_png(1, 1, bytes([255, 0, 0, 255])))
            bad = subprocess.run([sys.executable, "-X", "utf8", script, str(entry)],
                                 capture_output=True, text=True, encoding="utf-8",
                                 errors="replace", env=env)
            self.assertEqual(3, bad.returncode, bad.stderr)
            self.assertIn("PXL009", bad.stderr)
        finally:
            shutil.rmtree(str(work), ignore_errors=True)

    # R33-01: a native int above the interpreter limit (bindings, direct helper calls) must
    # still be diagnosed as PXL002/PXL001 with the complete value, never ValueError.
    def test_native_huge_int_bindings_and_helpers_stay_diagnosable(self):
        value = 10 ** 4300
        if hasattr(sys, "set_int_max_str_digits"):
            previous = (sys.get_int_max_str_digits()
                        if hasattr(sys, "get_int_max_str_digits") else 0)
            sys.set_int_max_str_digits(4300)
            self.addCleanup(sys.set_int_max_str_digits, previous)
        huge = "1" + "0" * 4300
        with self.assertRaises(base.PxlRefError) as ctx:
            base._check_range(value, (0, 65535), "slot")
        self.assertEqual("PXL002", ctx.exception.code)
        self.assertEqual("slot = " + huge + " 越出 [0, 65535]", ctx.exception.message)
        with self.assertRaises(base.PxlRefError) as ctx:
            v1._read_version({"version": value})
        self.assertEqual("PXL001", ctx.exception.code)
        self.assertIn(huge, ctx.exception.message)
        case = str(ROOT / "spec" / "conformance" / "v1" / "cases" / "bindings-integer-slot")
        with self.assertRaises(base.PxlRefError) as ctx:
            v1.render_entry(case, "entry.pxl", {"tint_slot": value})
        self.assertEqual("PXL002", ctx.exception.code)
        self.assertIn(huge, ctx.exception.message)
        # the equivalent canonical string binding must give the same code and value
        with self.assertRaises(base.PxlRefError) as ctx2:
            v1.render_entry(case, "entry.pxl", {"tint_slot": huge})
        self.assertEqual(ctx.exception.code, ctx2.exception.code)
        self.assertEqual(ctx.exception.message, ctx2.exception.message)
        # a normal-sized native int still binds
        self.assertEqual((4, 4), v1.render_entry(case, "entry.pxl", {"tint_slot": 1})[:2])

    # R33-02: render_document must re-serialize documents that hold _BigInt integers as JSON
    # numbers (not strings), and native ints even when the interpreter limit is restored.
    def test_v1_render_document_consumes_bigint_and_native_ints(self):
        _, doc = v1.dispatch(
            b'{"format":"PXL","version":2,"width":1000000000000000000}')
        self.assertIsInstance(doc["width"], base._BigInt)
        with self.assertRaises(base.PxlRefError) as ctx:
            v1.render_document(doc)
        self.assertEqual("PXL007", ctx.exception.code)
        huge = "1" * 4301
        parsed = base._load_json(document(width=huge))
        self.assertIsInstance(parsed["width"], base._BigInt)
        with self.assertRaises(base.PxlRefError) as ctx:
            base._load_json(v1._json_reencode(parsed))
            base._as_int(base._load_json(v1._json_reencode(parsed))["width"], "width")
        # the re-encoded text must not turn the integer into a JSON string (that would be PXL001)
        self.assertIn('"width": ' + huge, v1._json_reencode(parsed))


if __name__ == "__main__":
    unittest.main()