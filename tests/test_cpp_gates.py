"""Regression coverage for the C++ gate scripts' own failure modes.

These tests never need a built compiler: they exercise the guard rails that stop a gate from
reporting green while observing nothing (relative work dirs, missing baselines, empty corpora).
"""

import importlib.util
import contextlib
import hashlib
import io
import json
import os
import shutil
import struct
import sys
import unittest
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "compiler" / "cpp" / "tools"
WORK = ROOT / "tests" / "_tmp" / "cpp_gates"


def minimal_png(width, height, rgba):
    """A contract-6 writer-layout PNG: RGBA8, filter 0 on every row, IHDR/IDAT/IEND."""
    def chunk(name, payload):
        return (struct.pack(">I", len(payload)) + name + payload
                + struct.pack(">I", zlib.crc32(name + payload) & 0xffffffff))
    raw = bytearray()
    stride = width * 4
    for row in range(height):
        raw.append(0)
        raw.extend(rgba[row * stride:(row + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
            + chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b""))


def load(name):
    spec = importlib.util.spec_from_file_location("texel_cpp_" + name, str(TOOLS / (name + ".py")))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ConformanceGateGuardTest(unittest.TestCase):
    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "conformance" / str(os.getpid())
        self.tmp.mkdir(parents=True)

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def make_corpus(self):
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        return self.tmp

    def make_batch(self, name, members):
        batch = self.tmp / "cases" / name
        batch.mkdir(parents=True, exist_ok=True)
        lines = ["member\tinput\tencoding\tcolors"]
        for member in members:
            lines.append(member + "\tsample:item/material_family/copper/chain_overlay.png\tchar\t1")
            member_dir = batch / "members" / member
            member_dir.mkdir(parents=True, exist_ok=True)
            (member_dir / "notes.md").write_text(
                "- 来源:`item/material_family/copper/chain_overlay.png`\n"
                "- manifest input: sample:item/material_family/copper/chain_overlay.png\n",
                encoding="utf-8")
        (batch / "notes.md").write_text(
            "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **"
            + str(len(members)) + "**;\n", encoding="utf-8")
        with (batch / "manifest.tsv").open("w", encoding="utf-8", newline="") as handle:
            handle.write("\n".join(lines) + "\n")
        return batch

    def run_main(self, *extra):
        argv = sys.argv
        out, err = io.StringIO(), io.StringIO()
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work")] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = self.conformance.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def test_empty_corpus_is_not_a_pass(self):
        corpus = self.make_corpus()
        argv = sys.argv
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(corpus),
                        "--work-dir", str(corpus / "work")]
            code = self.conformance.main()
        finally:
            sys.argv = argv
        self.assertEqual(1, code, "an empty corpus must fail, not report passed 0")

    def test_missing_digest_on_positive_is_failure(self):
        case = self.tmp / "positive"
        case.mkdir()
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        report = self.conformance.Report()
        self.conformance.check_case("no-such-binary", "v1", case, "compile", report,
                                    self.tmp / "work")
        self.assertEqual(1, len(report.failures),
                         "a positive without expected.pixels.sha256 must fail, not skip")
        self.assertIn("expected.pixels.sha256", report.failures[0])

    def test_orphan_compiler_artifacts_are_enumerated_and_fail(self):
        # Deleting the document of a compiler case must not make it vanish or become an
        # importer skip: named pixel oracles, bindings.json and expected.error without
        # input.png are all compiler-side shapes.
        corpus = self.make_corpus()
        self.conformance.CONF = corpus
        base = corpus / "v1" / "cases"
        for name, files, want_mode in (
            ("named-oracle", {"expected.t1.pixels.sha256": "00", "bindings.json": "{}"},
             "single"),
            ("bindings-only", {"bindings.json": "{}"}, "missing-source"),
            ("error-only", {"expected.error": "PXL006"}, "missing-source"),
        ):
            case = base / name
            case.mkdir()
            for fname, body in files.items():
                (case / fname).write_text(body, encoding="utf-8")
            self.assertEqual(want_mode, self.conformance.classify(case), name)
        # cases() must enumerate them, and check_case must fail (not skip) on a missing source.
        enumerated = [c for c in self.conformance.cases(["v1"]) if c[1].name in
                      ("named-oracle", "bindings-only", "error-only")]
        self.assertEqual(3, len(enumerated))
        report = self.conformance.Report()
        for _, case_dir, mode in enumerated:
            self.conformance.check_case("no-such-binary", "v1", case_dir, mode, report,
                                        self.tmp / "work")
        self.assertEqual(3, len(report.failures))
        self.assertTrue(all("no source document" in f for f in report.failures), report.failures)
        self.assertEqual(0, report.skipped)

    def test_relative_conformance_dir_is_made_absolute(self):
        corpus = self.make_corpus()
        old = os.getcwd()
        argv = sys.argv
        try:
            os.chdir(str(self.tmp.parent))
            sys.argv = ["conformance.py", "--conformance-dir", self.tmp.name, "--list"]
            # --list only enumerates, so it is safe to call without a binary.
            self.assertEqual(0, self.conformance.main())
            self.assertTrue(self.conformance.CONF.is_absolute(),
                            "relative --conformance-dir must be resolved before enumeration")
        finally:
            sys.argv = argv
            os.chdir(old)

    def test_batch_member_with_empty_directory_is_failure(self):
        # (a) a manifest listing 'ghost' whose members/ghost is an empty dir must fail,
        # not pass on metadata alone, even with a binary that does not exist.
        corpus = self.make_corpus()
        self.make_batch("batch-ghost", ["ghost"])
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"))
        self.assertEqual(1, code)
        self.assertIn("no compile target", out)
        self.assertIn("ghost", out)
        # Every direct member is now enumerated as a leaf by classify(), so the empty
        # member is an importer-side SKIP in addition to the metadata failure.
        self.assertIn("passed 0, skipped 1, failed 1", out)

    def test_batch_member_missing_oracle_is_failure(self):
        corpus = self.make_corpus()
        batch = self.make_batch("batch-no-oracle", ["alpha"])
        (batch / "members" / "alpha" / "expected.pxl").write_text("{}", encoding="utf-8")
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"))
        self.assertEqual(1, code)
        self.assertIn("expected.pixels.sha256", out)

    def test_batch_named_target_is_rejected_for_positive_member(self):
        # R18-1: a base positive member has exactly one oracle, expected.pixels.sha256;
        # named bindings targets must fail even when the default digest file exists.
        corpus = self.make_corpus()
        batch = self.make_batch("batch-named-target", ["alpha"])
        member = batch / "members" / "alpha"
        (member / "expected.pxl").write_text("{}", encoding="utf-8")
        (member / "bindings.json").write_text(
            '{"targets": [{"name": "overlay", "bindings": {}}]}', encoding="utf-8")
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"))
        self.assertEqual(1, code)
        self.assertIn("positive member alpha must not use named bindings targets", out)
        self.assertIn("base positive case must not use named bindings targets", out)
        self.assertNotIn("expected.overlay.pixels.sha256", out)

    def test_only_parent_batch_runs_member_targets(self):
        # (b) --only naming the batch parent must select its members, so a nonexistent
        # binary fails the member target instead of green-lighting metadata alone.
        corpus = self.make_corpus()
        batch = self.make_batch("batch-parent", ["alpha"])
        member = batch / "members" / "alpha"
        (member / "expected.pxl").write_text(
            '{"encoding": "char", "palette": ["000000FF"]}', encoding="utf-8")
        (member / "input.png").write_bytes(minimal_png(1, 1, bytes([0, 0, 0, 255])))
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"),
                                     "--only", "batch-parent")
        self.assertEqual(1, code)
        self.assertIn("FAIL base/alpha", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertEqual(1, out.count("metadata checks passed 1"))

    def test_only_single_case_name_still_selects_case(self):
        corpus = self.make_corpus()
        case = corpus / "cases" / "single-fill-4x4"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"),
                                     "--only", "single-fill-4x4")
        self.assertEqual(1, code)
        self.assertIn("FAIL base/single-fill-4x4", out)

    def test_only_structural_directory_names_match_no_case(self):
        # 'members' and 'negative' are structural directories, not case names: --only must
        # only match a case's own directory or an owning batch (a directory with manifest.tsv).
        corpus = self.make_corpus()
        batch = self.make_batch('batch-struct', ['alpha'])
        member = batch / 'members' / 'alpha'
        (member / 'expected.pxl').write_text('{}', encoding='utf-8')
        (member / 'expected.pixels.sha256').write_text('0' * 64 + '\n', encoding='utf-8')
        self.conformance.CONF = corpus
        self.assertFalse(self.conformance._matches_only('base', member, 'members'))
        self.assertTrue(self.conformance._matches_only('base', member, 'alpha'))
        self.assertFalse(self.conformance._matches_only('base', batch, 'members'))
        self.assertTrue(self.conformance._matches_only('base', member, 'batch-struct'))
        code, out, err = self.run_main('--binary', str(corpus / 'no-such-binary'),
                                       '--only', 'members')
        self.assertEqual(1, code)
        self.assertIn('passed 0, skipped 0, failed 0', out)
        self.assertIn('no case was executed', err)

    def test_importer_side_batch_member_is_accepted(self):
        # real-fluid-source-255 has ten importer-side members: input.png + expected.error
        # (PXL006) and no PXL document. They are runnable fixtures, not empty members.
        corpus = self.make_corpus()
        batch = self.make_batch("batch-png", ["badpng"])
        member = batch / "members" / "badpng"
        (member / "input.png").write_bytes(b"not a png")
        (member / "expected.error").write_text("PXL006\n", encoding="utf-8")
        code, out, _err = self.run_main("--binary", str(corpus / "no-such-binary"),
                                        "--only", "batch-png")
        self.assertEqual(1, code)
        self.assertNotIn("unrunnable batch member", out)
        self.assertIn("FAIL base/badpng", out)

    def test_metadata_only_selection_does_not_satisfy_zero_execution_guard(self):
        corpus = self.make_corpus()
        batch = self.make_batch("batch-meta", ["alpha"])
        member = batch / "members" / "alpha"
        (member / "expected.pxl").write_text(
            '{"encoding": "char", "palette": ["000000FF"]}', encoding="utf-8")
        (member / "input.png").write_bytes(minimal_png(1, 1, bytes([0, 0, 0, 255])))
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        original = self.conformance.cases
        try:
            self.conformance.cases = lambda suites: [("base", batch, "batch")]
            code, out, err = self.run_main("--binary", str(corpus / "no-such-binary"))
        finally:
            self.conformance.cases = original
        self.assertEqual(1, code)
        self.assertIn("passed 0, skipped 0, failed 0", out)
        self.assertIn("metadata checks passed 1", out)
        self.assertIn("no case was executed", err)

    def test_single_positive_missing_document_is_failure(self):
        # A single-suite positive recognised by expected.pixels.sha256 whose document was
        # deleted must fail, not skip: a copied corpus missing a member's .pxl is broken.
        case = self.tmp / "orphan-single"
        case.mkdir()
        (case / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        report = self.conformance.Report()
        self.conformance.check_case("no-such-binary", "base", case, "single", report,
                                    self.tmp / "work")
        self.assertEqual(0, report.skipped, "a positive with a missing document must not skip")
        self.assertEqual(1, len(report.failures))
        self.assertIn("no source document expected.pxl", report.failures[0])

    def test_positive_missing_document_is_failure_through_main(self):
        # End to end: a directory that only kept expected.pixels.sha256 classifies as a
        # single positive, and main must report FAIL, not SKIP or green.
        corpus = self.make_corpus()
        case = corpus / "cases" / "orphan-positive"
        case.mkdir(parents=True)
        (case / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        self.assertEqual("single", self.conformance.classify(case))
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"),
                                     "--only", "orphan-positive")
        self.assertEqual(1, code)
        self.assertIn("FAIL base/orphan-positive: no source document expected.pxl", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)

    def test_batch_member_missing_document_is_failure(self):
        # A member whose expected.pixels.sha256 survived but whose .pxl was deleted is an
        # incomplete copy: the manifest validation must fail, not report metadata green.
        corpus = self.make_corpus()
        batch = self.make_batch("batch-orphan", ["alpha"])
        member = batch / "members" / "alpha"
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"))
        self.assertEqual(1, code)
        self.assertIn("unrunnable batch member", out)
        self.assertIn("member has no source document", out)
        self.assertNotIn("metadata checks passed", out)

    def stub_run(self, check_reply, compile_reply):
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            return check_reply if argv[0] == "check" else compile_reply

        self.conformance.run = fake
        return calls

    def test_negative_wrong_compile_error_code_is_failure(self):
        case = self.tmp / "neg-wrong-code"
        case.mkdir()
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "expected.error").write_text("PXL006\n", encoding="utf-8")
        self.stub_run((3, "", "PXL006: check rejects it\n"), (3, "", "PXL002: wrong code\n"))
        report = self.conformance.Report()
        self.conformance.check_case("stub", "base", case, "negative", report, self.tmp / "work")
        self.assertEqual(0, report.ok, "compile reporting PXL002 for a PXL006 case must fail")
        self.assertEqual(1, len(report.failures))
        self.assertIn("compile stderr code PXL002, want PXL006", report.failures[0])

    def test_negative_wrong_compile_reason_is_failure(self):
        case = self.tmp / "neg-wrong-reason"
        case.mkdir()
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "expected.error").write_text("PXL006\n", encoding="utf-8")
        (case / "expected.error_detail").write_text("pixel data is short\n", encoding="utf-8")
        self.stub_run((3, "", "PXL006: pixel data is short\n"),
                      (3, "", "PXL006: unrelated failure\n"))
        report = self.conformance.Report()
        self.conformance.check_case("stub", "base", case, "negative", report, self.tmp / "work")
        self.assertEqual(0, report.ok, "compile with a wrong reason must fail")
        self.assertEqual(1, len(report.failures))
        self.assertIn("stderr lacks the expected reason", report.failures[0])

    def test_negative_absent_compile_reason_is_failure(self):
        case = self.tmp / "neg-empty-compile"
        case.mkdir()
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "expected.error").write_text("PXL006\n", encoding="utf-8")
        (case / "expected.error_detail").write_text("pixel data is short\n", encoding="utf-8")
        self.stub_run((3, "", "PXL006: pixel data is short\n"), (3, "", ""))
        report = self.conformance.Report()
        self.conformance.check_case("stub", "base", case, "negative", report, self.tmp / "work")
        self.assertEqual(0, report.ok)
        self.assertEqual(1, len(report.failures))
        self.assertIn("compile stderr code none, want PXL006", report.failures[0])

    def test_negative_compile_matches_then_passes(self):
        case = self.tmp / "neg-good"
        case.mkdir()
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "expected.error").write_text("PXL006\n", encoding="utf-8")
        (case / "expected.error_detail").write_text("pixel data is short\n", encoding="utf-8")
        self.stub_run((3, "", "PXL006: pixel data is short\n"),
                      (3, "", "PXL006: pixel data is short\n"))
        report = self.conformance.Report()
        self.conformance.check_case("stub", "base", case, "negative", report, self.tmp / "work")
        self.assertEqual([], report.failures)
        self.assertEqual(1, report.ok)

    def test_png_negative_wrong_compile_code_is_failure(self):
        case = self.tmp / "neg-png-wrong-code"
        case.mkdir()
        (case / "input.png").write_bytes(b"not a png")
        (case / "expected.error").write_text("PXL006\n", encoding="utf-8")
        self.stub_run((3, "", "PXL006: check rejects png\n"),
                      (3, "", "PXL002: wrong code\n"))
        report = self.conformance.Report()
        self.conformance.check_png_case("stub", "base", case, report, self.tmp / "work")
        self.assertEqual(0, report.ok)
        self.assertEqual(1, len(report.failures))
        self.assertIn("compile stderr code PXL002, want PXL006", report.failures[0])

    def test_png_negative_wrong_compile_reason_is_failure(self):
        case = self.tmp / "neg-png-wrong-reason"
        case.mkdir()
        (case / "input.png").write_bytes(b"not a png")
        (case / "expected.error").write_text("PXL006\n", encoding="utf-8")
        (case / "expected.error_detail").write_text("bad signature\n", encoding="utf-8")
        self.stub_run((3, "", "PXL006: bad signature\n"),
                      (3, "", "PXL006: something else\n"))
        report = self.conformance.Report()
        self.conformance.check_png_case("stub", "base", case, report, self.tmp / "work")
        self.assertEqual(0, report.ok)
        self.assertEqual(1, len(report.failures))
        self.assertIn("stderr lacks the expected reason", report.failures[0])

    def write_size_case(self, name, body):
        case = self.tmp / name
        case.mkdir()
        (case / "entry.pxl").write_bytes(body)
        return case

    def test_size_from_document_accepts_bom_and_integral_floats(self):
        case = self.write_size_case(
            "bom-float", b'\xef\xbb\xbf{"width": 4.0, "height": 2.0}')
        self.assertEqual((4, 2), self.conformance._size_from_document(case))

    def test_size_from_document_rejects_non_integral_float(self):
        case = self.write_size_case("half-float", b'{"width": 4.5, "height": 2.0}')
        self.assertIsNone(self.conformance._size_from_document(case))

    def test_size_from_document_keeps_direct_integers(self):
        case = self.write_size_case("int-size", b'{"width": 4, "height": 2}')
        self.assertEqual((4, 2), self.conformance._size_from_document(case))

    def test_positive_missing_expected_size_is_failure(self):
        case = self.tmp / "no-size"
        case.mkdir()
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        png = minimal_png(4, 2, bytes(4 * 2 * 4))
        (self.tmp / "work").mkdir()

        def fake(binary, argv, workdir):
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            return 0, "", ""

        self.conformance.run = fake
        report = self.conformance.Report()
        self.conformance.check_case("stub", "base", case, "compile", report, self.tmp / "work")
        self.assertEqual(0, report.ok)
        self.assertEqual(1, len(report.failures), report.failures)
        self.assertIn("cannot determine expected size", report.failures[0])

    def write_bindings(self, case_dir, targets):
        case_dir.mkdir(parents=True, exist_ok=True)
        (case_dir / "bindings.json").write_text(
            json.dumps({"targets": targets}), encoding="utf-8")

    def test_targets_of_rejects_duplicate_names(self):
        case = self.tmp / "dup-targets"
        self.write_bindings(case, [{"name": "copper", "bindings": {}},
                                   {"name": "copper", "bindings": {}}])
        with self.assertRaises(ValueError):
            self.conformance.targets_of(case)

    def test_targets_of_rejects_invalid_name(self):
        case = self.tmp / "bad-name"
        self.write_bindings(case, [{"name": "Bad Name", "bindings": {}}])
        with self.assertRaises(ValueError):
            self.conformance.targets_of(case)

    def test_targets_of_bindings_form_requires_two_targets(self):
        corpus = self.make_corpus()
        (corpus / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\nbindings-one\tbindings\t-\tentry.pxl\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "bindings-one"
        self.write_bindings(case, [{"name": "only", "bindings": {}}])
        old = self.conformance.CONF
        try:
            self.conformance.CONF = corpus
            with self.assertRaises(ValueError):
                self.conformance.targets_of(case)
        finally:
            self.conformance.CONF = old

    def test_targets_of_bindings_form_single_target_accepted_without_bindings_form(self):
        corpus = self.make_corpus()
        index = corpus / "v1" / "CASES.tsv"
        index.write_text("case\tform\tdefect\texpected\tnotes\nbindings-one\tsingle\t-\tentry.pxl,pixels\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "bindings-one"
        self.write_bindings(case, [{"name": "only", "bindings": {}}])
        old = self.conformance.CONF
        try:
            self.conformance.CONF = corpus
            self.assertEqual([("only", {})], self.conformance.targets_of(case))
            index.unlink()
            self.assertEqual([("only", {})], self.conformance.targets_of(case))
        finally:
            self.conformance.CONF = old

    def test_targets_of_bindings_form_accepts_two_distinct_targets(self):
        corpus = self.make_corpus()
        (corpus / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\nbindings-two\tbindings\t-\tentry.pxl\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "bindings-two"
        self.write_bindings(case, [{"name": "copper", "bindings": {"base_color": "B87333FF"}},
                                   {"name": "iron", "bindings": {}}])
        old = self.conformance.CONF
        try:
            self.conformance.CONF = corpus
            self.assertEqual([("copper", {"base_color": "B87333FF"}), ("iron", {})],
                             self.conformance.targets_of(case))
        finally:
            self.conformance.CONF = old


    def test_targets_of_bindings_form_rejects_flat_object(self):
        corpus = self.make_corpus()
        index = corpus / "v1" / "CASES.tsv"
        index.write_text("case\tform\tdefect\texpected\tnotes\nbindings-flat\tbindings\t-\tentry.pxl\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "bindings-flat"
        case.mkdir(parents=True)
        (case / "bindings.json").write_text('{"base_color": "B87333FF"}', encoding="utf-8")
        old = self.conformance.CONF
        try:
            self.conformance.CONF = corpus
            with self.assertRaises(ValueError) as caught:
                self.conformance.targets_of(case)
            self.assertIn("targets array", str(caught.exception))
            # 非 form=bindings（或未索引）的扁平对象仍按单目标通过。
            index.write_text("case\tform\tdefect\texpected\tnotes\nbindings-flat\tsingle\t-\tentry.pxl,pixels\t-\n", encoding="utf-8")
            self.assertEqual([(None, {"base_color": "B87333FF"})],
                             self.conformance.targets_of(case))
            index.unlink()
            self.assertEqual([(None, {"base_color": "B87333FF"})],
                             self.conformance.targets_of(case))
        finally:
            self.conformance.CONF = old

    def test_targets_of_bindings_form_requires_bindings_file(self):
        corpus = self.make_corpus()
        index = corpus / "v1" / "CASES.tsv"
        index.write_text("case\tform\tdefect\texpected\tnotes\nbindings-missing\tbindings\t-\tentry.pxl\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "bindings-missing"
        case.mkdir(parents=True)
        old = self.conformance.CONF
        try:
            self.conformance.CONF = corpus
            with self.assertRaises(ValueError) as caught:
                self.conformance.targets_of(case)
            self.assertIn("targets array", str(caught.exception))
            index.write_text("case\tform\tdefect\texpected\tnotes\nbindings-missing\tsingle\t-\tentry.pxl,pixels\t-\n", encoding="utf-8")
            self.assertEqual([(None, {})], self.conformance.targets_of(case))
            index.unlink()
            self.assertEqual([(None, {})], self.conformance.targets_of(case))
        finally:
            self.conformance.CONF = old

    def test_bindings_form_flat_object_fails_conformance_main(self):
        corpus = self.make_corpus()
        (corpus / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\nbindings-flat\tbindings\t-\tentry.pxl\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "bindings-flat"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "notes.md").write_text("notes\n", encoding="utf-8")
        (case / "bindings.json").write_text('{"base_color": "B87333FF"}', encoding="utf-8")
        # form=bindings may carry only named target oracles: a default expected.pixels.sha256
        # is itself a shape violation and would fail before targets_of reports the flat object.
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"))
        self.assertEqual(1, code)
        self.assertIn("FAIL v1/bindings-flat", out)
        self.assertIn("targets array", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)

    def test_graph_asset_dependencies_are_not_cases(self):
        corpus = self.make_corpus()
        self.conformance.CONF = corpus
        graph = corpus / "v1" / "cases" / "graph-asset-names"
        graph.mkdir(parents=True)
        (graph / "entry.pxl").write_text("{}", encoding="utf-8")
        (graph / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        parts = graph / "parts"
        parts.mkdir()
        (parts / "entry.pxl").write_text("{}", encoding="utf-8")
        (parts / "expected.error").write_text("PXL006\n", encoding="utf-8")
        neg = corpus / "v1" / "cases" / "negative" / "neg-x"
        neg.mkdir(parents=True)
        (neg / "entry.pxl").write_text("{}", encoding="utf-8")
        (neg / "expected.error").write_text("PXL006\n", encoding="utf-8")
        enumerated = [(case_dir.name, mode)
                      for _suite, case_dir, mode in self.conformance.cases(["v1"])]
        self.assertIn(("graph-asset-names", "compile"), enumerated)
        self.assertIn(("neg-x", "negative"), enumerated)
        self.assertNotIn("parts", [name for name, _mode in enumerated])

    def test_batch_member_asset_subdirectories_are_not_cases(self):
        corpus = self.make_corpus()
        self.conformance.CONF = corpus
        batch = self.make_batch("batch-graph", ["alpha"])
        member = batch / "members" / "alpha"
        (member / "expected.pxl").write_text("{}", encoding="utf-8")
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        sub = member / "sub"
        sub.mkdir()
        (sub / "entry.pxl").write_text("{}", encoding="utf-8")
        (sub / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        enumerated = [(case_dir.name, mode)
                      for _suite, case_dir, mode in self.conformance.cases(["base"])]
        self.assertIn(("batch-graph", "batch"), enumerated)
        self.assertIn(("alpha", "compile"), enumerated)
        self.assertNotIn("sub", [name for name, _mode in enumerated])
        self.assertNotIn("members", [name for name, _mode in enumerated])
        self.assertNotIn(("batch-graph", "compile"), enumerated,
                         "a batch parent is registered as batch only")

    def test_indexed_bindings_case_with_expected_error_fails_main(self):
        # form=bindings is a positive multi-target case; expected.error must not route it
        # down the negative branch and bypass every per-target pixel oracle.
        corpus = self.make_corpus()
        (corpus / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\nbindings-err\tbindings\t-\tentry.pxl\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "bindings-err"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "notes.md").write_text("notes\n", encoding="utf-8")
        (case / "expected.error").write_text("PXL012\n", encoding="utf-8")
        (case / "bindings.json").write_text(json.dumps({"targets": [
            {"name": "copper", "bindings": {}},
            {"name": "iron", "bindings": {}}]}), encoding="utf-8")
        old = self.conformance.CONF
        try:
            self.conformance.CONF = corpus
            self.assertEqual("compile", self.conformance.classify(case))
        finally:
            self.conformance.CONF = old
        code, out, _err = self.run_main("--binary", str(corpus / "no-such-binary"))
        self.assertEqual(1, code)
        self.assertIn("FAIL v1/bindings-err", out)
        self.assertIn("must not carry expected.error", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)

    def test_indexed_bindings_case_with_oracles_still_rejects_expected_error(self):
        corpus = self.make_corpus()
        (corpus / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\nbindings-err-oracles\tbindings\t-\tentry.pxl\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "bindings-err-oracles"
        case.mkdir(parents=True)
        rgba = bytes(4 * 4 * 4)
        (case / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (case / "notes.md").write_text("notes\n", encoding="utf-8")
        (case / "expected.error").write_text("PXL012\n", encoding="utf-8")
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        for target in ("copper", "iron"):
            (case / ("expected." + target + ".pixels.sha256")).write_bytes((digest).encode("utf-8"))
        (case / "bindings.json").write_text(json.dumps({"targets": [
            {"name": "copper", "bindings": {}},
            {"name": "iron", "bindings": {}}]}), encoding="utf-8")
        calls = []
        png = minimal_png(4, 4, rgba)
        old = self.conformance.CONF
        old_run = self.conformance.run
        def fake(binary, argv, workdir):
            calls.append(list(argv))
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            return 0, "", ""
        try:
            self.conformance.CONF = corpus
            self.conformance.run = fake
            report = self.conformance.Report()
            self.conformance.check_case("stub", "v1", case, "compile", report,
                                        self.tmp / "work")
        finally:
            self.conformance.run = old_run
            self.conformance.CONF = old
        self.assertEqual([], calls, "expected.error guard must fire before any compile")
        self.assertEqual(0, report.ok)
        self.assertEqual(1, len(report.failures), report.failures)
        self.assertIn("must not carry expected.error", report.failures[0])
        self.assertIn("expected.<name>.pixels.sha256", report.failures[0])

    def test_unindexed_negative_case_still_passes(self):
        case = self.tmp / "neg-plain"
        case.mkdir()
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "expected.error").write_text("PXL006\n", encoding="utf-8")
        old = self.conformance.CONF
        try:
            self.conformance.CONF = self.tmp
            self.assertEqual("negative", self.conformance.classify(case))
        finally:
            self.conformance.CONF = old
        self.stub_run((3, "", "PXL006: nope\n"), (3, "", "PXL006: nope\n"))
        report = self.conformance.Report()
        self.conformance.check_case("stub", "base", case, "negative", report,
                                    self.tmp / "work")
        self.assertEqual([], report.failures)
        self.assertEqual(1, report.ok)

    def test_parallel_worker_output_paths_are_unique_across_batches(self):
        corpus = self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        png = minimal_png(4, 4, rgba)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        members = []
        for batch in ("batch-a", "batch-b"):
            case = corpus / "v1" / "cases" / batch / "members" / "overlay"
            case.mkdir(parents=True)
            (case / "expected.pxl").write_text('{"width": 4, "height": 4}',
                                              encoding="utf-8")
            (case / "expected.pixels.sha256").write_bytes((digest).encode("utf-8"))
            members.append(case)
        observed = []
        old = self.conformance.CONF
        old_run = self.conformance.run
        def fake(binary, argv, workdir):
            out = argv[argv.index("-o") + 1]
            observed.append(out)
            Path(out).write_bytes(png)
            return 0, "", ""
        try:
            self.conformance.CONF = corpus
            self.conformance.run = fake
            work = self.tmp / "work"
            work.mkdir()
            report = self.conformance.Report()
            for case in members:
                self.conformance.check_case("stub", "v1", case, "compile", report, work)
        finally:
            self.conformance.run = old_run
            self.conformance.CONF = old
        self.assertEqual([], report.failures)
        self.assertEqual(2, report.ok)
        self.assertEqual(2, len(observed))
        self.assertEqual(2, len(set(observed)), observed)

    def test_expected_size_of_uses_own_suite_row_not_bare_name(self):
        corpus = self.make_corpus()
        (corpus / "CASES.tsv").write_text(
            "case\tsize\nsame-name\t1x1\n", encoding="utf-8")
        base = corpus / "cases" / "same-name"
        base.mkdir(parents=True)
        (base / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        v1 = corpus / "v1" / "cases" / "same-name"
        v1.mkdir(parents=True)
        rgba = bytes(4 * 4 * 4)
        (v1 / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (v1 / "expected.pixels.sha256").write_bytes(
            (hashlib.sha256(rgba).hexdigest() + "\n").encode("utf-8"))
        old = self.conformance.CONF
        old_run = self.conformance.run
        observed = []
        png = minimal_png(4, 4, rgba)
        def fake(binary, argv, workdir):
            observed.append(argv[argv.index("-o") + 1])
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            return 0, "", ""
        try:
            self.conformance.CONF = corpus
            self.assertEqual((1, 1), self.conformance.expected_size_of(base))
            self.assertEqual((4, 4), self.conformance.expected_size_of(v1))
            self.conformance.run = fake
            report = self.conformance.Report()
            work = self.tmp / "work"
            work.mkdir()
            self.conformance.check_case("stub", "v1", v1, "compile", report, work)
        finally:
            self.conformance.run = old_run
            self.conformance.CONF = old
        self.assertEqual(1, len(observed))
        self.assertEqual([], report.failures, "v1 case must not borrow the base 1x1 size")
        self.assertEqual(1, report.ok)

    def test_case_identity_distinguishes_nested_path_from_flat_underscore_name(self):
        corpus = self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        png = minimal_png(4, 4, rgba)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        nested = corpus / "v1" / "cases" / "a" / "b"
        flat = corpus / "v1" / "cases" / "a__b"
        for case in (nested, flat):
            case.mkdir(parents=True)
            (case / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
            (case / "expected.pixels.sha256").write_bytes((digest).encode("utf-8"))
        observed = []
        old = self.conformance.CONF
        old_run = self.conformance.run
        def fake(binary, argv, workdir):
            out = argv[argv.index("-o") + 1]
            observed.append(out)
            Path(out).write_bytes(png)
            return 0, "", ""
        try:
            self.conformance.CONF = corpus
            nested_id = self.conformance.case_identity("v1", nested)
            flat_id = self.conformance.case_identity("v1", flat)
            self.assertNotEqual(nested_id, flat_id,
                                "nested a/b and flat a__b must not share a worker stem")
            for stem in (nested_id, flat_id):
                self.assertNotIn("/", stem)
                self.assertNotIn("\\", stem)
                self.assertNotIn(":", stem)
            self.conformance.run = fake
            work = self.tmp / "work"
            work.mkdir()
            report = self.conformance.Report()
            for case in (nested, flat):
                self.conformance.check_case("stub", "v1", case, "compile", report, work)
        finally:
            self.conformance.run = old_run
            self.conformance.CONF = old
        self.assertEqual([], report.failures)
        self.assertEqual(2, report.ok)
        self.assertEqual(2, len(observed))
        self.assertEqual(2, len(set(observed)), observed)

    def test_indexed_bindings_dir_with_manifest_is_compile_and_fails_main(self):
        # A form=bindings row makes the directory a single compile case even when a
        # sibling manifest.tsv is present: the batch branch must not swallow it and its
        # members must not be enumerated as standalone cases.
        corpus = self.make_corpus()
        (corpus / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\nmasked\tbindings\t-\tentry.pxl\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "masked"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "bindings.json").write_text(json.dumps({"targets": [
            {"name": "copper", "bindings": {}},
            {"name": "iron", "bindings": {}}]}), encoding="utf-8")
        (case / "expected.error").write_text("PXL012\n", encoding="utf-8")
        (case / "manifest.tsv").write_text(
            "member\tinput\tencoding\tcolors\nok\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n", encoding="utf-8")
        member = case / "members" / "ok"
        member.mkdir(parents=True)
        (member / "entry.pxl").write_text("{}", encoding="utf-8")
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        old = self.conformance.CONF
        try:
            self.conformance.CONF = corpus
            enumerated = [(path.relative_to(corpus / "v1" / "cases").as_posix(), mode)
                          for _suite, path, mode in self.conformance.cases(["v1"])]
        finally:
            self.conformance.CONF = old
        self.assertEqual([("masked", "compile")], enumerated)
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"))
        self.assertEqual(1, code)
        self.assertIn("FAIL v1/masked", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)

    def test_indexed_bindings_dir_with_only_error_detail_is_enumerated_and_fails(self):
        corpus = self.make_corpus()
        (corpus / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\nbindings-detail\tbindings\t-\tentry.pxl\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "bindings-detail"
        case.mkdir(parents=True)
        (case / "expected.error_detail").write_text("bad signature\n", encoding="utf-8")
        old = self.conformance.CONF
        try:
            self.conformance.CONF = corpus
            enumerated = [(path.name, mode)
                          for _suite, path, mode in self.conformance.cases(["v1"])]
        finally:
            self.conformance.CONF = old
        self.assertEqual([("bindings-detail", "compile")], enumerated)
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"))
        self.assertEqual(1, code)
        self.assertIn("FAIL v1/bindings-detail", out)
        self.assertIn("form=bindings case has no entry.pxl", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)

    def test_indexed_bindings_dir_with_manifest_and_oracles_fails(self):
        corpus = self.make_corpus()
        (corpus / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\nmasked-oracles\tbindings\t-\tentry.pxl\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "masked-oracles"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "bindings.json").write_text(json.dumps({"targets": [
            {"name": "copper", "bindings": {}},
            {"name": "iron", "bindings": {}}]}), encoding="utf-8")
        for target in ("copper", "iron"):
            (case / ("expected." + target + ".pixels.sha256")).write_bytes((
                "0" * 64).encode("utf-8"))
        (case / "manifest.tsv").write_text(
            "member\tinput\tencoding\tcolors\nok\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n", encoding="utf-8")
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"))
        self.assertEqual(1, code)
        self.assertIn("FAIL v1/masked-oracles", out)
        self.assertIn("must not carry batch manifest.tsv", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)

    def test_worker_stem_distinguishes_hyphenated_case_and_target_collisions(self):
        corpus = self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        png = minimal_png(4, 4, rgba)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        cases = []
        for case_name, target in (("foo", "dark-iron"), ("foo-dark", "iron")):
            case = corpus / "v1" / "cases" / case_name
            case.mkdir(parents=True)
            (case / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
            (case / "bindings.json").write_text(json.dumps({"targets": [
                {"name": target, "bindings": {}}]}), encoding="utf-8")
            (case / ("expected." + target + ".pixels.sha256")).write_bytes((
                digest).encode("utf-8"))
            cases.append((case_name, target, case))
        old_conf = self.conformance.CONF
        old_run = self.conformance.run
        observed = []
        def fake(binary, argv, workdir):
            out = argv[argv.index("-o") + 1]
            observed.append(out)
            Path(out).write_bytes(png)
            return 0, "", ""
        try:
            self.conformance.CONF = corpus
            self.conformance.run = fake
            first = self.conformance.worker_stem("v1", cases[0][2], cases[0][1])
            second = self.conformance.worker_stem("v1", cases[1][2], cases[1][1])
            self.assertNotEqual(first, second)
            report = self.conformance.Report()
            work = self.tmp / "work"
            work.mkdir()
            for _name, _target, case in cases:
                self.conformance.check_case("stub", "v1", case, "compile", report, work)
        finally:
            self.conformance.run = old_run
            self.conformance.CONF = old_conf
        self.assertEqual([], report.failures)
        self.assertEqual(2, report.ok)
        self.assertEqual(2, len(observed))
        self.assertEqual(2, len(set(observed)), observed)

    def test_worker_stem_is_bounded_for_long_names(self):
        corpus = self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        png = minimal_png(4, 4, rgba)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        long_case = "c" * 120
        long_target = "t" * 131
        case = corpus / "v1" / "cases" / long_case
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (case / "bindings.json").write_text(json.dumps({"targets": [
            {"name": long_target, "bindings": {}}]}), encoding="utf-8")
        (case / ("expected." + long_target + ".pixels.sha256")).write_bytes((
            digest).encode("utf-8"))
        percent_case = "abc%" * 43
        case2 = corpus / "v1" / "cases" / percent_case
        case2.mkdir(parents=True)
        (case2 / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (case2 / "expected.pixels.sha256").write_bytes((digest).encode("utf-8"))
        old_conf = self.conformance.CONF
        old_run = self.conformance.run
        observed = []
        def fake(binary, argv, workdir):
            out = argv[argv.index("-o") + 1]
            observed.append(out)
            Path(out).write_bytes(png)
            return 0, "", ""
        try:
            self.conformance.CONF = corpus
            self.conformance.run = fake
            self.assertLessEqual(
                len(self.conformance.worker_stem("v1", case, long_target)), 97)
            self.assertLessEqual(
                len(self.conformance.worker_stem("v1", case2, None)), 97)
            report = self.conformance.Report()
            work = self.tmp / "work"
            work.mkdir()
            self.conformance.check_case("stub", "v1", case, "compile", report, work)
            self.conformance.check_case("stub", "v1", case2, "compile", report, work)
        finally:
            self.conformance.run = old_run
            self.conformance.CONF = old_conf
        self.assertEqual([], report.failures)
        self.assertEqual(2, report.ok)
        self.assertEqual(2, len(observed))
        self.assertEqual(2, len(set(observed)), observed)

    def test_v1_descriptive_size_column_does_not_override_document(self):
        corpus = self.make_corpus()
        (corpus / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\tsize\nsingle-fill-4x4\tsingle\t-\tentry.pxl,pixels\t-\t2x8\n", encoding="utf-8")
        v1 = corpus / "v1" / "cases" / "single-fill-4x4"
        v1.mkdir(parents=True)
        (v1 / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (v1 / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        (corpus / "CASES.tsv").write_text(
            "case\tsize\nbase-4x4\t1x1\n", encoding="utf-8")
        base = corpus / "cases" / "base-4x4"
        base.mkdir(parents=True)
        (base / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        old = self.conformance.CONF
        try:
            self.conformance.CONF = corpus
            self.assertEqual((4, 4), self.conformance.expected_size_of(v1))
            self.assertEqual((1, 1), self.conformance.expected_size_of(base))
        finally:
            self.conformance.CONF = old

    def test_non_object_bindings_json_raises_value_error_and_fails_main(self):
        case = self.tmp / "list-bindings"
        case.mkdir()
        (case / "bindings.json").write_text("[]", encoding="utf-8")
        with self.assertRaises(ValueError):
            self.conformance.targets_of(case)
        corpus = self.make_corpus()
        main_case = corpus / "v1" / "cases" / "list-bindings"
        main_case.mkdir(parents=True)
        (main_case / "entry.pxl").write_text("{}", encoding="utf-8")
        (main_case / "bindings.json").write_text("[]", encoding="utf-8")
        (main_case / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"))
        self.assertEqual(1, code)
        self.assertIn("FAIL v1/list-bindings", out)
        self.assertIn("bindings.json is not an object", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)

    def test_invalid_binding_value_raises_value_error_for_targets_and_main(self):
        with self.assertRaises(ValueError):
            self.conformance.binding_text([])
        corpus = self.make_corpus()
        case = corpus / "v1" / "cases" / "bad-binding-value"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "notes.md").write_text("notes\n", encoding="utf-8")
        (case / "bindings.json").write_text(json.dumps({"targets": [
            {"name": "a", "bindings": {"x": []}}]}), encoding="utf-8")
        (case / "expected.a.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        old = self.conformance.CONF
        try:
            self.conformance.CONF = corpus
            # Round-16 finding 9: targets_of validates convertibility itself, so an
            # unsupported binding value is rejected before the case is ever compiled.
            with self.assertRaises(ValueError) as caught:
                self.conformance.targets_of(case)
            self.assertIn("unsupported binding value", str(caught.exception))
            with self.assertRaises(ValueError):
                self.conformance.bind_args({"x": []})
        finally:
            self.conformance.CONF = old
        code, out, _ = self.run_main("--binary", str(corpus / "no-such-binary"))
        self.assertEqual(1, code)
        self.assertIn("FAIL v1/bad-binding-value", out)
        self.assertIn("unsupported binding value", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)

class DeterminismGateGuardTest(unittest.TestCase):
    def setUp(self):
        self.determinism = load("determinism")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "determinism" / str(os.getpid())
        self.tmp.mkdir(parents=True)

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def test_relative_work_dir_is_resolved_against_case_cwd(self):
        case = self.tmp / "corpus" / "positive"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        seen = []
        original_observe = self.determinism.observe
        original_doc = self.determinism.corpus.document_of
        original_targets = self.determinism.corpus.targets_of
        original_bind = self.determinism.corpus.bind_args
        try:
            self.determinism.observe = lambda binary, cwd, argv, out_path, env: (
                seen.append((argv, out_path)), (0, b"", b"", "digest", "<missing>"))[1]
            self.determinism.corpus.document_of = lambda d: "entry.pxl"
            self.determinism.corpus.targets_of = lambda d: [(None, {})]
            self.determinism.corpus.bind_args = lambda values: []
            old = os.getcwd()
            try:
                os.chdir(str(self.tmp))
                self.determinism.check_case("binary", "v1", case, "compile", "relative-work")
            finally:
                os.chdir(old)
        finally:
            self.determinism.observe = original_observe
            self.determinism.corpus.document_of = original_doc
            self.determinism.corpus.targets_of = original_targets
            self.determinism.corpus.bind_args = original_bind
        out_path = seen[0][1]
        self.assertTrue(out_path.is_absolute(),
                        "the -o path handed to the compiler must be absolute")
        self.assertEqual(self.tmp.resolve(), out_path.parent.parent,
                         "relative work dir must resolve against the gate's cwd, not the case dir")

    def test_exit_zero_without_output_is_a_failure(self):
        case = self.tmp / "corpus" / "positive"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "expected.dependencies.tsv").write_text("entry\tpxl\tentry.pxl\n", encoding="utf-8")
        original_observe = self.determinism.observe
        original_doc = self.determinism.corpus.document_of
        original_targets = self.determinism.corpus.targets_of
        original_bind = self.determinism.corpus.bind_args
        try:
            # Both runs claim success without writing anything: identical observations, but
            # the gate must not accept that as deterministic.
            self.determinism.observe = lambda binary, cwd, argv, out_path, env: (
                0, b"", b"", "", "<missing>")
            self.determinism.corpus.document_of = lambda d: "entry.pxl"
            self.determinism.corpus.targets_of = lambda d: [(None, {})]
            self.determinism.corpus.bind_args = lambda values: []
            _, _, failures = self.determinism.check_case(
                "binary", "v1", case, "compile", self.tmp / "work")
        finally:
            self.determinism.observe = original_observe
            self.determinism.corpus.document_of = original_doc
            self.determinism.corpus.targets_of = original_targets
            self.determinism.corpus.bind_args = original_bind
        self.assertTrue(failures, "successful exit with no output must not pass the gate")

    def test_invalid_bindings_are_reported_not_raised(self):
        corpus = self.tmp / "corpus"
        (corpus / "cases").mkdir(parents=True)
        (corpus / "v1" / "cases").mkdir(parents=True)
        (corpus / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\nbindings-flat\tbindings\t-\tentry.pxl\t-\n", encoding="utf-8")
        case = corpus / "v1" / "cases" / "bindings-flat"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "bindings.json").write_text('{"base_color": "B87333FF"}', encoding="utf-8")
        (case / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        old = self.determinism.corpus.CONF
        try:
            self.determinism.corpus.CONF = corpus
            compared, was_skipped, failures = self.determinism.check_case(
                "no-such-binary", "v1", case, "compile", self.tmp / "work")
            self.assertEqual(0, compared)
            self.assertFalse(was_skipped)
            self.assertEqual(1, len(failures))
            self.assertEqual("v1/bindings-flat", failures[0][0])
            self.assertIn("invalid bindings", failures[0][1])
            argv = sys.argv
            out = io.StringIO()
            try:
                sys.argv = ["determinism.py", "--binary", str(corpus / "no-such-binary"),
                            "--conformance-dir", str(corpus),
                            "--work-dir", str(self.tmp / "work")]
                with contextlib.redirect_stdout(out):
                    code = self.determinism.main()
            finally:
                sys.argv = argv
            self.assertEqual(1, code)
            self.assertIn("v1/bindings-flat", out.getvalue())
            self.assertIn("invalid bindings", out.getvalue())
        finally:
            self.determinism.corpus.CONF = old

    def test_parallel_stamps_are_unique_across_batches(self):
        corpus = self.tmp / "corpus"
        (corpus / "cases").mkdir(parents=True)
        (corpus / "v1" / "cases").mkdir(parents=True)
        seen = []
        def fake(binary, args, cwd, extra_env=None):
            out = args[args.index("-o") + 1]
            seen.append(out)
            Path(out).write_bytes(b"png")
            return 0, b"", b""
        old_conf = self.determinism.corpus.CONF
        old_run = self.determinism.run
        try:
            self.determinism.corpus.CONF = corpus
            self.determinism.run = fake
            work = self.tmp / "work"
            work.mkdir()
            for batch in ("batch-a", "batch-b"):
                case = corpus / "v1" / "cases" / batch / "members" / "overlay"
                case.mkdir(parents=True)
                (case / "expected.pxl").write_text("{}", encoding="utf-8")
                compared, was_skipped, failures = self.determinism.check_case(
                    "stub", "v1", case, "compile", work)
                self.assertEqual(1, compared)
                self.assertFalse(was_skipped)
                self.assertEqual([], failures)
        finally:
            self.determinism.run = old_run
            self.determinism.corpus.CONF = old_conf
        self.assertEqual(4, len(seen), seen)
        self.assertEqual(2, len(set(seen)), seen)
        self.assertEqual(1, len(set(seen[:2])), "both runs of one target share its path")
        self.assertNotEqual(seen[0], seen[2], "two batches must not share the same stamp")

    def test_batch_parent_with_document_is_not_compared(self):
        corpus = self.tmp / "corpus"
        (corpus / "cases").mkdir(parents=True)
        (corpus / "v1" / "cases").mkdir(parents=True)
        parent = corpus / "v1" / "cases" / "batch-own-doc"
        member = parent / "members" / "m1"
        member.mkdir(parents=True)
        (parent / "manifest.tsv").write_text(
            "member\tinput\tencoding\tcolors\nm1\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n", encoding="utf-8")
        (parent / "entry.pxl").write_text("{}", encoding="utf-8")
        (parent / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        (member / "expected.pxl").write_text("{}", encoding="utf-8")
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        work = self.tmp / "work"
        work.mkdir()
        seen = []
        def fake(binary, args, cwd, extra_env=None):
            seen.append((args[1], args[args.index("-o") + 1]))
            Path(args[args.index("-o") + 1]).write_bytes(b"png")
            return 0, b"", b""
        old_conf = self.determinism.corpus.CONF
        old_run = self.determinism.run
        argv = sys.argv
        out = io.StringIO()
        try:
            self.determinism.corpus.CONF = corpus
            self.determinism.run = fake
            compared, was_skipped, failures = self.determinism.check_case(
                "stub", "v1", parent, "batch", work)
            self.assertEqual((0, True, []), (compared, was_skipped, failures))
            self.assertEqual([], seen)
            sys.argv = ["determinism.py", "--binary", str(self.tmp / "no-such-binary"),
                        "--conformance-dir", str(corpus), "--work-dir", str(work)]
            with contextlib.redirect_stdout(out):
                code = self.determinism.main()
        finally:
            sys.argv = argv
            self.determinism.run = old_run
            self.determinism.corpus.CONF = old_conf
        self.assertEqual(0, code, out.getvalue())
        self.assertIn("targets 1, skipped 1, nondeterministic 0", out.getvalue())
        self.assertEqual(2, len(seen), seen)
        self.assertEqual(["expected.pxl", "expected.pxl"],
                         [doc for doc, _path in seen])

    def test_repeated_exit_four_is_infrastructure_failure(self):
        corpus = self.tmp / "corpus"
        (corpus / "cases").mkdir(parents=True)
        (corpus / "v1" / "cases").mkdir(parents=True)
        case = corpus / "v1" / "cases" / "io-broken"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        old_conf = self.determinism.corpus.CONF
        old_run = self.determinism.run
        def fake(binary, args, cwd, extra_env=None):
            return 4, b"", b"CLI003: cannot write output\n"
        try:
            self.determinism.corpus.CONF = corpus
            self.determinism.run = fake
            compared, was_skipped, failures = self.determinism.check_case(
                "stub", "v1", case, "compile", self.tmp / "work")
            self.assertEqual(1, compared)
            self.assertFalse(was_skipped)
            self.assertEqual(1, len(failures), failures)
            self.assertIn("infrastructure failure exit 4/4", failures[0][0])
            argv = sys.argv
            out = io.StringIO()
            try:
                sys.argv = ["determinism.py", "--binary",
                            str(corpus / "no-such-binary"),
                            "--conformance-dir", str(corpus),
                            "--work-dir", str(self.tmp / "work")]
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                    code = self.determinism.main()
            finally:
                sys.argv = argv
        finally:
            self.determinism.run = old_run
            self.determinism.corpus.CONF = old_conf
        self.assertEqual(1, code)
        self.assertIn("targets 1, skipped 0, nondeterministic 1", out.getvalue())

    def test_malformed_bindings_and_binding_values_are_reported_not_raised(self):
        corpus = self.tmp / "corpus"
        (corpus / "cases").mkdir(parents=True)
        (corpus / "v1" / "cases").mkdir(parents=True)
        bad_json = corpus / "v1" / "cases" / "bad-json"
        bad_json.mkdir(parents=True)
        (bad_json / "entry.pxl").write_text("{}", encoding="utf-8")
        (bad_json / "bindings.json").write_text("[]", encoding="utf-8")
        bad_value = corpus / "v1" / "cases" / "bad-value"
        bad_value.mkdir(parents=True)
        (bad_value / "entry.pxl").write_text("{}", encoding="utf-8")
        (bad_value / "bindings.json").write_text(json.dumps({"targets": [
            {"name": "a", "bindings": {"x": []}}]}), encoding="utf-8")
        old_conf = self.determinism.corpus.CONF
        old_run = self.determinism.run
        calls = []
        self.determinism.run = lambda binary, args, cwd, extra_env=None: (
            calls.append(args), (0, b"", b""))[1]
        try:
            self.determinism.corpus.CONF = corpus
            compared, was_skipped, failures = self.determinism.check_case(
                "stub", "v1", bad_json, "compile", self.tmp / "work")
            self.assertEqual((0, False), (compared, was_skipped))
            self.assertEqual(1, len(failures), failures)
            self.assertEqual("v1/bad-json", failures[0][0])
            self.assertIn("invalid bindings", failures[0][1])
            self.assertIn("bindings.json is not an object", failures[0][1])
            compared, was_skipped, failures = self.determinism.check_case(
                "stub", "v1", bad_value, "compile", self.tmp / "work")
            self.assertEqual((0, False), (compared, was_skipped))
            self.assertEqual(1, len(failures), failures)
            self.assertEqual("v1/bad-value", failures[0][0])
            self.assertIn("invalid bindings", failures[0][1])
            self.assertIn("unsupported binding value", failures[0][1])
            self.assertEqual([], calls)
            argv = sys.argv
            out = io.StringIO()
            try:
                sys.argv = ["determinism.py", "--binary",
                            str(corpus / "no-such-binary"),
                            "--conformance-dir", str(corpus),
                            "--work-dir", str(self.tmp / "work")]
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                    code = self.determinism.main()
            finally:
                sys.argv = argv
        finally:
            self.determinism.run = old_run
            self.determinism.corpus.CONF = old_conf
        self.assertEqual(1, code)
        self.assertIn("targets 0, skipped 0, nondeterministic 2", out.getvalue())
        self.assertIn("v1/bad-json", out.getvalue())
        self.assertIn("invalid bindings", out.getvalue())

    def test_hyphen_collision_stamps_are_distinct(self):
        corpus = self.tmp / "corpus"
        (corpus / "cases").mkdir(parents=True)
        (corpus / "v1" / "cases").mkdir(parents=True)
        cases = []
        for case_name, target in (("foo", "dark-iron"), ("foo-dark", "iron")):
            case = corpus / "v1" / "cases" / case_name
            case.mkdir(parents=True)
            (case / "entry.pxl").write_text("{}", encoding="utf-8")
            (case / "bindings.json").write_text(json.dumps({"targets": [
                {"name": target, "bindings": {}}]}), encoding="utf-8")
            (case / ("expected." + target + ".pixels.sha256")).write_bytes((
                "0" * 64).encode("utf-8"))
            cases.append(case)
        observed = []
        png = minimal_png(4, 4, bytes(4 * 4 * 4))
        def fake(binary, args, cwd, extra_env=None):
            out = args[args.index("-o") + 1]
            observed.append(out)
            Path(out).write_bytes(png)
            return 0, b"", b""
        old_conf = self.determinism.corpus.CONF
        old_run = self.determinism.run
        try:
            self.determinism.corpus.CONF = corpus
            self.determinism.run = fake
            work = self.tmp / "work"
            work.mkdir()
            for case in cases:
                compared, was_skipped, failures = self.determinism.check_case(
                    "stub", "v1", case, "compile", work)
                self.assertEqual((1, False, []), (compared, was_skipped, failures))
        finally:
            self.determinism.run = old_run
            self.determinism.corpus.CONF = old_conf
        self.assertEqual(4, len(observed), observed)
        self.assertEqual(observed[0], observed[1])
        self.assertEqual(observed[2], observed[3])
        self.assertNotEqual(observed[0], observed[2],
                            "foo/dark-iron and foo-dark/iron must not share a stamp")

    def test_long_case_and_target_stamps_stay_bounded(self):
        corpus = self.tmp / "corpus"
        (corpus / "cases").mkdir(parents=True)
        (corpus / "v1" / "cases").mkdir(parents=True)
        long_target = "t" * 131
        long_case = corpus / "v1" / "cases" / ("c" * 120)
        long_case.mkdir(parents=True)
        (long_case / "entry.pxl").write_text("{}", encoding="utf-8")
        (long_case / "bindings.json").write_text(json.dumps({"targets": [
            {"name": long_target, "bindings": {}}]}), encoding="utf-8")
        (long_case / "expected.dependencies.tsv").write_text(
            "entry\tpxl\tentry.pxl\n", encoding="utf-8")
        percent_case = corpus / "v1" / "cases" / ("abc%" * 43)
        percent_case.mkdir(parents=True)
        (percent_case / "entry.pxl").write_text("{}", encoding="utf-8")
        observed = []
        png = minimal_png(4, 4, bytes(4 * 4 * 4))
        def fake(binary, args, cwd, extra_env=None):
            out = args[args.index("-o") + 1]
            observed.append(out)
            Path(out).write_bytes(png)
            if "--deps" in args:
                Path(args[args.index("--deps") + 1]).write_bytes(b"entry\tpxl\tentry.pxl\n")
            return 0, b"", b""
        old_conf = self.determinism.corpus.CONF
        old_run = self.determinism.run
        try:
            self.determinism.corpus.CONF = corpus
            self.determinism.run = fake
            work = self.tmp / "work"
            work.mkdir()
            for case in (long_case, percent_case):
                compared, was_skipped, failures = self.determinism.check_case(
                    "stub", "v1", case, "compile", work)
                self.assertEqual((1, False, []), (compared, was_skipped, failures))
        finally:
            self.determinism.run = old_run
            self.determinism.corpus.CONF = old_conf
        self.assertEqual(4, len(observed), observed)
        for path in observed:
            self.assertLessEqual(len(Path(path).name), 110, path)

class DeterminismOnlyFilterTest(unittest.TestCase):
    def setUp(self):
        self.determinism = load("determinism")
        self.corpus = self.determinism.corpus
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "determinism_only" / str(os.getpid())
        self.tmp.mkdir(parents=True)
        self._conf = self.corpus.CONF
        self._check_case = self.determinism.check_case

    def tearDown(self):
        self.corpus.CONF = self._conf
        self.determinism.check_case = self._check_case
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def make_batch(self):
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        batch = self.tmp / "cases" / "batch-parent"
        member = batch / "members" / "alpha"
        member.mkdir(parents=True)
        (member / "expected.pxl").write_text("{}", encoding="utf-8")
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        (batch / "manifest.tsv").write_text("member\tinput\tencoding\tcolors\nalpha\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n",
                                             encoding="utf-8")
        self.corpus.CONF = self.tmp
        return batch, member

    def run_main(self, *extra):
        seen = []
        self.determinism.check_case = lambda binary, suite, case_dir, mode, tmpdir: (
            seen.append((suite, case_dir.name, mode)), (1, False, []))[1]
        argv = sys.argv
        try:
            sys.argv = ["determinism.py", "--binary", str(self.tmp / "no-such-binary"),
                        "--work-dir", str(self.tmp / "work")] + list(extra)
            with contextlib.redirect_stdout(io.StringIO()):
                code = self.determinism.main()
        finally:
            sys.argv = argv
        return code, seen

    def test_only_parent_batch_selects_member_targets(self):
        batch, member = self.make_batch()
        code, seen = self.run_main("--only", "batch-parent")
        self.assertEqual(0, code)
        names = [name for _suite, name, _mode in seen]
        self.assertIn("alpha", names,
                      "--only <batch parent> must include its runnable members")
        self.assertIn("batch-parent", names)
        self.assertIn(("base", "alpha", "compile"), seen)

    def test_only_structural_members_does_not_select_member_targets(self):
        self.make_batch()
        code, seen = self.run_main('--only', 'members')
        self.assertEqual([], seen, "structural directory 'members' must not select member cases")
        self.assertEqual(1, code)

    def test_only_single_case_name_still_selects_case(self):
        self.make_batch()
        single = self.tmp / "cases" / "single-fill-4x4"
        single.mkdir(parents=True)
        (single / "entry.pxl").write_text("{}", encoding="utf-8")
        code, seen = self.run_main("--only", "single-fill-4x4")
        self.assertEqual(0, code)
        self.assertEqual(["single-fill-4x4"], [name for _s, name, _m in seen])


class DifferentialOnlyFilterTest(unittest.TestCase):
    def setUp(self):
        self.differential = load("differential")
        self.corpus = self.differential.corpus
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "differential_only" / str(os.getpid())
        self.tmp.mkdir(parents=True)
        self._conf = self.corpus.CONF
        self._run = self.differential.run

    def tearDown(self):
        self.corpus.CONF = self._conf
        self.differential.run = self._run
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def test_only_parent_batch_compares_member_targets(self):
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        batch = self.tmp / "cases" / "batch-parent"
        member = batch / "members" / "alpha"
        member.mkdir(parents=True)
        (member / "expected.pxl").write_text("{}", encoding="utf-8")
        (batch / "manifest.tsv").write_text("member\tinput\tencoding\tcolors\nalpha\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n",
                                             encoding="utf-8")
        self.corpus.CONF = self.tmp
        calls = []
        self.differential.run = lambda command, args, cwd: (
            calls.append(args), (0, b"", b""))[1]
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java",
                        "--only", "batch-parent"]
            with contextlib.redirect_stdout(out):
                code = self.differential.main()
        finally:
            sys.argv = argv
        self.assertEqual(0, code)
        # differential runs both CLIs per target (cpp + java): one target is two calls.
        self.assertEqual(2, len(calls), "one member target must be compared with --only parent")
        self.assertIn("compared 1, mismatches 0", out.getvalue())

    def test_pixels_passes_deps_dash_and_compares_stdout(self):
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        case = self.tmp / "cases" / "diff-case"
        case.mkdir(parents=True)
        (case / "expected.pxl").write_text("{}", encoding="utf-8")
        self.corpus.CONF = self.tmp
        calls = []
        png = minimal_png(1, 1, bytes([0, 0, 0, 0]))

        def fake(command, args, cwd):
            calls.append(list(args))
            if "compile" in args:
                Path(args[args.index("-o") + 1]).write_bytes(png)
            stdout = b"cpp manifest" if "cpp" in command[0] else b"java manifest"
            return 0, stdout, b""

        self.differential.run = fake
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java",
                        "--pixels", "--only", "diff-case",
                        "--work-dir", str(self.tmp / "work")]
            with contextlib.redirect_stdout(out):
                code = self.differential.main()
        finally:
            sys.argv = argv
        self.assertNotEqual(0, code)
        self.assertIn("MISMATCH", out.getvalue())
        self.assertTrue(any("check" in args for args in calls), calls)
        self.assertTrue(any("compile" in args for args in calls), calls)
        for args in calls:
            self.assertIn("--deps", args, args)
            self.assertEqual("-", args[args.index("--deps") + 1], args)

    def test_pixels_output_paths_are_unique_across_batches(self):
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        png = minimal_png(1, 1, bytes(4))
        for batch in ("batch-a", "batch-b"):
            batch_dir = self.tmp / "v1" / "cases" / batch
            member = batch_dir / "members" / "overlay"
            member.mkdir(parents=True)
            (batch_dir / "manifest.tsv").write_text(
                "member\tinput\tencoding\tcolors\noverlay\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n",
                encoding="utf-8")
            (member / "expected.pxl").write_text("{}", encoding="utf-8")
        self.corpus.CONF = self.tmp
        observed = []
        def fake(command, args, cwd):
            if args and args[0] == "compile":
                out = args[args.index("-o") + 1]
                observed.append(out)
                Path(out).write_bytes(png)
            return 0, b"", b""
        self.differential.run = fake
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java",
                        "--pixels", "--work-dir", str(self.tmp / "work")]
            with contextlib.redirect_stdout(out):
                code = self.differential.main()
        finally:
            sys.argv = argv
        self.assertEqual(0, code, out.getvalue())
        self.assertIn("compared 2, mismatches 0", out.getvalue())
        self.assertIn("pixels compared 2, mismatches 0", out.getvalue())
        self.assertEqual(4, len(observed), observed)
        self.assertEqual(4, len(set(observed)), observed)

    def test_batch_parent_with_document_is_skipped(self):
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        batch = self.tmp / "v1" / "cases" / "batch-own-doc"
        member = batch / "members" / "m1"
        member.mkdir(parents=True)
        (batch / "manifest.tsv").write_text(
            "member\tinput\tencoding\tcolors\nm1\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n", encoding="utf-8")
        (batch / "entry.pxl").write_text("{}", encoding="utf-8")
        (member / "expected.pxl").write_text("{}", encoding="utf-8")
        self.corpus.CONF = self.tmp
        calls = []
        def fake(command, args, cwd):
            calls.append(list(args))
            return 0, b"", b""
        self.differential.run = fake
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java"]
            with contextlib.redirect_stdout(out):
                code = self.differential.main()
        finally:
            sys.argv = argv
        self.assertEqual(0, code, out.getvalue())
        self.assertIn("compared 1, mismatches 0", out.getvalue())
        self.assertEqual(2, len(calls), calls)
        self.assertTrue(all(args[1] == "expected.pxl" for args in calls), calls)

    def test_invalid_bindings_is_reported_mismatch_not_crash(self):
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        case = self.tmp / "v1" / "cases" / "bad-bindings"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        (case / "bindings.json").write_text('{"targets": []}', encoding="utf-8")
        self.corpus.CONF = self.tmp
        calls = []
        self.differential.run = lambda command, args, cwd: (
            calls.append(list(args)), (0, b"", b""))[1]
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java"]
            with contextlib.redirect_stdout(out):
                code = self.differential.main()
        finally:
            sys.argv = argv
        self.assertEqual(1, code, out.getvalue())
        self.assertEqual([], calls)
        self.assertIn("MISMATCH v1/bad-bindings", out.getvalue())
        self.assertIn("compared 0, mismatches 1", out.getvalue())

    def test_malformed_bindings_report_mismatch_and_valid_case_is_compared(self):
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        bad_json = self.tmp / "v1" / "cases" / "aaa-bad-json"
        bad_json.mkdir(parents=True)
        (bad_json / "entry.pxl").write_text("{}", encoding="utf-8")
        (bad_json / "bindings.json").write_text("[]", encoding="utf-8")
        bad_value = self.tmp / "v1" / "cases" / "aab-bad-value"
        bad_value.mkdir(parents=True)
        (bad_value / "entry.pxl").write_text("{}", encoding="utf-8")
        (bad_value / "bindings.json").write_text(json.dumps({"targets": [
            {"name": "a", "bindings": {"x": []}}]}), encoding="utf-8")
        good = self.tmp / "v1" / "cases" / "zzz-good"
        good.mkdir(parents=True)
        (good / "entry.pxl").write_text("{}", encoding="utf-8")
        self.corpus.CONF = self.tmp
        calls = []
        def fake(command, args, cwd):
            calls.append(list(args))
            return 0, b"same", b""
        self.differential.run = fake
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java"]
            with contextlib.redirect_stdout(out):
                code = self.differential.main()
        finally:
            sys.argv = argv
        self.assertEqual(1, code, out.getvalue())
        self.assertIn("MISMATCH v1/aaa-bad-json", out.getvalue())
        self.assertIn("bindings.json is not an object", out.getvalue())
        self.assertIn("MISMATCH v1/aab-bad-value", out.getvalue())
        self.assertIn("unsupported binding value", out.getvalue())
        self.assertIn("compared 1, mismatches 2", out.getvalue())
        self.assertEqual(2, len(calls), calls)
        self.assertTrue(all("entry.pxl" in args for args in calls), calls)

    def test_pixels_success_compares_stderr_too(self):
        # F11: a successful compile whose stderr differs between implementations is a pixel
        # comparison mismatch, not a pass on (width, height, sha256, stdout) alone.
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        case = self.tmp / "v1" / "cases" / "diff-stderr"
        case.mkdir(parents=True)
        (case / "expected.pxl").write_text("{}", encoding="utf-8")
        self.corpus.CONF = self.tmp
        png = minimal_png(1, 1, bytes(4))
        calls = []

        def fake(command, args, cwd):
            calls.append(list(args))
            if args and args[0] == "compile":
                Path(args[args.index("-o") + 1]).write_bytes(png)
                if "cpp" in command[0]:
                    return 0, b"", b"warning: only cpp prints this\n"
                return 0, b"", b""
            return 0, b"", b""

        self.differential.run = fake
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java",
                        "--pixels", "--only", "diff-stderr",
                        "--work-dir", str(self.tmp / "work")]
            with contextlib.redirect_stdout(out):
                code = self.differential.main()
        finally:
            sys.argv = argv
        self.assertEqual(1, code, out.getvalue())
        self.assertIn("pixels compared 1, mismatches 1", out.getvalue())
        self.assertIn("PIXEL MISMATCH v1/diff-stderr", out.getvalue())
        self.assertTrue(any("compile" in args for args in calls), calls)

    def _single_case(self, name):
        (self.tmp / "cases").mkdir(parents=True, exist_ok=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True, exist_ok=True)
        case = self.tmp / "v1" / "cases" / name
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text("{}", encoding="utf-8")
        self.corpus.CONF = self.tmp

    def test_check_shared_infrastructure_failure_is_rejected(self):
        # F45-04: two identical exit 4 host I/O failures must not count as agreement.
        self._single_case("diff-infra")
        failure = (4, b"", b"CLI003: host io failed\n")
        self.differential.run = lambda command, args, cwd: failure
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java",
                        "--only", "diff-infra"]
            with contextlib.redirect_stdout(out):
                code = self.differential.main()
        finally:
            sys.argv = argv
        self.assertEqual(1, code, out.getvalue())
        self.assertIn("MISMATCH v1/diff-infra (infrastructure failure exit 4/4)", out.getvalue())
        self.assertIn("compared 1, mismatches 1", out.getvalue())

    def test_pixels_shared_crash_is_rejected(self):
        # F45-04: both CLIs exiting by signal is a crash, not a comparable compile error.
        self._single_case("diff-crash")
        crashed = (-11, b"", b"")
        self.differential.run = lambda command, args, cwd: crashed
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java",
                        "--pixels", "--only", "diff-crash", "--work-dir", str(self.tmp / "work")]
            with contextlib.redirect_stdout(out):
                code = self.differential.main()
        finally:
            sys.argv = argv
        self.assertEqual(1, code, out.getvalue())
        self.assertIn("COMPILE MISMATCH v1/diff-crash (infrastructure failure exit -11/-11)",
                      out.getvalue())

class DefaultBinaryPathTest(unittest.TestCase):
    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "default_binary" / str(os.getpid())
        self.tmp.mkdir(parents=True)

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def binary_name(self):
        return "texel-compiler-cpp" + (".exe" if os.name == "nt" else "")

    def test_prefers_existing_release_candidate(self):
        root = self.tmp / "release"
        release = root / "build" / "cpp" / "Release" / self.binary_name()
        release.parent.mkdir(parents=True)
        release.write_bytes(b"")
        self.assertEqual(release, self.conformance.default_binary_path(root))

    def test_falls_back_to_build_cpp_candidate(self):
        root = self.tmp / "empty"
        root.mkdir()
        self.assertEqual(root / "build" / "cpp" / self.binary_name(),
                         self.conformance.default_binary_path(root))

    def test_real_root_points_under_root_build_cpp(self):
        path = self.conformance.default_binary_path()
        under = ROOT / "build" / "cpp"
        self.assertIn(path.parent, (under, under / "Release"), str(path))


class RoundTwelveConformanceTest(unittest.TestCase):
    """Round-12 findings in conformance.py: index `form` decides batch shape, form=bindings
    requires entry.pxl, an empty PNG expected.error is a per-case failure not a discovery
    crash, NUL bindings are rejected, and invalid compiler PNG bytes are reported."""

    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round12" / str(os.getpid())
        self.tmp.mkdir(parents=True)

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def make_corpus(self):
        (self.tmp / "cases").mkdir(parents=True, exist_ok=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True, exist_ok=True)
        return self.tmp

    def write_index(self, rows):
        # Extension §13.3.5: every v1 index carries the mandatory case/form/defect/expected/
        # notes columns; the short two-cell rows below are expanded into that schema.
        lines = ["case\tform\tdefect\texpected\tnotes"]
        for row in rows:
            cells = row.split("\t")
            if len(cells) == 2:
                name, form = cells
                if form == "negative":
                    cells = [name, form, "structure", "entry.pxl,error", "-"]
                elif form == "bindings":
                    cells = [name, form, "-", "entry.pxl", "-"]
                elif form == "single":
                    cells = [name, form, "-", "entry.pxl,pixels", "-"]
                else:
                    cells = [name, form, "-", "-", "-"]
            lines.append("\t".join(cells))
        (self.tmp / "v1" / "CASES.tsv").write_text(
            "\n".join(lines) + "\n", encoding="utf-8")

    def run_conformance(self, *extra):
        argv = sys.argv
        out, err = io.StringIO(), io.StringIO()
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work")] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = self.conformance.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def stub_png_run(self, png, calls):
        def fake(binary, argv, workdir):
            calls.append(list(argv))
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            return 0, "", ""
        self.conformance.run = fake

    def write_valid_compile_case(self, name, rgba):
        case = self.tmp / "v1" / "cases" / name
        case.mkdir(parents=True, exist_ok=True)
        (case / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (case / "notes.md").write_text("notes\n", encoding="utf-8")
        (case / "expected.pixels.sha256").write_bytes(
            (hashlib.sha256(rgba).hexdigest() + "\n").encode("utf-8"))
        return case

    def enumerate_v1(self):
        old = self.conformance.CONF
        try:
            self.conformance.CONF = self.tmp
            return [(path.name, mode)
                    for _suite, path, mode in self.conformance.cases(["v1"])]
        finally:
            self.conformance.CONF = old

    def test_indexed_batch_without_manifest_is_batch_and_fails_main(self):
        # Base form=batch is the criterion: deleting manifest.tsv must not demote the
        # directory to an unclassified container whose members silently run without checks.
        # A v1 form=batch row is not a current-suite form and never enters this branch.
        self.make_corpus()
        (self.tmp / "CASES.tsv").write_text("case\tform\nbatch-gone\tbatch\n",
                                             encoding="utf-8")
        batch = self.tmp / "cases" / "batch-gone"
        member = batch / "members" / "alpha"
        member.mkdir(parents=True)
        (member / "expected.pxl").write_text("{}", encoding="utf-8")
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        old = self.conformance.CONF
        try:
            self.conformance.CONF = self.tmp
            enumerated = [(path.name, mode)
                          for _suite, path, mode in self.conformance.cases(["base"])]
        finally:
            self.conformance.CONF = old
        self.assertEqual([("batch-gone", "batch"), ("alpha", "compile")], enumerated)
        code, out, _ = self.run_conformance("--binary", str(self.tmp / "no-such-binary"))
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/batch-gone: form=batch case has no manifest.tsv", out)
        self.assertNotIn("metadata checks passed", out)

    def test_indexed_single_without_manifest_stays_compile(self):
        self.make_corpus()
        self.write_index(["single-leaf\tsingle"])
        rgba = bytes(4 * 4 * 4)
        case = self.write_valid_compile_case("single-leaf", rgba)
        # §13.3 forbids members/ on a form=single row, so a nested subdirectory that is NOT
        # named members/ is what proves the indexed single is a leaf (never recursed into).
        nested = case / "parts" / "alpha"
        nested.mkdir(parents=True)
        (nested / "entry.pxl").write_text("{}", encoding="utf-8")
        (nested / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        self.assertEqual([("single-leaf", "compile")], self.enumerate_v1())
        calls = []
        self.stub_png_run(minimal_png(4, 4, rgba), calls)
        code, out, _ = self.run_conformance("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertEqual(1, len(calls))

    def test_indexed_single_with_manifest_is_rejected_and_parent_digest_checked(self):
        # A copied single case with an added manifest.tsv + members/ must stay a single
        # leaf: reject the stray batch metadata instead of registering as batch only and
        # never checking the parent's pixel oracle.
        self.make_corpus()
        self.write_index(["single-masked\tsingle"])
        rgba = bytes(4 * 4 * 4)
        case = self.write_valid_compile_case("single-masked", rgba)
        member = case / "members" / "alpha"
        member.mkdir(parents=True)
        (member / "entry.pxl").write_text("{}", encoding="utf-8")
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        (case / "manifest.tsv").write_text(
            "member\tinput\tencoding\tcolors\nalpha\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n",
            encoding="utf-8")
        self.assertEqual([("single-masked", "compile")], self.enumerate_v1())
        calls = []
        self.stub_png_run(minimal_png(4, 4, rgba), calls)
        code, out, _ = self.run_conformance("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/single-masked: form=single case must not carry batch"
                      " manifest.tsv", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertEqual([], calls, "stray batch metadata must fail before any compile")
        # Without the stray manifest or members/ the same directory is gated by its OWN
        # pixel oracle (§13.3: a form=single row must carry neither).
        (case / "manifest.tsv").unlink()
        shutil.rmtree(str(case / "members"))
        (case / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        calls[:] = []
        code, out, _ = self.run_conformance("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/single-masked: pixels", out)
        self.assertEqual(1, len(calls), "the parent digest must be what is checked")

    def test_indexed_single_with_members_dir_is_rejected(self):
        # §13.3: a form=single row must have neither manifest.tsv nor members/. A stray
        # members/ directory without a manifest must fail the case, not be ignored.
        self.make_corpus()
        self.write_index(["single-stray\tsingle"])
        rgba = bytes(4 * 4 * 4)
        case = self.write_valid_compile_case("single-stray", rgba)
        member = case / "members" / "alpha"
        member.mkdir(parents=True)
        (member / "entry.pxl").write_text("{}", encoding="utf-8")
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        self.assertEqual([("single-stray", "compile")], self.enumerate_v1())
        calls = []
        self.stub_png_run(minimal_png(4, 4, rgba), calls)
        code, out, _ = self.run_conformance("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/single-stray: form=single case must not carry batch members/",
                      out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertEqual([], calls, "stray members/ must fail before any compile")

    def test_renamed_bindings_entry_pxl_is_rejected(self):
        # Extension 13.3.1: a form=bindings case's entry logical path is always entry.pxl;
        # expected.pxl must not stand in for a renamed or deleted entry.
        self.make_corpus()
        self.write_index(["bindings-renamed\tbindings"])
        case = self.tmp / "v1" / "cases" / "bindings-renamed"
        case.mkdir(parents=True)
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        (case / "notes.md").write_text("notes\n", encoding="utf-8")
        (case / "bindings.json").write_text(json.dumps({"targets": [
            {"name": "copper", "bindings": {}},
            {"name": "iron", "bindings": {}}]}), encoding="utf-8")
        for target in ("copper", "iron"):
            (case / ("expected." + target + ".pixels.sha256")).write_bytes((
                digest).encode("utf-8"))
        (case / "expected.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        calls = []
        self.stub_png_run(minimal_png(4, 4, rgba), calls)
        code, out, _ = self.run_conformance("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/bindings-renamed: form=bindings case has no entry.pxl",
                      out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertEqual([], calls)
        # With entry.pxl present both targets compile and pass.
        (case / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        code, out, _ = self.run_conformance("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertEqual(2, len(calls))

    def test_empty_png_expected_error_is_classified_png_and_fails_main(self):
        # An empty expected.error must not raise ValueError during corpus discovery: it is
        # a png case whose empty oracle fails inside the per-case handler.
        self.make_corpus()
        empty = self.tmp / "v1" / "cases" / "aa-empty"
        empty.mkdir(parents=True)
        (empty / "input.png").write_bytes(b"not a png")
        (empty / "expected.error").write_text("", encoding="utf-8")
        rgba = bytes(4 * 4 * 4)
        self.write_valid_compile_case("zz-valid", rgba)
        old = self.conformance.CONF
        try:
            self.conformance.CONF = self.tmp
            self.assertEqual("png", self.conformance.classify(empty))
        finally:
            self.conformance.CONF = old
        calls = []
        self.stub_png_run(minimal_png(4, 4, rgba), calls)
        code, out, _ = self.run_conformance("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/aa-empty: empty expected.error", out)
        self.assertIn("passed 1, skipped 0, failed 1", out)
        self.assertEqual(1, len(calls), "the valid case after the broken one must still run")
        code, out, _ = self.run_conformance("--binary", "stub", "--only", "zz-valid")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)

    def test_nul_binding_is_rejected_by_bind_args(self):
        with self.assertRaises(ValueError) as caught:
            self.conformance.bind_args({"x": "a" + chr(0) + "b"})
        self.assertIn("binding contains NUL: 'x'", str(caught.exception))
        with self.assertRaises(ValueError) as caught:
            self.conformance.bind_args({"a" + chr(0) + "b": "1"})
        self.assertIn("binding contains NUL", str(caught.exception))

    def test_nul_bindings_fail_main_and_later_case_still_passes(self):
        self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        bad = self.tmp / "v1" / "cases" / "aa-nul"
        bad.mkdir(parents=True)
        (bad / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (bad / "bindings.json").write_text(
            json.dumps({"x": "a" + chr(0) + "b"}), encoding="utf-8")
        (bad / "expected.pixels.sha256").write_bytes(
            (hashlib.sha256(rgba).hexdigest() + "\n").encode("utf-8"))
        self.write_valid_compile_case("zz-valid", rgba)
        calls = []
        self.stub_png_run(minimal_png(4, 4, rgba), calls)
        code, out, _ = self.run_conformance("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/aa-nul: binding contains NUL: 'x'", out)
        self.assertIn("passed 1, skipped 0, failed 1", out)
        self.assertEqual(1, len(calls))

    def test_invalid_compiler_png_output_is_reported_failure(self):
        self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        self.write_valid_compile_case("bad-png", rgba)
        calls = []
        self.stub_png_run(b"not a png", calls)
        code, out, _ = self.run_conformance("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/bad-png: compiler output is not a valid PNG", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertEqual(1, len(calls))


class RoundTwelveDeterminismTest(unittest.TestCase):
    """Round-12 findings in determinism.py: target results accumulate across a malformed
    target, an empty PNG expected.error no longer aborts discovery, and NUL bindings are
    reported as a failure instead of crashing."""

    def setUp(self):
        self.determinism = load("determinism")
        self.corpus = self.determinism.corpus
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "r12det" / str(os.getpid())
        self.tmp.mkdir(parents=True)
        self._conf = self.corpus.CONF
        self._run = self.determinism.run

    def tearDown(self):
        self.corpus.CONF = self._conf
        self.determinism.run = self._run
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def make_corpus(self):
        (self.tmp / "cases").mkdir(parents=True, exist_ok=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True, exist_ok=True)
        self.corpus.CONF = self.tmp
        return self.tmp

    def run_main(self, *extra):
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["determinism.py", "--binary", "stub",
                        "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work")] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                code = self.determinism.main()
        finally:
            sys.argv = argv
        return code, out.getvalue()

    def stub_png_run(self, png, calls):
        def fake(binary, args, cwd, extra_env=None):
            calls.append(list(args))
            Path(args[args.index("-o") + 1]).write_bytes(png)
            return 0, b"", b""
        self.determinism.run = fake

    def test_empty_png_expected_error_does_not_abort_determinism(self):
        self.make_corpus()
        empty = self.tmp / "v1" / "cases" / "aa-empty"
        empty.mkdir(parents=True)
        (empty / "input.png").write_bytes(b"not a png")
        (empty / "expected.error").write_text("", encoding="utf-8")
        valid = self.tmp / "v1" / "cases" / "zz-valid"
        valid.mkdir(parents=True)
        (valid / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        work = self.tmp / "work"
        work.mkdir()
        calls = []
        self.stub_png_run(minimal_png(4, 4, bytes(4 * 4 * 4)), calls)
        code, out = self.run_main()
        self.assertEqual(0, code, out)
        self.assertIn("targets 1, skipped 1, nondeterministic 0", out)
        self.assertEqual(2, len(calls), calls)

    def test_invalid_binding_value_fails_whole_case_before_compare(self):
        # Round-16 finding 9: targets_of now validates binding convertibility, so one
        # unsupported value invalidates the whole carrier up front (case-level failure,
        # no target compiled).
        self.make_corpus()
        case = self.tmp / "v1" / "cases" / "three-targets"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (case / "bindings.json").write_text(json.dumps({"targets": [
            {"name": "a-ok", "bindings": {"t": "one"}},
            {"name": "b-bad", "bindings": {"x": []}},
            {"name": "c-ok", "bindings": {"t": "three"}}]}), encoding="utf-8")
        work = self.tmp / "work"
        work.mkdir()
        calls = []
        self.stub_png_run(minimal_png(4, 4, bytes(4 * 4 * 4)), calls)
        compared, was_skipped, failures = self.determinism.check_case(
            "stub", "v1", case, "compile", work)
        self.assertEqual(0, compared)
        self.assertFalse(was_skipped)
        self.assertEqual(1, len(failures), failures)
        self.assertEqual("v1/three-targets", failures[0][0])
        self.assertIn("invalid bindings", failures[0][1])
        self.assertIn("unsupported binding value", failures[0][1])
        self.assertEqual([], calls, "an invalid carrier must be rejected before any run")
        code, out = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("targets 0, skipped 0, nondeterministic 1", out)
        self.assertIn("v1/three-targets", out)

    def test_nul_binding_is_reported_and_later_case_compared(self):
        self.make_corpus()
        bad = self.tmp / "v1" / "cases" / "aa-nul"
        bad.mkdir(parents=True)
        (bad / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (bad / "bindings.json").write_text(
            json.dumps({"x": "a" + chr(0) + "b"}), encoding="utf-8")
        valid = self.tmp / "v1" / "cases" / "zz-valid"
        valid.mkdir(parents=True)
        (valid / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        work = self.tmp / "work"
        work.mkdir()
        calls = []
        self.stub_png_run(minimal_png(4, 4, bytes(4 * 4 * 4)), calls)
        code, out = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("targets 1, skipped 0, nondeterministic 1", out)
        self.assertIn("v1/aa-nul", out)
        self.assertEqual(2, len(calls), calls)


class RoundTwelveDifferentialTest(unittest.TestCase):
    """Round-12 findings in differential.py: an empty PNG expected.error no longer aborts
    corpus discovery, and NUL bindings report a MISMATCH while later cases are compared."""

    def setUp(self):
        self.differential = load("differential")
        self.corpus = self.differential.corpus
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "r12diff" / str(os.getpid())
        self.tmp.mkdir(parents=True)
        self._conf = self.corpus.CONF
        self._run = self.differential.run

    def tearDown(self):
        self.corpus.CONF = self._conf
        self.differential.run = self._run
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def make_corpus(self):
        (self.tmp / "cases").mkdir(parents=True, exist_ok=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True, exist_ok=True)
        self.corpus.CONF = self.tmp
        return self.tmp

    def run_main(self, *extra):
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java",
                        "--conformance-dir", str(self.tmp)] + list(extra)
            with contextlib.redirect_stdout(out):
                code = self.differential.main()
        finally:
            sys.argv = argv
        return code, out.getvalue()

    def test_empty_png_expected_error_does_not_abort_differential(self):
        self.make_corpus()
        empty = self.tmp / "v1" / "cases" / "aa-empty"
        empty.mkdir(parents=True)
        (empty / "input.png").write_bytes(b"not a png")
        (empty / "expected.error").write_text("", encoding="utf-8")
        valid = self.tmp / "v1" / "cases" / "zz-valid"
        valid.mkdir(parents=True)
        (valid / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        calls = []
        def fake(command, args, cwd):
            calls.append(list(args))
            return 0, b"same", b""
        self.differential.run = fake
        code, out = self.run_main()
        self.assertEqual(0, code, out)
        self.assertIn("compared 1, mismatches 0", out)
        self.assertEqual(2, len(calls), calls)

    def test_nul_bindings_report_mismatch_and_valid_case_compared(self):
        self.make_corpus()
        bad = self.tmp / "v1" / "cases" / "aa-nul"
        bad.mkdir(parents=True)
        (bad / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (bad / "bindings.json").write_text(
            json.dumps({"x": "a" + chr(0) + "b"}), encoding="utf-8")
        valid = self.tmp / "v1" / "cases" / "zz-valid"
        valid.mkdir(parents=True)
        (valid / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        calls = []
        def fake(command, args, cwd):
            calls.append(list(args))
            return 0, b"same", b""
        self.differential.run = fake
        code, out = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("MISMATCH v1/aa-nul", out)
        self.assertIn("binding contains NUL", out)
        self.assertIn("compared 1, mismatches 1", out)
        self.assertEqual(2, len(calls), calls)


def _png_chunk(name, payload):
    return (struct.pack(">I", len(payload)) + name + payload
            + struct.pack(">I", zlib.crc32(name + payload) & 0xffffffff))


def _garbage_idat_png():
    signature = b"\x89PNG\r\n\x1a\n"
    ihdr = struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0)
    return (signature + _png_chunk(b"IHDR", ihdr) + _png_chunk(b"IDAT", b"garbage")
            + _png_chunk(b"IEND", b""))


class RoundThirteenConformanceTest(unittest.TestCase):
    """Round-13 findings: indexed shape/expected-column validation runs before any mode
    dispatch, v1 entry documents are entry.pxl, pending rows are skipped, nested batch
    members are leaf inputs, png_ref exceptions are normalized, round-trip input.png is
    compared to rendered output, and CHANGELOG coverage wording is checked implicitly."""

    V1_HEADER = "case\tform\tdefect\texpected\tnotes\tcovers"

    def setUp(self):
        self.conformance = load("conformance")
        spec = importlib.util.spec_from_file_location(
            "texel_spec_png_ref_ds13",
            str(ROOT / "spec" / "conformance" / "tools" / "png_ref.py"))
        self.png_ref = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.png_ref)
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round13" / str(os.getpid())
        self.tmp.mkdir(parents=True)
        self.conformance.CONF = self.tmp

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def make_corpus(self):
        (self.tmp / "cases").mkdir(parents=True, exist_ok=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True, exist_ok=True)

    def write_index(self, suite, header, rows):
        target = (self.tmp / "CASES.tsv" if suite == "base"
                  else self.tmp / "v1" / "CASES.tsv")
        target.write_text(header + "\n" + "".join(row + "\n" for row in rows),
                          encoding="utf-8")

    def v1_row(self, name, form, expected="-", notes="-", defect="-"):
        return "\t".join([name, form, defect, expected, notes, "-"])

    def write_case(self, suite, name, files):
        base = (self.tmp / "cases" if suite == "base"
                else self.tmp / "v1" / "cases") / name
        base.mkdir(parents=True, exist_ok=True)
        for fname, data in files.items():
            path = base / fname
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(data, bytes):
                path.write_bytes(data)
            else:
                path.write_bytes(data.encode("utf-8"))
        return base

    def run_main(self, *extra):
        argv = sys.argv
        out, err = io.StringIO(), io.StringIO()
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work"), "--binary", "stub"] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = self.conformance.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def test_indexed_base_png_case_with_stray_manifest_fails_before_dispatch(self):
        self.make_corpus()
        self.write_index("base", "case\tform", ["neg-png-crc\tsingle"])
        self.write_case("base", "neg-png-crc", {
            "input.png": b"not a png",
            "expected.error": "PXL006\n",
            "manifest.tsv": "member\tinput\tencoding\tcolors\nalpha\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n",
        })
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            return 3, "", "PXL006: nope\n"

        self.conformance.run = fake
        code, out, _err = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/neg-png-crc: form=single case must not carry batch manifest.tsv",
                      out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertEqual([], calls, "shape check must fail before png dispatch")

    def test_indexed_base_importer_and_decode_with_stray_members_fail_before_skip(self):
        self.make_corpus()
        self.write_index("base", "case\tform", ["imp\tsingle", "dec\tsingle"])
        self.write_case("base", "imp", {
            "input.png": b"not a png",
            "expected.error": "PXL999\n",
            "members/alpha/entry.pxl": "{}",
        })
        self.write_case("base", "dec", {
            "input.png": minimal_png(1, 1, bytes(4)),
            "members/alpha/entry.pxl": "{}",
        })
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            return 3, "", "PXL006: nope\n"

        self.conformance.run = fake
        code, out, _err = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/imp: form=single case must not carry batch members/", out)
        self.assertIn("FAIL base/dec: form=single case must not carry batch members/", out)
        self.assertIn("passed 0, skipped 0, failed 2", out)
        self.assertEqual([], calls)

    def test_indexed_v1_renamed_entry_document_fails_for_single_graph_negative(self):
        self.make_corpus()
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("v1-single", "single", "entry.pxl,pixels"),
            self.v1_row("v1-graph", "graph", "entry.pxl,pixels,dependencies"),
            self.v1_row("v1-neg", "negative", "entry.pxl,error", defect="structure"),
            self.v1_row("v1-input-only", "single", "entry.pxl,pixels"),
        ])
        self.write_case("v1", "v1-single", {
            "expected.pxl": '{"width": 4, "height": 4}',
            "expected.pixels.sha256": "0" * 64 + "\n",
        })
        self.write_case("v1", "v1-graph", {
            "expected.pxl": '{"width": 4, "height": 4}',
            "expected.pixels.sha256": "0" * 64 + "\n",
            "expected.dependencies.tsv": "entry\tpxl\tentry.pxl\t" + "0" * 64 + "\n",
        })
        self.write_case("v1", "v1-neg", {
            "expected.pxl": '{"width": 4, "height": 4}',
            "expected.error": "PXL006\n",
        })
        self.write_case("v1", "v1-input-only", {
            "input.pxl": '{"width": 4, "height": 4}',
            "expected.pixels.sha256": "0" * 64 + "\n",
        })
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            return 0, "", ""

        self.conformance.run = fake
        code, out, _err = self.run_main()
        self.assertEqual(1, code, out)
        for name, form in (("v1-single", "single"), ("v1-graph", "graph"),
                           ("v1-neg", "negative"), ("v1-input-only", "single")):
            self.assertIn("FAIL v1/" + name + ": form=" + form
                          + " case has no entry.pxl (current-suite entry logical path is always entry.pxl)",
                          out)
        self.assertIn("passed 0, skipped 0, failed 4", out)
        self.assertEqual([], calls)

    def test_indexed_v1_expected_column_must_match_directory_artifacts(self):
        self.make_corpus()
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("single-extra", "single", "entry.pxl,pixels"),
            self.v1_row("neg-missing", "negative", "entry.pxl,error",
                        defect="structure"),
            self.v1_row("graph-nodeps", "graph", "entry.pxl,pixels,dependencies"),
            self.v1_row("single-gone", "single", "entry.pxl,pixels"),
            self.v1_row("single-detail", "single", "entry.pxl,pixels"),
        ])
        self.write_case("v1", "single-extra", {
            "entry.pxl": "{}",
            "notes.md": "notes\n",
            "expected.pixels.sha256": "0" * 64 + "\n",
            "expected.error": "PXL012\n",
        })
        self.write_case("v1", "neg-missing", {
            "entry.pxl": "{}", "notes.md": "notes\n",
        })
        self.write_case("v1", "graph-nodeps", {
            "entry.pxl": "{}", "notes.md": "notes\n",
            "expected.pixels.sha256": "0" * 64 + "\n",
        })
        self.write_case("v1", "single-gone", {"notes.md": "gone\n"})
        self.write_case("v1", "single-detail", {
            "entry.pxl": "{}",
            "notes.md": "notes\n",
            "expected.pixels.sha256": "0" * 64 + "\n",
            "expected.error_detail": "bad\n",
        })
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            return 0, "", ""

        self.conformance.run = fake
        code, out, _err = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/single-extra: index expected column declares [entry.pxl,pixels]"
                      " but directory has [entry.pxl,error,pixels]", out)
        self.assertIn("FAIL v1/neg-missing: index expected column declares [entry.pxl,error]"
                      " but directory has [entry.pxl]", out)
        self.assertIn("FAIL v1/graph-nodeps: index expected column declares"
                      " [dependencies,entry.pxl,pixels] but directory has [entry.pxl,pixels]",
                      out)
        self.assertIn("FAIL v1/single-gone:", out)
        self.assertIn("has no entry.pxl", out)
        self.assertIn("but directory has []", out)
        self.assertIn("FAIL v1/single-detail: expected.error_detail present without expected.error",
                      out)
        self.assertIn("passed 0, skipped 0, failed 5", out)
        self.assertEqual([], calls)

    def test_valid_indexed_v1_single_graph_negative_bindings_pass(self):
        self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        png = minimal_png(4, 4, rgba)
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("single-ok", "single", "entry.pxl,pixels"),
            self.v1_row("graph-ok", "graph", "entry.pxl,pixels,dependencies"),
            self.v1_row("neg-ok", "negative", "entry.pxl,error", defect="structure"),
            self.v1_row("bind-ok", "bindings", "entry.pxl"),
        ])
        dep_text = "entry\tpxl\tentry.pxl\t" + "0" * 64 + "\n"
        files_by_case = {
            "single-ok": {
                "entry.pxl": '{"width": 4, "height": 4}',
                "notes.md": "notes\n",
                "expected.pixels.sha256": digest,
            },
            "graph-ok": {
                "entry.pxl": '{"width": 4, "height": 4}',
                "notes.md": "notes\n",
                "expected.pixels.sha256": digest,
                "expected.dependencies.tsv": dep_text,
            },
            "neg-ok": {
                "entry.pxl": '{"width": 4, "height": 4}',
                "notes.md": "notes\n",
                "expected.error": "PXL006\n",
            },
            "bind-ok": {
                "entry.pxl": '{"width": 4, "height": 4}',
                "notes.md": "notes\n",
                "bindings.json": json.dumps({"targets": [
                    {"name": "copper", "bindings": {}},
                    {"name": "iron", "bindings": {}}]}),
                "expected.copper.pixels.sha256": digest,
                "expected.iron.pixels.sha256": digest,
            },
        }
        paths = {name: self.write_case("v1", name, files)
                 for name, files in files_by_case.items()}
        for name, path in paths.items():
            self.assertEqual([], self.conformance.indexed_shape_problems("v1", path), name)
        deps_bytes = (paths["graph-ok"] / "expected.dependencies.tsv").read_bytes()
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            if "neg-ok" in " ".join(argv):
                return 3, "", "PXL006: nope\n"
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            if "--deps" in argv:
                Path(argv[argv.index("--deps") + 1]).write_bytes(deps_bytes)
            return 0, "", ""

        self.conformance.run = fake
        code, out, _err = self.run_main()
        self.assertEqual(0, code, out)
        self.assertIn("passed 4, skipped 0, failed 0", out)
        self.assertEqual(6, len(calls), calls)

    def test_pending_case_is_skipped_not_passed_and_shape_checked(self):
        self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        png = minimal_png(4, 4, rgba)
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("pending-one", "single", "-", "pending: waiting"),
            self.v1_row("pending-bad", "single", "-", "pending: waiting"),
            self.v1_row("zz-valid", "single", "entry.pxl,pixels"),
        ])
        pending_one = self.write_case("v1", "pending-one", {
            "entry.pxl": "{}",
            "notes.md": "pending: waiting for oracle\n",
        })
        self.write_case("v1", "pending-bad", {
            "entry.pxl": "{}", "expected.pixels.sha256": "0" * 64 + "\n",
            "notes.md": "pending: waiting for oracle\n",
        })
        self.write_case("v1", "zz-valid", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest,
        })
        self.assertEqual("pending", self.conformance.classify(pending_one))
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            return 0, "", ""

        self.conformance.run = fake
        code, out, _err = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("SKIP v1/pending-one: pending case (not counted as pass)", out)
        self.assertIn("FAIL v1/pending-bad: pending case must not carry expected.* files",
                      out)
        self.assertIn("passed 1, skipped 1, failed 1", out)
        self.assertEqual(1, len(calls))
        report = self.conformance.Report()
        with contextlib.redirect_stdout(io.StringIO()):
            self.conformance.check_case("stub", "v1", pending_one, "pending", report,
                                        self.tmp / "work")
        self.assertEqual(0, report.ok)
        self.assertEqual(1, report.skipped)
        self.assertEqual([], report.failures)

    def test_nested_batch_member_metadata_is_rejected_and_member_enumerated(self):
        self.make_corpus()
        self.write_index("base", "case\tform", ["nested-batch\tbatch"])
        batch = self.tmp / "cases" / "nested-batch"
        batch.mkdir(parents=True)
        (batch / "manifest.tsv").write_text(
            "member\tinput\tencoding\tcolors\nalpha\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n",
            encoding="utf-8")
        alpha = batch / "members" / "alpha"
        alpha.mkdir(parents=True)
        (alpha / "expected.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (alpha / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        (alpha / "manifest.tsv").write_text(
            "member\tinput\tencoding\tcolors\ninner\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n",
            encoding="utf-8")
        (alpha / "members" / "inner").mkdir(parents=True)
        (alpha / "members" / "inner" / "entry.pxl").write_text("{}", encoding="utf-8")
        enumerated = [(path.name, mode) for _s, path, mode in self.conformance.cases(["base"])]
        self.assertIn(("nested-batch", "batch"), enumerated)
        self.assertIn(("alpha", "compile"), enumerated)
        self.assertNotIn("inner", [name for name, _mode in enumerated])
        message = "batch member must not contain batch metadata (manifest.tsv or members/)"
        self.assertEqual(message, self.conformance._batch_member_problem(alpha, "no-probe"))
        manifest_only = self.tmp / "manifest-only"
        manifest_only.mkdir()
        (manifest_only / "entry.pxl").write_text("{}", encoding="utf-8")
        (manifest_only / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        (manifest_only / "manifest.tsv").write_text("member\ninner\n", encoding="utf-8")
        self.assertEqual(message,
                         self.conformance._batch_member_problem(manifest_only, "no-probe"))
        members_only = self.tmp / "members-only"
        members_only.mkdir()
        (members_only / "entry.pxl").write_text("{}", encoding="utf-8")
        (members_only / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        (members_only / "members" / "inner").mkdir(parents=True)
        self.assertEqual(message,
                         self.conformance._batch_member_problem(members_only, "no-probe"))
        rgba = bytes(4 * 4 * 4)
        png = minimal_png(4, 4, rgba)
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            return 0, "", ""

        self.conformance.run = fake
        code, out, _err = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/nested-batch: unrunnable batch member(s): alpha: " + message,
                      out)
        self.assertIn("FAIL base/alpha: pixels", out)
        self.assertIn("passed 0, skipped 0, failed 2", out)
        self.assertNotIn("metadata checks passed", out)
        self.assertEqual(1, len(calls))

    def test_v1_graph_member_asset_declared_in_pxl_document_is_allowed(self):
        # Round-16 finding 3: members/ is legitimate only when a PXL document declares an
        # asset under it (Extension §13.3.1 resolves asset paths per declaring document).
        self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        png = minimal_png(4, 4, rgba)
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("graph-members", "graph", "entry.pxl,pixels,dependencies"),
        ])
        deps_with = ("entry\tpxl\tentry.pxl\t" + "0" * 64 + "\n"
                     + "dependency\tpxl\tmembers/blade.pxl\t" + "1" * 64 + "\n")
        entry_with = ('{"width": 4, "height": 4,'
                      ' "assets": {"blade": {"kind": "pxl", "path": "members/blade.pxl"}}}')
        case = self.write_case("v1", "graph-members", {
            "entry.pxl": entry_with,
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest,
            "expected.dependencies.tsv": deps_with,
            "members/blade.pxl": "{}",
        })
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", case))
        deps_bytes = (case / "expected.dependencies.tsv").read_bytes()
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            if "--deps" in argv:
                Path(argv[argv.index("--deps") + 1]).write_bytes(deps_bytes)
            return 0, "", ""

        self.conformance.run = fake
        code, out, _err = self.run_main()
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertEqual(1, len(calls))
        # A members/ mention that exists only in expected.dependencies.tsv (or nowhere) is
        # not a declaration: the stray members/ directory is rejected again.
        (case / "entry.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (case / "expected.dependencies.tsv").write_text(
            "entry\tpxl\tentry.pxl\t" + "0" * 64 + "\n", encoding="utf-8")
        problems = self.conformance.indexed_shape_problems("v1", case)
        self.assertIn("form=graph case must not carry batch members/", problems)
        calls[:] = []
        code, out, _err = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/graph-members: form=graph case must not carry batch members/",
                      out)
        self.assertEqual([], calls)

    def test_v1_bindings_members_dir_is_rejected(self):
        self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("bind-members", "bindings", "entry.pxl"),
        ])
        case = self.write_case("v1", "bind-members", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "bindings.json": json.dumps({"targets": [
                {"name": "copper", "bindings": {}},
                {"name": "iron", "bindings": {}}]}),
            "expected.copper.pixels.sha256": digest,
            "expected.iron.pixels.sha256": digest,
            "members/alpha/entry.pxl": "{}",
        })
        problems = self.conformance.indexed_shape_problems("v1", case)
        self.assertIn("form=bindings case must not carry batch members/", problems)
        calls = []
        self.conformance.run = lambda b, a, w: (calls.append(list(a)) or (0, "", ""))
        code, out, _err = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/bind-members: form=bindings case must not carry batch members/",
                      out)
        self.assertEqual([], calls)

    def test_png_ref_decode_normalizes_struct_zlib_index_errors(self):
        signature = b"\x89PNG\r\n\x1a\n"
        short_ihdr = (signature + _png_chunk(b"IHDR", b"\x00\x00\x00")
                      + _png_chunk(b"IEND", b""))
        gray_ihdr = struct.pack(">IIBBBBB", 1, 1, 8, 0, 0, 0, 0)
        short_trns = (signature + _png_chunk(b"IHDR", gray_ihdr)
                      + _png_chunk(b"tRNS", b"\x00")
                      + _png_chunk(b"IDAT", zlib.compress(b"\x00\x7f"))
                      + _png_chunk(b"IEND", b""))
        malformed = (("short-ihdr", short_ihdr),
                     ("garbage-idat", _garbage_idat_png()),
                     ("short-trns", short_trns))
        for label, data in malformed:
            with self.subTest(label=label):
                with self.assertRaises(self.png_ref.PngRefError):
                    self.png_ref.decode_rgba8(data)
        rgba = bytes(4 * 4 * 4)
        self.assertEqual((4, 4, rgba), self.png_ref.decode_rgba8(minimal_png(4, 4, rgba)))

    def test_malformed_png_errors_are_per_case_failures_without_traceback(self):
        self.make_corpus()
        garbage = _garbage_idat_png()
        bad_input = self.tmp / "bad-decode"
        bad_input.mkdir()
        (bad_input / "input.png").write_bytes(garbage)
        report = self.conformance.Report()
        self.assertFalse(self.conformance.check_png_decode(
            "no-such-probe", bad_input, "base/bad-decode", report))
        self.assertEqual(0, report.ok)
        self.assertEqual(1, len(report.failures), report.failures)
        self.assertIn("reference cannot decode input.png", report.failures[0])
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("bad-out", "single", "entry.pxl,pixels"),
        ])
        self.write_case("v1", "bad-out", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest,
        })

        def fake(binary, argv, workdir):
            Path(argv[argv.index("-o") + 1]).write_bytes(garbage)
            return 0, "", ""

        self.conformance.run = fake
        code, out, err = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/bad-out: compiler output is not a valid PNG", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertNotIn("Traceback", out + err)

    def test_round_trip_input_png_must_match_rendered_output(self):
        self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        png = minimal_png(4, 4, rgba)
        case = self.tmp / "rt-case"
        case.mkdir()
        (case / "expected.pxl").write_text('{"width": 4, "height": 4}', encoding="utf-8")
        (case / "expected.pixels.sha256").write_bytes((digest).encode("utf-8"))

        def fake(binary, argv, workdir):
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            return 0, "", ""

        self.conformance.run = fake
        work = self.tmp / "work"
        work.mkdir()

        def check(input_png):
            (case / "input.png").write_bytes(input_png)
            report = self.conformance.Report()
            self.conformance.check_case("stub", "base", case, "compile", report, work)
            return report

        matching = check(minimal_png(4, 4, rgba))
        self.assertEqual([], matching.failures, matching.failures)
        self.assertEqual(1, matching.ok)
        same_size = check(minimal_png(4, 4, b"\x7f" * (4 * 4 * 4)))
        self.assertEqual(0, same_size.ok)
        self.assertEqual(1, len(same_size.failures), same_size.failures)
        self.assertIn("round-trip mismatch", same_size.failures[0])
        self.assertIn("vs input.png 4x4", same_size.failures[0])
        other_size = check(minimal_png(16, 16, bytes(16 * 16 * 4)))
        self.assertEqual(0, other_size.ok)
        self.assertEqual(1, len(other_size.failures), other_size.failures)
        self.assertIn("round-trip mismatch", other_size.failures[0])
        self.assertIn("vs input.png 16x16", other_size.failures[0])




class RoundFourteenConformanceTest(unittest.TestCase):
    """Round-14 findings in conformance.py: v1 round-trip scope, truncated index rows,
    missing indexed directories, unsupported v1 batch forms, pending bindings, declared
    members/ assets, importer-side batch members, manifest provenance and oracle formats."""

    V1_HEADER = "case\tform\tdefect\texpected\tnotes"

    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round14" / str(os.getpid())
        self.tmp.mkdir(parents=True)
        self.conformance.CONF = self.tmp

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def make_corpus(self):
        (self.tmp / "cases").mkdir(parents=True, exist_ok=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True, exist_ok=True)
        return self.tmp

    def write_index(self, suite, header, rows):
        target = (self.tmp / "CASES.tsv" if suite == "base"
                  else self.tmp / "v1" / "CASES.tsv")
        target.write_text(header + "\n" + "".join(row + "\n" for row in rows),
                          encoding="utf-8")

    def write_case(self, suite, name, files):
        base = (self.tmp / "cases" if suite == "base"
                else self.tmp / "v1" / "cases") / name
        base.mkdir(parents=True, exist_ok=True)
        for fname, data in files.items():
            path = base / fname
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(data, bytes):
                path.write_bytes(data)
            else:
                path.write_bytes(data.encode("utf-8"))
        return base

    def run_main(self, *extra):
        argv = sys.argv
        out, err = io.StringIO(), io.StringIO()
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work"), "--binary", "stub"] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = self.conformance.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def test_v1_graph_input_png_asset_skips_round_trip_but_base_still_checks(self):
        self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        png = minimal_png(4, 4, rgba)
        deps_text = "entry\tpxl\tentry.pxl\t" + "0" * 64 + "\n"
        self.write_index("v1", self.V1_HEADER, [
            "v1-input-asset\tgraph\t-\tentry.pxl,pixels,dependencies\t-",
        ])
        asset_case = self.write_case("v1", "v1-input-asset", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "input.png": minimal_png(16, 16, bytes(16 * 16 * 4)),
            "expected.pixels.sha256": digest,
            "expected.dependencies.tsv": deps_text,
        })
        deps_bytes = (asset_case / "expected.dependencies.tsv").read_bytes()
        calls = []
        in_sha = hashlib.sha256(bytes(16 * 16 * 4)).hexdigest()

        def fake(binary, argv, workdir):
            if argv and argv[0] == "decode":
                # main's standalone input.png decode cross-check runs png_probe first.
                return 0, "16 16\n" + in_sha + "\n", ""
            calls.append(list(argv))
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            if "--deps" in argv:
                Path(argv[argv.index("--deps") + 1]).write_bytes(deps_bytes)
            return 0, "", ""

        self.conformance.run = fake
        code, out, _ = self.run_main()
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertEqual(1, len(calls), calls)
        base = self.write_case("base", "syn-input-conflict", {
            "expected.pxl": '{"width": 4, "height": 4}',
            "expected.pixels.sha256": digest,
            "input.png": minimal_png(16, 16, bytes(16 * 16 * 4)),
        })
        report = self.conformance.Report()
        self.conformance.check_case("stub", "base", base, "compile", report,
                                    self.tmp / "work")
        self.assertEqual(0, report.ok)
        self.assertEqual(1, len(report.failures), report.failures)
        self.assertIn("round-trip mismatch", report.failures[0])

    def test_truncated_v1_row_fails_and_abbreviated_header_is_allowed(self):
        self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        png = minimal_png(4, 4, rgba)
        self.write_index("v1", "case\tform\tdefect\texpected\tnotes", [
            "trunc\tnegative\tstructure",
        ])
        trunc = self.write_case("v1", "trunc", {
            "entry.pxl": "{}",
            "expected.error": "PXL006\n",
        })
        row = self.conformance._case_index_row(trunc)
        self.assertEqual({"case", "form", "defect", "expected", "notes"}, set(row))
        self.assertIsNone(row.get("expected"))
        self.assertIsNone(row.get("notes"))
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            return 0, "", ""

        self.conformance.run = fake
        code, out, _ = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/trunc: index row is truncated: missing cell for column expected",
                      out)
        self.assertIn("missing cell for column notes", out)
        self.assertEqual([], calls)
        shutil.rmtree(str(trunc))
        shutil.rmtree(str(self.tmp / "work"), ignore_errors=True)
        self.write_index("v1", self.V1_HEADER,
                         ["abbrev\tsingle\t-\tentry.pxl,pixels\t-"])
        self.write_case("v1", "abbrev", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest,
        })
        calls[:] = []
        code, out, _ = self.run_main()
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertEqual(1, len(calls), calls)

    def test_v1_form_batch_is_a_leaf_and_fails_unsupported_form(self):
        self.make_corpus()
        self.write_index("v1", self.V1_HEADER, ["v1-batch\tbatch\t-\t-\t-"])
        batch = self.tmp / "v1" / "cases" / "v1-batch"
        member = batch / "members" / "alpha"
        member.mkdir(parents=True)
        (member / "entry.pxl").write_text("{}", encoding="utf-8")
        (member / "expected.pixels.sha256").write_bytes(("0" * 64 + "\n").encode("utf-8"))
        (batch / "manifest.tsv").write_text(
            "member\tinput\tencoding\tcolors\n"
            "alpha\tsample:item/material_family/copper/chain_overlay.png\tchar\t1\n",
            encoding="utf-8")
        old = self.conformance.CONF
        try:
            self.conformance.CONF = self.tmp
            enumerated = [(path.relative_to(self.tmp / "v1" / "cases").as_posix(), mode)
                          for _suite, path, mode in self.conformance.cases(["v1"])]
        finally:
            self.conformance.CONF = old
        self.assertEqual([("v1-batch", "compile")], enumerated)
        calls = []
        self.conformance.run = lambda binary, argv, workdir: (
            calls.append(list(argv)), (0, "", ""))[1]
        code, out, _ = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/v1-batch:", out)
        self.assertIn("unsupported current-suite form: batch", out)
        self.assertNotIn("metadata checks passed", out)
        self.assertEqual([], calls)

    def test_pending_bindings_is_classified_pending_and_skipped(self):
        self.make_corpus()
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        png = minimal_png(4, 4, rgba)
        self.write_index("v1", self.V1_HEADER, [
            "bind-pending\tbindings\t-\t-\tpending: waiting for stage 2",
            "zz-valid\tsingle\t-\tentry.pxl,pixels\t-",
        ])
        pending = self.write_case("v1", "bind-pending", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "bindings.json": json.dumps({"targets": [
                {"name": "copper", "bindings": {}},
                {"name": "iron", "bindings": {}}]}),
            "notes.md": "pending: waiting for stage 2\n",
        })
        self.write_case("v1", "zz-valid", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest,
        })
        self.assertEqual("pending", self.conformance.classify(pending))
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            return 0, "", ""

        self.conformance.run = fake
        code, out, _ = self.run_main()
        self.assertEqual(0, code, out)
        self.assertIn("SKIP v1/bind-pending: pending case (not counted as pass)", out)
        self.assertIn("passed 1, skipped 1, failed 0", out)
        self.assertEqual(1, len(calls), calls)
        self.assertIn("zz-valid", " ".join(calls[0]))

    def test_v1_negative_members_asset_allowed_but_single_stray_members_fails(self):
        self.make_corpus()
        self.write_index("v1", self.V1_HEADER, [
            "neg-members\tnegative\tpng\tentry.pxl,error\t-",
            "single-stray\tsingle\t-\tentry.pxl,pixels\t-",
        ])
        neg = self.write_case("v1", "neg-members", {
            "entry.pxl": '{"assets":{"bad":{"kind":"png","path":"members/bad.png"}}}',
            "notes.md": "notes\n",
            "expected.error": "PXL006\n",
            "members/bad.png": b"not a png",
        })
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", neg))
        single = self.write_case("v1", "single-stray", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": "0" * 64 + "\n",
            "members/bad.png": b"not a png",
        })
        problems = self.conformance.indexed_shape_problems("v1", single)
        self.assertIn("form=single case must not carry batch members/", problems)
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            return 3, "", "PXL006: bad png\n"

        self.conformance.run = fake
        report = self.conformance.Report()
        work = self.tmp / "work"
        work.mkdir()
        self.conformance.check_case("stub", "v1", neg, "negative", report, work)
        self.assertEqual([], report.failures, report.failures)
        self.assertEqual(1, report.ok)
        self.assertEqual(2, len(calls), calls)

    def test_batch_importer_side_member_metadata_needs_no_png_probe(self):
        self.make_corpus()
        self.write_index("base", "case\tform", ["png-batch\tbatch"])
        batch = self.tmp / "cases" / "png-batch"
        member = batch / "members" / "alpha"
        member.mkdir(parents=True)
        sample = "sample:item/material_family/copper/chain_overlay.png"
        (batch / "manifest.tsv").write_text(
            "member\tinput\tencoding\tcolors\n"
            "alpha\t" + sample + "\t-\t-\n", encoding="utf-8")
        (batch / "notes.md").write_text(
            "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **1**;\n"
            "- 正例 0 个 / 缺陷 1 个\n", encoding="utf-8")
        (member / "input.png").write_bytes(minimal_png(1, 1, bytes([0, 0, 0, 255])))
        (member / "expected.error").write_text("PXL005\n", encoding="utf-8")
        (member / "notes.md").write_text(
            "- 来源:`item/material_family/copper/chain_overlay.png`\n"
            "- manifest input: " + sample + "\n", encoding="utf-8")
        self.assertIsNone(self.conformance._batch_member_problem(member, "no-such-probe"))
        calls = []
        self.conformance.run = lambda binary, argv, workdir: (
            calls.append(list(argv)), (0, "", ""))[1]
        _code, out, _err = self.run_main("--only", "png-batch")
        self.assertIn("metadata checks passed 1", out)
        self.assertNotIn("FAIL", out)
        self.assertIn("skipped 1, failed 0", out)
        self.assertEqual([], calls)

    def test_batch_manifest_header_input_provenance_and_notes_disagreement_fail(self):
        self.make_corpus()
        sample = "sample:item/material_family/copper/chain_overlay.png"
        variants = {
            "batch-header": ("member\tinput\tencoding\n"
                             "alpha\t" + sample + "\tchar\n", None),
            "batch-input": ("member\tinput\tencoding\tcolors\n"
                            "alpha\tgenerated:item/x.png\tchar\t1\n", None),
            "batch-prov": ("member\tinput\tencoding\tcolors\n"
                           "alpha\tsample:item/material_family/copper/not_registered.png"
                           "\tchar\t1\n", None),
            "batch-notes": ("member\tinput\tencoding\tcolors\n"
                            "alpha\t" + sample + "\tchar\t1\n",
                            "manifest input: sample:item/material_family/wood/chain_overlay.png\n"),
        }
        for name, (manifest_text, notes_text) in variants.items():
            batch = self.tmp / "cases" / name
            member = batch / "members" / "alpha"
            member.mkdir(parents=True)
            (batch / "manifest.tsv").write_text(manifest_text, encoding="utf-8")
            if notes_text is not None:
                (member / "notes.md").write_text(notes_text, encoding="utf-8")
        code, out, _ = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/batch-header: batch manifest header must be exactly member,"
                      " input, encoding, colors", out)
        self.assertIn("FAIL base/batch-input: invalid batch manifest:", out)
        self.assertIn("input must be sample:<path relative to samples/>", out)
        self.assertIn("FAIL base/batch-prov: invalid batch manifest:", out)
        self.assertIn("input sample path is not registered in samples/MANIFEST.tsv", out)
        self.assertIn("FAIL base/batch-notes:", out)
        self.assertIn("member alpha notes.md must declare source `"
                      "item/material_family/copper/chain_overlay.png`", out)
        self.assertNotIn("metadata checks passed", out)

    def test_negative_oracle_format_gaps_fail(self):
        self.make_corpus()
        self.write_index("v1", self.V1_HEADER, [
            "bad-error\tnegative\tstructure\tentry.pxl,error\t-",
            "bad-detail\tnegative\tstructure\tentry.pxl,error\t-",
            "bad-deps\tnegative\tstructure\tentry.pxl,error,dependencies\t-",
        ])
        self.write_case("v1", "bad-error", {
            "entry.pxl": "{}",
            "notes.md": "notes\n",
            "expected.error": "PXL006\nPXL012\n",
        })
        self.write_case("v1", "bad-detail", {
            "entry.pxl": "{}",
            "notes.md": "notes\n",
            "expected.error": "PXL006\n",
            "expected.error_detail": "  \n\n",
        })
        self.write_case("v1", "bad-deps", {
            "entry.pxl": "{}",
            "notes.md": "notes\n",
            "expected.error": "PXL006\n",
            "expected.dependencies.tsv": "not a dependency manifest\n",
        })
        calls = []
        self.conformance.run = lambda binary, argv, workdir: (
            calls.append(list(argv)), (3, "", "PXL006: nope\n"))[1]
        code, out, _ = self.run_main()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/bad-error: expected.error must be a single line", out)
        self.assertIn("FAIL v1/bad-detail: expected.error_detail is empty", out)
        self.assertIn("FAIL v1/bad-deps: expected.dependencies.tsv line 1 must have exactly"
                      " 4 tab-separated cells", out)
        self.assertEqual([], calls)
        case = self.write_case("base", "neg-bad-deps", {
            "entry.pxl": "{}",
            "expected.error": "PXL006\n",
            "expected.dependencies.tsv": "garbage\n",
        })
        report = self.conformance.Report()
        work = self.tmp / "work"
        work.mkdir(exist_ok=True)
        self.conformance.check_case("stub", "base", case, "negative", report, work)
        self.assertEqual(0, report.ok)
        self.assertEqual(1, len(report.failures), report.failures)
        self.assertIn("must have exactly 4 tab-separated cells", report.failures[0])
        self.assertEqual([], calls)


class RoundFourteenMissingIndexTest(unittest.TestCase):
    """Round-14 finding: an indexed directory that is entirely absent must fail all three
    gates (conformance, determinism, differential), not vanish from the corpus walk."""

    def setUp(self):
        self.conformance = load("conformance")
        self.determinism = load("determinism")
        self.differential = load("differential")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round14_missing" / str(os.getpid())
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        (self.tmp / "CASES.tsv").write_text("case\tform\nghost\tbatch\n",
                                             encoding="utf-8")
        self._confs = [(self.conformance, self.conformance.CONF),
                       (self.determinism.corpus, self.determinism.corpus.CONF),
                       (self.differential.corpus, self.differential.corpus.CONF)]
        self._drun = self.determinism.run
        self._diffrun = self.differential.run

    def tearDown(self):
        self.determinism.run = self._drun
        self.differential.run = self._diffrun
        for module, conf in self._confs:
            module.CONF = conf
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def run_conformance(self, *extra):
        argv = sys.argv
        out, err = io.StringIO(), io.StringIO()
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work"), "--binary", "stub"] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = self.conformance.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def test_missing_indexed_directory_fails_conformance_determinism_differential(self):
        code, out, _ = self.run_conformance("--list")
        self.assertEqual(0, code, out)
        self.assertIn('total 1 {"missing": 1}', out)
        code, out, _ = self.run_conformance()
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/ghost: indexed case directory not found: base/ghost", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["determinism.py", "--binary", str(self.tmp / "no-such-binary"),
                        "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "det-work")]
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                code = self.determinism.main()
        finally:
            sys.argv = argv
        self.assertEqual(1, code)
        text = out.getvalue()
        self.assertIn("base/ghost", text)
        self.assertIn("indexed case directory not found", text)
        calls = []
        self.differential.run = lambda command, args, cwd: (
            calls.append(list(args)), (0, b"", b""))[1]
        argv = sys.argv
        out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java",
                        "--conformance-dir", str(self.tmp)]
            with contextlib.redirect_stdout(out):
                code = self.differential.main()
        finally:
            sys.argv = argv
        self.assertEqual(1, code)
        text = out.getvalue()
        self.assertIn("MISMATCH base/ghost", text)
        self.assertIn("indexed case directory not found", text)
        self.assertEqual([], calls)



class RoundFifteenConformanceTest(unittest.TestCase):
    """Round-15 findings: indexed row existence drives batch dispatch, base shape and
    batch aggregate/member metadata are validated, v1 input.png assets stay untouched,
    differential --only filters missing rows, members/ asset declarations are normalized,
    dependency paths and expected.error newlines are exact, and pending cases carry notes
    and a valid bindings carrier."""

    V1_HEADER = "case\tform\tdefect\texpected\tnotes\tcovers"
    BASE_HEADER = "case\tsource\tform\tsize\tcolors\tencoding\tcovers\tinput"
    SAMPLE = "sample:item/material_family/copper/chain_overlay.png"
    SAMPLE_REL = "item/material_family/copper/chain_overlay.png"

    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round15" / str(os.getpid())
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        self.conformance.CONF = self.tmp

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def write_index(self, suite, header, rows):
        target = (self.tmp / "CASES.tsv" if suite == "base"
                  else self.tmp / "v1" / "CASES.tsv")
        target.write_text(header + "\n" + "".join(row + "\n" for row in rows),
                          encoding="utf-8")

    def write_case(self, suite, name, files):
        base = (self.tmp / "cases" if suite == "base"
                else self.tmp / "v1" / "cases") / name
        base.mkdir(parents=True, exist_ok=True)
        for fname, data in files.items():
            path = base / fname
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(data, bytes):
                path.write_bytes(data)
            else:
                path.write_bytes(data.encode("utf-8"))
        return base

    def v1_row(self, name, form, expected="-", notes="-", defect="-", covers="-"):
        return "\t".join([name, form, defect, expected, notes, covers])

    def run_main(self, *extra):
        argv = sys.argv
        out, err = io.StringIO(), io.StringIO()
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work")] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = self.conformance.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def install_compile_run(self, width=4, height=4, rgba=None):
        rgba = bytes(width * height * 4) if rgba is None else rgba
        digest = hashlib.sha256(rgba).hexdigest()
        png = minimal_png(width, height, rgba)
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            if argv and argv[0] == "decode":
                return 0, str(width) + " " + str(height) + "\n" + digest + "\n", ""
            if argv and argv[0] == "compile":
                Path(argv[argv.index("-o") + 1]).write_bytes(png)
                if "--deps" in argv:
                    deps_src = Path(workdir) / "expected.dependencies.tsv"
                    if deps_src.is_file():
                        Path(argv[argv.index("--deps") + 1]).write_bytes(
                            deps_src.read_bytes())
                return 0, "", ""
            return 0, "", ""

        self.conformance.run = fake
        return calls, digest, png

    # A. Truncated v1 row (form cell absent) on a batch-shaped directory.
    def test_truncated_v1_row_on_batch_dir_fails_not_metadata_pass(self):
        self.write_index("v1", self.V1_HEADER, ["batch-copy"])
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        pxl = '{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char","palette":["00000000"]}'
        batch = self.write_case("v1", "batch-copy", {
            "notes.md": "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **1**;\n",
            "manifest.tsv": ("member\tinput\tencoding\tcolors\n"
                             "alpha\t" + self.SAMPLE + "\tchar\t1\n"),
            "members/alpha/entry.pxl": pxl,
            "members/alpha/input.png": minimal_png(4, 4, rgba),
            "members/alpha/expected.pixels.sha256": digest,
            "members/alpha/notes.md": ("- 来源:`" + self.SAMPLE_REL + "`\n"
                                       "- manifest input: " + self.SAMPLE + "\n"),
        })
        self.assertIsNotNone(self.conformance._case_index_row(batch))
        self.assertEqual("", self.conformance._v1_indexed_form(batch))
        self.assertEqual("entry.pxl", self.conformance.document_of(batch))
        calls, _digest, _png = self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/batch-copy:", out)
        self.assertIn("missing cell for column form", out)
        self.assertIn("unsupported current-suite form:", out)
        self.assertEqual([], calls, "indexed leaf shape must fail before any compile")

    # B. Indexed base shape validation.
    def test_incomplete_indexed_base_cases_fail_shape_before_dispatch(self):
        self.write_index("base", self.BASE_HEADER, [
            "empty-case\tsynthetic\tsingle\t1x1\t1\tchar\tcovers\tcommitted",
            "png-only\tsynthetic\tsingle\t1x1\t1\tchar\tcovers\tcommitted",
            "pxl-no-png\tsynthetic\tsingle\t4x4\t1\tchar\tcovers\tcommitted",
            "negative/neg-mutated\tsynthetic\tsingle\t-\t-\t-\tPXL006(抽取侧): bad png\tcommitted",
        ])
        self.write_case("base", "empty-case", {})
        self.write_case("base", "png-only", {
            "input.png": minimal_png(1, 1, bytes([0, 0, 0, 255])),
            "notes.md": "notes\n",
        })
        self.write_case("base", "pxl-no-png", {
            "expected.pxl": '{"width": 4, "height": 4}',
            "expected.pixels.sha256": hashlib.sha256(bytes(4 * 4 * 4)).hexdigest() + "\n",
            "notes.md": "notes\n",
        })
        self.write_case("base", "negative/neg-mutated", {
            "input.png": minimal_png(1, 1, bytes([0, 0, 0, 255])),
            "expected.error": "PXL001\n",
            "notes.md": "notes\n",
        })
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            if argv and argv[0] == "compile":
                Path(argv[argv.index("-o") + 1]).write_bytes(
                    minimal_png(4, 4, bytes(4 * 4 * 4)))
                return 0, "", ""
            return 0, "", ""

        self.conformance.run = fake
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/empty-case:", out)
        self.assertIn("base case is missing notes.md", out)
        self.assertIn("FAIL base/png-only: base positive case has no expected.pixels.sha256", out)
        self.assertIn("FAIL base/pxl-no-png: base positive expected.pxl case requires input.png",
                      out)
        self.assertIn("FAIL base/neg-mutated: base negative covers code PXL006"
                      " != expected.error PXL001", out)
        self.assertNotIn("SKIP base/", out)
        self.assertIn("passed 0, skipped 0, failed 4", out)
        self.assertEqual([], calls)

    def test_complete_valid_indexed_base_case_passes(self):
        self.write_index("base", self.BASE_HEADER, [
            "syn-valid\tsynthetic\tsingle\t4x4\t1\tchar\tplain\tcommitted",
        ])
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        self.write_case("base", "syn-valid", {
            "expected.pxl": '{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char","palette":["00000000"]}',
            "input.png": minimal_png(4, 4, rgba),
            "expected.pixels.sha256": digest,
            "notes.md": "round-trip positive\n",
        })
        calls, _digest, _png = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertTrue(any(argv == ["decode", "input.png"] for argv in calls), calls)
        self.assertTrue(any(argv and argv[0] == "compile" for argv in calls), calls)

    # C. Standalone PNG decoder cross-check applies to base fixtures only.
    def test_v1_selected_input_png_asset_is_not_decoded_as_base_fixture(self):
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("graph-input", "graph", "entry.pxl,pixels,dependencies"),
        ])
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        png = minimal_png(4, 4, rgba)
        entry = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
                 '"palette":["00000000"],"assets":{"img":{"kind":"png","path":"input.png"}},'
                 '"layers":[{"name":"a","blend":"normal","ops":['
                 '{"op":"stamp","asset":"img","x":0,"y":0}]}]}')
        deps = ("entry\tpxl\tentry.pxl\t" + "0" * 64 + "\n"
                + "dependency\tpng\tinput.png\t" + "1" * 64 + "\n")
        case = self.write_case("v1", "graph-input", {
            "entry.pxl": entry,
            "notes.md": "notes\n",
            "input.png": minimal_png(4, 4, bytes([10, 20, 30, 255]) * 16),
            "expected.pixels.sha256": digest,
            "expected.dependencies.tsv": deps,
        })
        deps_bytes = (case / "expected.dependencies.tsv").read_bytes()
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            if argv and argv[0] == "decode":
                return 1, "", "probe must not run for v1 input.png assets"
            Path(argv[argv.index("-o") + 1]).write_bytes(png)
            if "--deps" in argv:
                Path(argv[argv.index("--deps") + 1]).write_bytes(deps_bytes)
            return 0, "", ""

        self.conformance.run = fake
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertEqual(1, len(calls), calls)
        self.assertEqual("compile", calls[0][0])

    def test_v1_unused_crc_negative_input_png_asset_is_left_alone(self):
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("single-corrupt-asset", "graph",
                         "entry.pxl,pixels,dependencies"),
        ])
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        corrupt = bytearray(minimal_png(4, 4, rgba))
        corrupt[-13] ^= 0xFF  # IDAT chunk CRC
        with self.assertRaises(self.conformance.png_ref.PngRefError):
            self.conformance.png_ref.decode_rgba8(bytes(corrupt))
        entry = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
                 '"palette":["00000000"],"assets":{"unused":{"kind":"png","path":"input.png"}},'
                 '"layers":[]}')
        deps = ("entry\tpxl\tentry.pxl\t" + "0" * 64 + "\n"
                + "dependency\tpng\tinput.png\t" + "1" * 64 + "\n")
        self.write_case("v1", "single-corrupt-asset", {
            "entry.pxl": entry,
            "notes.md": "notes\n",
            "input.png": bytes(corrupt),
            "expected.pixels.sha256": digest,
            "expected.dependencies.tsv": deps,
        })
        calls, _digest, _png = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertEqual(1, len(calls), calls)
        self.assertEqual("compile", calls[0][0])

    def test_base_input_png_standalone_decode_cross_check_still_runs(self):
        self.write_index("base", self.BASE_HEADER, [
            "syn-rt\tsynthetic\tsingle\t4x4\t1\tchar\tcovers\tcommitted",
        ])
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        self.write_case("base", "syn-rt", {
            "expected.pxl": '{"width":4,"height":4,"encoding":"char","palette":["00000000"]}',
            "input.png": minimal_png(4, 4, rgba),
            "expected.pixels.sha256": digest,
            "notes.md": "round-trip positive\n",
        })
        calls = []

        def fake(binary, argv, workdir):
            calls.append((binary, list(argv)))
            if argv and argv[0] == "decode":
                return 0, "4 4\n" + "f" * 64 + "\n", ""
            return 0, "", ""

        self.conformance.run = fake
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/syn-rt: input.png decode:", out)
        self.assertTrue(any(argv == ["decode", "input.png"] for _b, argv in calls), calls)
        self.assertFalse(any(argv and argv[0] == "compile" for _b, argv in calls), calls)

    # D. Batch aggregate and member metadata.
    def make_valid_batch(self, name="batch-valid"):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        png = minimal_png(4, 4, rgba)
        pxl = '{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char","palette":["00000000"]}'
        batch = self.write_case("base", name, {
            "notes.md": ("## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n"
                         "- `members/alpha/expected.pxl` 与 `members/beta/expected.pxl`"
                         " 必须逐字节相同\n"),
            "manifest.tsv": ("member\tinput\tencoding\tcolors\n"
                             "alpha\t" + self.SAMPLE + "\tchar\t1\n"
                             "beta\t" + self.SAMPLE + "\tchar\t1\n"),
        })
        for member in ("alpha", "beta"):
            directory = batch / "members" / member
            directory.mkdir(parents=True)
            (directory / "expected.pxl").write_text(pxl, encoding="utf-8")
            (directory / "input.png").write_bytes(png)
            (directory / "expected.pixels.sha256").write_bytes((digest).encode("utf-8"))
            (directory / "notes.md").write_text(
                "- 来源:`" + self.SAMPLE_REL + "`\n"
                "- manifest input: " + self.SAMPLE + "\n", encoding="utf-8")
        self.write_index("base", "case\tform", [name + "\tbatch"])
        return batch

    def test_valid_batch_metadata_passes(self):
        self.make_valid_batch()
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 2, skipped 0, failed 0", out)
        self.assertIn("metadata checks passed 1", out)

    def test_batch_aggregate_member_count_fails_when_member_and_row_removed(self):
        batch = self.make_valid_batch()
        manifest = batch / "manifest.tsv"
        lines = [line for line in manifest.read_text(encoding="utf-8").splitlines()
                 if not line.startswith("beta\t")]
        manifest.write_text("\n".join(lines) + "\n", encoding="utf-8")
        shutil.rmtree(str(batch / "members" / "beta"))
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/batch-valid: invalid batch: ## aggregate does not state"
                      " member count 1", out)
        self.assertNotIn("metadata checks passed", out)

    def test_batch_dedupe_requires_byte_identical_expected_pxl(self):
        batch = self.make_valid_batch()
        target = batch / "members" / "beta" / "expected.pxl"
        target.write_bytes(target.read_bytes() + b"\n")
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("byte-identical", out)
        self.assertNotIn("metadata checks passed", out)

    def test_batch_positive_member_missing_input_png_fails_metadata(self):
        batch = self.make_valid_batch()
        (batch / "members" / "alpha" / "input.png").unlink()
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("positive member alpha is missing input.png", out)
        self.assertNotIn("metadata checks passed", out)

    def test_batch_manifest_member_name_pattern_rejects_bad_name(self):
        batch = self.make_valid_batch()
        manifest = batch / "manifest.tsv"
        manifest.write_text(manifest.read_text(encoding="utf-8").replace(
            "alpha\t", "BAD_NAME\t"), encoding="utf-8")
        (batch / "members" / "alpha").rename(batch / "members" / "BAD_NAME")
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("invalid member name 'BAD_NAME'", out)
        self.assertNotIn("metadata checks passed", out)

    def test_batch_member_deleted_notes_fails_metadata(self):
        batch = self.make_valid_batch()
        (batch / "members" / "alpha" / "notes.md").unlink()
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("member alpha is missing notes.md", out)
        self.assertNotIn("metadata checks passed", out)

    def test_batch_member_notes_source_must_match_backticked_sample(self):
        batch = self.make_valid_batch()
        notes = batch / "members" / "alpha" / "notes.md"
        notes.write_text(notes.read_text(encoding="utf-8").replace(
            "`" + self.SAMPLE_REL + "`", "`" + self.SAMPLE_REL + ".bak`"),
            encoding="utf-8")
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("member alpha notes.md declares source `" + self.SAMPLE_REL + ".bak`"
                      " but manifest.tsv input is `" + self.SAMPLE_REL + "`", out)
        self.assertNotIn("metadata checks passed", out)

    def test_batch_manifest_encoding_and_colors_must_match_expected_pxl(self):
        batch = self.make_valid_batch()
        manifest = batch / "manifest.tsv"
        text = manifest.read_text(encoding="utf-8").replace(
            "alpha\t" + self.SAMPLE + "\tchar\t1",
            "alpha\t" + self.SAMPLE + "\tillegal\txyz")
        manifest.write_text(text, encoding="utf-8")
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("positive member alpha expected.pxl encoding 'char'"
                      " != manifest 'illegal'", out)
        self.assertIn("manifest colors is not an integer", out)
        self.assertNotIn("metadata checks passed", out)

    # E. Differential --only filters missing indexed directories.
    def test_differential_only_filters_missing_dirs_before_reporting(self):
        differential = load("differential")
        (self.tmp / "cases" / "control").mkdir(parents=True)
        (self.tmp / "cases" / "control" / "expected.pxl").write_text("{}", encoding="utf-8")
        (self.tmp / "CASES.tsv").write_text(
            "case\tform\ncontrol\tsingle\nbgone\tsingle\n", encoding="utf-8")
        (self.tmp / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\n"
            "negative/vgone\tsingle\t-\tentry.pxl,pixels\t-\n", encoding="utf-8")
        calls = []

        def fake(command, args, cwd):
            calls.append((list(command), list(args)))
            return 0, b"", b""

        old_run = differential.run
        old_conf = differential.corpus.CONF
        argv = sys.argv
        differential.run = fake
        try:
            differential.corpus.CONF = self.tmp
            def invoke(*extra):
                out = io.StringIO()
                try:
                    sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java",
                                "fake-java", "--conformance-dir", str(self.tmp)] + list(extra)
                    with contextlib.redirect_stdout(out):
                        code = differential.main()
                finally:
                    sys.argv = argv
                return code, out.getvalue()

            code, text = invoke("--only", "control")
            self.assertEqual(0, code, text)
            self.assertIn("compared 1, mismatches 0", text)
            self.assertEqual(2, len(calls), calls)
            calls[:] = []
            code, text = invoke("--only", "vgone")
            self.assertEqual(1, code, text)
            self.assertIn("MISMATCH v1/vgone", text)
            self.assertIn("indexed case directory not found", text)
            self.assertIn("compared 0, mismatches 1", text)
            self.assertNotIn("bgone", text)
            self.assertNotIn("control", text)
            self.assertEqual([], calls)
        finally:
            differential.run = old_run
            differential.corpus.CONF = old_conf
            sys.argv = argv

    # F. Declared members/ assets are normalized and allowed, bindings included.
    def test_declared_members_asset_spellings_pass_shape(self):
        spellings = [
            'members/bad.png',
            'members\\/bad.png',
            'x/../members/bad.png',
        ]
        rows = []
        for index, spelling in enumerate(spellings):
            name = "neg-asset-" + str(index)
            rows.append(self.v1_row(name, "negative", "entry.pxl,error",
                                    defect="png"))
            entry = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
                     '"palette":["00000000"],"assets":{"bad":{"kind":"png","path":"'
                     + spelling + '"}},"layers":[]}')
            case = self.write_case("v1", name, {
                "entry.pxl": entry,
                "notes.md": "notes\n",
                "expected.error": "PXL006\n",
                "members/bad.png": b"not a png",
            })
            self.assertEqual([], self.conformance.indexed_shape_problems("v1", case),
                             spelling)
        self.write_index("v1", self.V1_HEADER, rows)
        # Malformed JSON is skipped by the discovery walk (the compiler reports the negative
        # PXL error): it must not crash discovery and must not declare members/ either.
        broken = self.write_case("v1", "broken-json", {
            "entry.pxl": '{"assets":{"bad":{"path":"members\\/bad.png",}}, busted',
            "expected.error": "PXL006\n",
            "members/bad.png": b"not a png",
        })
        self.assertFalse(self.conformance._declares_members_asset(broken))
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", broken))
        escaping = self.write_case("v1", "escaping", {
            "entry.pxl": '{"assets":{"bad":{"path":"../members/bad.png"}}}',
        })
        self.assertFalse(self.conformance._declares_members_asset(escaping))

    def test_bindings_case_may_declare_members_asset(self):
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("bind-members-ok", "bindings", "entry.pxl"),
        ])
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        entry = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
                 '"palette":["00000000"],"assets":{"a":{"kind":"png","path":"members/a.png"}},'
                 '"layers":[]}')
        case = self.write_case("v1", "bind-members-ok", {
            "entry.pxl": entry,
            "notes.md": "notes\n",
            "bindings.json": json.dumps({"targets": [
                {"name": "copper", "bindings": {}},
                {"name": "iron", "bindings": {}}]}),
            "expected.copper.pixels.sha256": digest,
            "expected.iron.pixels.sha256": digest,
            "members/a.png": minimal_png(4, 4, rgba),
        })
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", case))
        calls, _digest, _png = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertEqual(2, len(calls), calls)

    # G. Dependency logical paths, entry kind and expected.error newline handling.
    def test_dependency_manifest_rejects_illegal_paths_and_entry_kind(self):
        directory = self.tmp / "deps"
        directory.mkdir()
        path = directory / "expected.dependencies.tsv"
        sha = "0" * 64
        good = [
            "entry\tpxl\tentry.pxl\t" + sha,
            "dependency\tpng\tassets/a.png\t" + sha,
        ]
        cases = [
            ("valid", good, None),
            ("entry-png", ["entry\tpng\tentry.pxl\t" + sha], "entry kind must be pxl"),
            ("empty-path", [good[0], "dependency\tpxl\t\t" + sha], "logical path is empty"),
            ("parent-segment", [good[0], "dependency\tpxl\t../bad.png\t" + sha],
             "logical path must be normalized"),
            ("double-slash", [good[0], "dependency\tpxl\ta//b.png\t" + sha],
             "logical path must not contain '//'"),
            ("leading-slash", [good[0], "dependency\tpxl\t/a.png\t" + sha],
             "must not start or end with '/'"),
            ("dot-segment", [good[0], "dependency\tpng\ta/./b.png\t" + sha],
             "logical path must be normalized"),
            ("uppercase", [good[0], "dependency\tpng\tBad.png\t" + sha],
             "only [a-z0-9._/-]"),
        ]
        for label, lines, want in cases:
            path.write_text("\n".join(lines) + "\n", encoding="utf-8")
            problem = self.conformance._dependency_manifest_problem(path, "entry.pxl")
            if want is None:
                self.assertIsNone(problem, label)
            else:
                self.assertIsNotNone(problem, label)
                self.assertIn(want, problem, label)

    def test_logical_path_helper_enforces_normalization_and_length_caps(self):
        helper = self.conformance._logical_path_problem
        for good in ("entry.pxl", "assets/a-b_c.png", "a/b/c.pxl"):
            self.assertIsNone(helper(good), good)
        bad = ["", "/abs.png", "trail/", "a//b.png", ".", "..", "a/../b.png",
               "../a.png", "A.png", "a\\b.png", "a" * 256,
               "/".join(["a" * 100] * 41)]
        for text in bad:
            self.assertIsNotNone(helper(text), repr(text[:70]))
        self.assertIn("exceeds 255 bytes", helper("a" * 256))
        self.assertIn("exceeds 4096 bytes", helper("/".join(["a" * 100] * 41)))

    def test_expected_code_consumes_at_most_one_terminal_newline(self):
        directory = self.tmp / "oracle"
        directory.mkdir()
        path = directory / "expected.error"
        for raw in (b"PXL006", b"PXL006\n", b"PXL006\r\n", b"\xef\xbb\xbfPXL006\n"):
            path.write_bytes(raw)
            self.assertEqual("PXL006", self.conformance.expected_code(path), repr(raw))
        for raw in (b"PXL006\n\n", b"\nPXL006\n", b"PXL006\r\n\r\n",
                     b"PXL006\nPXL012\n", b"PXL006\r", b"PXL006 \n", b"", b"\n"):
            path.write_bytes(raw)
            with self.assertRaises(ValueError, msg=repr(raw)):
                self.conformance.expected_code(path)

    # H. Pending cases require notes.md explanation and a valid bindings carrier.
    def test_pending_cases_validate_notes_and_bindings_carrier(self):
        rows = [
            self.v1_row("pending-none", "single", "-", "pending: wait"),
            self.v1_row("pending-blank", "single", "-", "pending: wait"),
            self.v1_row("pending-bind-missing", "bindings", "-", "pending: wait"),
            self.v1_row("pending-bind-flat", "bindings", "-", "pending: wait"),
            self.v1_row("pending-bind-one", "bindings", "-", "pending: wait"),
            self.v1_row("pending-ok", "bindings", "-", "pending: wait"),
            self.v1_row("zz-valid", "single", "entry.pxl,pixels"),
        ]
        self.write_index("v1", self.V1_HEADER, rows)
        self.write_case("v1", "pending-none", {"entry.pxl": "{}"})
        self.write_case("v1", "pending-blank", {
            "entry.pxl": "{}",
            "notes.md": "\n\npending: later\n",
        })
        good_targets = json.dumps({"targets": [
            {"name": "copper", "bindings": {}},
            {"name": "iron", "bindings": {}}]})
        self.write_case("v1", "pending-bind-missing", {
            "entry.pxl": "{}",
            "notes.md": "pending: waiting\n",
        })
        self.write_case("v1", "pending-bind-flat", {
            "entry.pxl": "{}",
            "bindings.json": '{"x": "1"}',
            "notes.md": "pending: waiting\n",
        })
        self.write_case("v1", "pending-bind-one", {
            "entry.pxl": "{}",
            "bindings.json": json.dumps({"targets": [{"name": "copper", "bindings": {}}]}),
            "notes.md": "pending: waiting\n",
        })
        self.write_case("v1", "pending-ok", {
            "entry.pxl": "{}",
            "bindings.json": good_targets,
            "notes.md": "pending: waiting for stage 2\n\nmore later\n",
        })
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        self.write_case("v1", "zz-valid", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest,
        })
        calls, _digest, _png = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("pending case notes.md must explain the blocker", out)
        self.assertIn("form=bindings requires bindings.json with a targets array", out)
        self.assertIn("form=bindings requires an explicit targets array", out)
        self.assertIn("form=bindings requires at least 2 targets", out)
        self.assertIn("SKIP v1/pending-ok: pending case (not counted as pass)", out)
        self.assertIn("passed 1, skipped 1, failed 5", out)
        self.assertEqual(1, len(calls), calls)


class RoundSixteenConformanceTest(unittest.TestCase):
    """Round-16 findings: document selection is suite-aware (never a stray base entry.pxl),
    dedupe identity covers only the listed group, members/ and manifest.tsv declarations are
    read from every PXL document, base negatives enforce side/code before any skip, aggregate
    counts are heading/strict/wrap-aware, v1 metadata (duplicate rows, defect, notes.md) is
    enforced, bindings carriers are validated up front, and pixel digests are strictly one
    lowercase hex line."""

    V1_HEADER = "case\tform\tdefect\texpected\tnotes\tcovers"
    BASE_HEADER = "case\tsource\tform\tsize\tcolors\tencoding\tcovers\tinput"
    SAMPLE = "sample:item/material_family/copper/chain_overlay.png"
    SAMPLE_REL = "item/material_family/copper/chain_overlay.png"
    PXL = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
           '"palette":["00000000"]}')

    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round16" / str(os.getpid())
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        self.conformance.CONF = self.tmp

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def write_index(self, suite, header, rows):
        target = (self.tmp / "CASES.tsv" if suite == "base"
                  else self.tmp / "v1" / "CASES.tsv")
        target.write_text(header + "\n" + "".join(row + "\n" for row in rows),
                          encoding="utf-8")

    def write_case(self, suite, name, files):
        base = (self.tmp / "cases" if suite == "base"
                else self.tmp / "v1" / "cases") / name
        base.mkdir(parents=True, exist_ok=True)
        for fname, data in files.items():
            path = base / fname
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(data, bytes):
                path.write_bytes(data)
            else:
                path.write_bytes(data.encode("utf-8"))
        return base

    def v1_row(self, name, form, expected="-", notes="-", defect="-", covers="-"):
        return "\t".join([name, form, defect, expected, notes, covers])

    def run_main(self, *extra):
        argv = sys.argv
        out, err = io.StringIO(), io.StringIO()
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work")] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = self.conformance.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def install_compile_run(self, width=4, height=4, rgba=None):
        rgba = bytes(width * height * 4) if rgba is None else rgba
        digest = hashlib.sha256(rgba).hexdigest()
        png = minimal_png(width, height, rgba)
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            if argv and argv[0] == "decode":
                return 0, str(width) + " " + str(height) + "\n" + digest + "\n", ""
            if argv and argv[0] == "compile":
                Path(argv[argv.index("-o") + 1]).write_bytes(png)
                if "--deps" in argv:
                    deps_src = Path(workdir) / "expected.dependencies.tsv"
                    if deps_src.is_file():
                        Path(argv[argv.index("--deps") + 1]).write_bytes(
                            deps_src.read_bytes())
                return 0, "", ""
            return 0, "", ""

        self.conformance.run = fake
        return calls, digest, png

    def write_batch(self, name, notes, members):
        lines = ["member\tinput\tencoding\tcolors"]
        for member, spec in members.items():
            lines.append(member + "\t" + self.SAMPLE + "\t"
                         + spec.get("encoding", "char") + "\t" + spec.get("colors", "1"))
        files = {"notes.md": notes, "manifest.tsv": "\n".join(lines) + "\n"}
        batch = self.write_case("base", name, files)
        rgba = bytes(4 * 4 * 4)
        for member, spec in members.items():
            directory = batch / "members" / member
            directory.mkdir(parents=True, exist_ok=True)
            if spec.get("defect"):
                (directory / "input.png").write_bytes(
                    minimal_png(4, 4, rgba))
                (directory / "expected.error").write_text("PXL006\n", encoding="utf-8")
            else:
                (directory / "expected.pxl").write_bytes(spec.get("pxl", self.PXL.encode("utf-8")))
                (directory / "input.png").write_bytes(minimal_png(4, 4, rgba))
                digest = spec.get("digest", hashlib.sha256(rgba).hexdigest() + "\n")
                (directory / "expected.pixels.sha256").write_bytes(digest.encode("utf-8"))
            (directory / "notes.md").write_text(
                spec.get("notes", "- 来源:`" + self.SAMPLE_REL + "`\n"), encoding="utf-8")
        self.write_index("base", "case\tform", [name + "\tbatch"])
        return batch

    def batch_rows(self, batch):
        lines = (batch / "manifest.tsv").read_text(encoding="utf-8").splitlines()
        header = lines[0].split("\t")
        return [dict(zip(header, line.split("\t"))) for line in lines[1:] if line]

    def batch_problems(self, batch):
        rows = self.batch_rows(batch)
        return self.conformance._batch_metadata_problems(
            batch, rows, [row["member"] for row in rows])

    # 1. Indexed base document selection ignores a stray entry.pxl.
    def test_base_documents_ignore_stray_entry_pxl(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest()
        png = minimal_png(4, 4, rgba)
        self.write_index("base", self.BASE_HEADER, [
            "syn-rt\tsynthetic\tsingle\t4x4\t1\tchar\tcovers\tcommitted",
            "syn-render\tsynthetic\tsingle\t4x4\t1\tchar\tcovers\tcommitted",
            "negative/neg-render\tsynthetic\tsingle\t4x4\t1\tchar\tPXL001(渲染侧): bad\tcommitted",
        ])
        round_trip = self.write_case("base", "syn-rt", {
            "expected.pxl": self.PXL,
            "input.png": png,
            "expected.pixels.sha256": digest + "\n",
            "notes.md": "round-trip\n",
            "entry.pxl": '{"width":1,"height":1}',
        })
        render = self.write_case("base", "syn-render", {
            "input.pxl": self.PXL,
            "expected.pixels.sha256": digest + "\n",
            "notes.md": "render-only\n",
            "entry.pxl": '{"width":1,"height":1}',
        })
        negative = self.write_case("base", "negative/neg-render", {
            "input.pxl": "not PXL",
            "expected.error": "PXL001\n",
            "notes.md": "render negative\n",
            "entry.pxl": '{"width":1,"height":1}',
        })
        self.assertEqual("expected.pxl", self.conformance.document_of(round_trip))
        self.assertEqual("input.pxl", self.conformance.document_of(render))
        self.assertEqual("input.pxl", self.conformance.document_of(negative))
        self.assertEqual((4, 4), self.conformance._size_from_document(render))
        self.assertEqual("compile", self.conformance.classify(render))
        self.assertEqual("negative", self.conformance.classify(negative))
        seen = []

        def fake(binary, argv, workdir):
            seen.append((Path(workdir).name, list(argv)))
            if argv and argv[0] == "decode":
                return 0, "4 4\n" + digest + "\n", ""
            if "neg-render" in Path(workdir).name:
                return 3, "", "PXL001: not PXL\n"
            if argv and argv[0] == "compile":
                Path(argv[argv.index("-o") + 1]).write_bytes(png)
            return 0, "", ""

        self.conformance.run = fake
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 3, skipped 0, failed 0", out)
        documents = {argv[1] for _wd, argv in seen if argv and argv[0] != "decode"}
        self.assertEqual({"expected.pxl", "input.pxl"}, documents)
        for _wd, argv in seen:
            self.assertNotEqual("entry.pxl", argv[1], argv)
        png_neg = self.write_case("base", "negative/neg-png", {
            "input.png": png, "expected.error": "PXL006\n", "notes.md": "png\n"})
        overflow_neg = self.write_case("base", "negative/neg-overflow", {
            "input.png": png, "expected.error": "PXL005\n", "notes.md": "overflow\n"})
        self.assertIsNone(self.conformance.document_of(png_neg))
        self.assertEqual("png", self.conformance.classify(png_neg))
        self.assertIsNone(self.conformance.document_of(overflow_neg))
        self.assertEqual("importer", self.conformance.classify(overflow_neg))

    # 2. Dedupe identity is limited to the listed group; contradictory notes fail.
    def test_batch_dedupe_identity_applies_only_to_the_listed_group(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        shared = self.PXL.encode("utf-8")
        notes = ("## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **3**;\n"
                 "- `members/alpha/expected.pxl` 与 `members/gamma/expected.pxl` 必须逐字节相同\n")
        batch = self.write_batch("batch-dedupe", notes, {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared + b"\n", "digest": base_hex + "\n"},
            "gamma": {"pxl": shared, "digest": base_hex + "\n"},
        })
        self.assertEqual([], self.batch_problems(batch))
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("metadata checks passed 1", out)
        # Listed group now contains beta (differs by one trailing newline) while the
        # unrelated gamma still equals alpha: the listed-group claim must fail.
        (batch / "notes.md").write_text(
            "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **3**;\n"
            "- `members/alpha/expected.pxl` 与 `members/beta/expected.pxl` 必须逐字节相同\n",
            encoding="utf-8")
        problems = self.batch_problems(batch)
        self.assertTrue(any("byte-identical" in p and "differ" in p for p in problems),
                        problems)
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("byte-identical", out)
        self.assertNotIn("metadata checks passed", out)

    def test_batch_dedupe_group_and_digest_claims_are_checked(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        shared = self.PXL.encode("utf-8")
        batch = self.write_batch("batch-nogroup",
                                 "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n"
                                 "- `expected.pxl` 逐字节相同\n", {
                                     "alpha": {"pxl": shared, "digest": base_hex + "\n"},
                                     "beta": {"pxl": shared, "digest": base_hex + "\n"},
                                 })
        problems = self.batch_problems(batch)
        self.assertTrue(any("lists no group of at least 2 members" in p for p in problems),
                        problems)
        ghost_notes = ("## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n"
                       "- `members/alpha/expected.pxl` 与 `members/ghost/expected.pxl` 必须逐字节相同\n")
        batch = self.write_batch("batch-ghost-group", ghost_notes, {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared, "digest": base_hex + "\n"},
        })
        problems = self.batch_problems(batch)
        self.assertTrue(any("ghost" in p and "does not list" in p for p in problems), problems)
        defect_notes = ("## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **3**;\n"
                        "- `members/alpha/expected.pxl` 与 `members/bad/expected.pxl` 必须逐字节相同\n")
        batch = self.write_batch("batch-defect-group", defect_notes, {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared, "digest": base_hex + "\n"},
            "bad": {"defect": True, "encoding": "-", "colors": "-"},
        })
        problems = self.batch_problems(batch)
        self.assertTrue(any("bad" in p and "not a positive member" in p for p in problems),
                        problems)
        digest_notes = ("## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n"
                        "- `members/alpha/expected.pxl` 与 `members/beta/expected.pxl` 必须逐字节相同;\n"
                        "- 两份 `expected.pixels.sha256` 也必须逐字节相同\n")
        batch = self.write_batch("batch-digest-diff", digest_notes, {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared, "digest": "1" * 64 + "\n"},
        })
        problems = self.batch_problems(batch)
        self.assertTrue(any("expected.pixels.sha256 files are" in p and "byte-identical" in p
                            for p in problems), problems)

    # 6. Aggregate: real heading, contradictory counts, soft-wrapped declarations.
    def test_aggregate_heading_count_and_wrap_rules(self):
        self.assertEqual("", self.conformance._aggregate_section(
            "## notes only: `## aggregate`\n\n- `manifest.tsv` 行数 = 2\n"))
        self.assertEqual("", self.conformance._aggregate_section("### aggregate\n"))
        self.assertIn("## aggregate",
                      self.conformance._aggregate_section("## aggregate  \nbody\n"))
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        shared = self.PXL.encode("utf-8")
        members = {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared, "digest": base_hex + "\n"},
        }
        batch = self.write_batch("batch-agg", "## aggregate\n", members)

        def problems_for(notes):
            (batch / "notes.md").write_text(notes, encoding="utf-8")
            return self.batch_problems(batch)

        self.assertEqual([], problems_for(
            "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n"))
        self.assertEqual([], problems_for(
            "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数\n  = **2**;\n"))
        problems = problems_for(
            "## aggregate\n\n- `manifest.tsv` 行数 = 3，成员目录数 = **2**;\n")
        self.assertTrue(any("does not state member count 2" in p for p in problems), problems)
        problems = problems_for(
            "## notes only: `## aggregate`\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n")
        self.assertTrue(any("has no ## aggregate section" in p for p in problems), problems)
        problems = problems_for("## aggregate\n\nno numbers here\n")
        self.assertTrue(any("does not state member count 2" in p for p in problems), problems)
        mixed = self.write_batch("batch-split", "## aggregate\n", {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "bad": {"defect": True, "encoding": "-", "colors": "-"},
        })

        def split_problems(notes):
            (mixed / "notes.md").write_text(notes, encoding="utf-8")
            return self.batch_problems(mixed)

        self.assertEqual([], split_problems(
            "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n"
            "- 往返正例成员 **1** 个，已知缺陷成员 **1** 个\n"))
        self.assertEqual([], split_problems(
            "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n"
            "- 往返正例成员\n  **1** 个，已知缺陷成员\n  **1** 个\n"))
        problems = split_problems(
            "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n"
            "- 正例 **2** 个，缺陷 **1** 个\n")
        self.assertTrue(any("正例 count" in p and "disagrees" in p for p in problems), problems)
        problems = split_problems(
            "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n")
        self.assertTrue(any("does not state 正例 count 1" in p for p in problems), problems)
        self.assertTrue(any("does not state 缺陷 count 1" in p for p in problems), problems)

    # 3. members/ asset declared transitively in a PXL document; stray members/ rejected.
    def test_transitive_members_asset_allowed_and_stray_members_rejected(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        png = minimal_png(4, 4, rgba)
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("graph-transitive", "graph", "entry.pxl,pixels,dependencies"),
            self.v1_row("graph-stray", "graph", "entry.pxl,pixels"),
        ])
        entry = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
                 '"palette":["00000000"],"assets":{"blade":{"kind":"pxl","path":"parts/blade.pxl"}},'
                 '"layers":[]}')
        blade = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
                 '"palette":["00000000"],"assets":{"bad":{"kind":"png","path":"../members/bad.png"}},'
                 '"layers":[]}')
        deps = ("entry\tpxl\tentry.pxl\t" + "0" * 64 + "\n"
                + "dependency\tpng\tmembers/bad.png\t" + "1" * 64 + "\n"
                + "dependency\tpxl\tparts/blade.pxl\t" + "2" * 64 + "\n")
        transitive = self.write_case("v1", "graph-transitive", {
            "entry.pxl": entry,
            "parts/blade.pxl": blade,
            "members/bad.png": png,
            "expected.pixels.sha256": digest,
            "expected.dependencies.tsv": deps,
            "notes.md": "notes\n",
        })
        self.assertTrue(self.conformance._declares_members_asset(transitive))
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", transitive))
        stray = self.write_case("v1", "graph-stray", {
            "entry.pxl": ('{"format":"PXL","version":1,"width":4,"height":4,'
                          '"encoding":"char","palette":["00000000"],"layers":[]}'),
            "members/alpha/entry.pxl": '{"assets":{"x":{"kind":"png","path":"../bad.png"}}}',
            "members/alpha/bad.png": png,
            "expected.pixels.sha256": digest,
            "notes.md": "notes\n",
        })
        self.assertFalse(self.conformance._declares_members_asset(stray))
        self.assertIn("form=graph case must not carry batch members/",
                      self.conformance.indexed_shape_problems("v1", stray))
        calls, _d, _p = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/graph-stray: form=graph case must not carry batch members/",
                      out)
        self.assertEqual(1, len(calls), calls)
        self.assertIn("graph-transitive", " ".join(calls[0]))

    # 3b. A graph asset literally named manifest.tsv is allowed only when declared.
    def test_manifest_tsv_asset_declared_in_pxl_is_accepted(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("graph-manifest-asset", "graph", "entry.pxl,pixels,dependencies"),
        ])
        entry = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
                 '"palette":["00000000"],"assets":{"m":{"kind":"pxl","path":"manifest.tsv"}},'
                 '"layers":[]}')
        deps = ("entry\tpxl\tentry.pxl\t" + "0" * 64 + "\n"
                + "dependency\tpxl\tmanifest.tsv\t" + "1" * 64 + "\n")
        case = self.write_case("v1", "graph-manifest-asset", {
            "entry.pxl": entry,
            "manifest.tsv": ('{"format":"PXL","version":1,"width":4,"height":4,'
                             '"encoding":"char","palette":["00000000"],"layers":[]}'),
            "expected.pixels.sha256": digest,
            "expected.dependencies.tsv": deps,
            "notes.md": "notes\n",
        })
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", case))
        calls, _d, _p = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        (case / "entry.pxl").write_text(
            '{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
            '"palette":["00000000"],"layers":[]}', encoding="utf-8")
        self.assertIn("form=graph case must not carry batch manifest.tsv",
                      self.conformance.indexed_shape_problems("v1", case))
        calls[:] = []
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/graph-manifest-asset: form=graph case must not carry batch"
                      " manifest.tsv", out)
        self.assertEqual([], calls)

    # 4. Base negative without expected.error fails cleanly; other cases still run.
    def test_base_negative_missing_expected_error_reports_without_traceback(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        png = minimal_png(4, 4, rgba)
        self.write_index("base", self.BASE_HEADER, [
            "negative/neg-noerr\tsynthetic\tsingle\t4x4\t1\tchar\tPXL001(渲染侧): bad\tcommitted",
            "syn-ok\tsynthetic\tsingle\t4x4\t1\tchar\tcovers\tcommitted",
        ])
        self.write_case("base", "negative/neg-noerr", {
            "input.pxl": "{}",
            "notes.md": "negative without oracle\n",
        })
        self.write_case("base", "syn-ok", {
            "expected.pxl": self.PXL,
            "input.png": png,
            "expected.pixels.sha256": digest,
            "notes.md": "ok\n",
        })
        calls, _d, _p = self.install_compile_run(rgba=rgba)
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/neg-noerr: base negative case has no expected.error", out)
        self.assertNotIn("Traceback", out + err)
        self.assertIn("passed 1, skipped 0, failed 1", out)
        self.assertTrue(any("syn-ok" in " ".join(argv) for argv in calls), calls)

    # 5. Base negative code domain is enforced by side before any importer skip.
    def test_base_negative_side_code_domain_is_enforced_before_any_skip(self):
        png = minimal_png(4, 4, bytes(4 * 4 * 4))
        self.write_index("base", self.BASE_HEADER, [
            "negative/neg-bad-extract\tsynthetic\tsingle\t-\t-\t-\tPXL001(抽取侧): bad\tcommitted",
            "negative/neg-bad-render\tsynthetic\tsingle\t-\t-\t-\tPXL006(渲染侧): bad\tcommitted",
            "negative/neg-render-007\tsynthetic\tsingle\t-\t-\t-\tPXL007(渲染侧): version\tcommitted",
        ])
        bad_extract = self.write_case("base", "negative/neg-bad-extract", {
            "input.png": png, "expected.error": "PXL001\n", "notes.md": "extraction\n"})
        bad_render = self.write_case("base", "negative/neg-bad-render", {
            "input.pxl": "{}", "expected.error": "PXL006\n", "notes.md": "render\n"})
        ok_render = self.write_case("base", "negative/neg-render-007", {
            "input.pxl": "{}", "expected.error": "PXL007\n", "notes.md": "render\n"})
        self.assertEqual("importer", self.conformance.classify(bad_extract))
        self.assertIn("base negative 抽取侧 expects only PXL005 or PXL006, not PXL001",
                      self.conformance.indexed_shape_problems("base", bad_extract))
        self.assertIn("base negative 渲染侧 expects only a render-side code"
                      " (PXL001-PXL005, PXL007-PXL012), not PXL006",
                      self.conformance.indexed_shape_problems("base", bad_render))
        self.assertEqual([], self.conformance.indexed_shape_problems("base", ok_render))
        calls = []

        def fake(binary, argv, workdir):
            calls.append((Path(workdir).name, list(argv)))
            if "neg-render-007" in Path(workdir).name:
                return 3, "", "PXL007: unsupported version\n"
            return 0, "", ""

        self.conformance.run = fake
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/neg-bad-extract: base negative 抽取侧 expects only PXL005"
                      " or PXL006, not PXL001", out)
        self.assertIn("FAIL base/neg-bad-render: base negative 渲染侧 expects only a"
                      " render-side code (PXL001-PXL005, PXL007-PXL012), not PXL006", out)
        self.assertNotIn("SKIP base/neg-bad-extract", out)
        self.assertIn("passed 1, skipped 0, failed 2", out)
        self.assertEqual(2, len(calls), calls)
        self.assertFalse(any("neg-bad" in wd for wd, _argv in calls), calls)

    # 8. v1 index metadata: duplicate rows, defect column, notes.md.
    def test_v1_index_duplicate_rows_defect_and_notes_md_are_enforced(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        row = self.v1_row("dup-case", "single", "entry.pxl,pixels")
        self.write_index("v1", self.V1_HEADER, [row, row])
        dup = self.write_case("v1", "dup-case", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "expected.pixels.sha256": digest,
        })
        self.assertEqual(2, self.conformance._duplicate_index_cases("v1", "dup-case"))
        self.assertEqual(1, len(self.conformance.cases(["v1"])))
        problems = self.conformance.indexed_shape_problems("v1", dup)
        self.assertIn("index has duplicate rows for case dup-case", problems)
        self.assertIn("case is missing notes.md", problems)
        calls, _d, _p = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("index has duplicate rows for case dup-case", out)
        self.assertIn("case is missing notes.md", out)
        self.assertEqual([], calls)
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("tdup-case", "single", "entry.pxl,pixels"),
            "tdup-case",
        ])
        tdup = self.write_case("v1", "tdup-case", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "expected.pixels.sha256": digest,
            "notes.md": "notes\n",
        })
        self.assertEqual(2, self.conformance._duplicate_index_cases("v1", "tdup-case"))
        self.assertIn("index has duplicate rows for case tdup-case",
                      self.conformance.indexed_shape_problems("v1", tdup))
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("neg-bad-defect", "negative", "entry.pxl,error", defect="-"),
            self.v1_row("neg-unknown-defect", "negative", "entry.pxl,error", defect="bogus"),
            self.v1_row("single-bad-defect", "single", "entry.pxl,pixels", defect="structure"),
            self.v1_row("neg-ok-defect", "negative", "entry.pxl,error", defect="structure"),
        ])
        neg_bad = self.write_case("v1", "neg-bad-defect", {
            "entry.pxl": "{}", "expected.error": "PXL006\n", "notes.md": "notes\n"})
        neg_unknown = self.write_case("v1", "neg-unknown-defect", {
            "entry.pxl": "{}", "expected.error": "PXL006\n", "notes.md": "notes\n"})
        single_bad = self.write_case("v1", "single-bad-defect", {
            "entry.pxl": '{"width": 4, "height": 4}', "expected.pixels.sha256": digest,
            "notes.md": "notes\n"})
        neg_ok = self.write_case("v1", "neg-ok-defect", {
            "entry.pxl": "{}", "expected.error": "PXL006\n", "notes.md": "notes\n"})
        self.assertTrue(any("form=negative index defect must be one of" in p
                            for p in self.conformance.indexed_shape_problems("v1", neg_bad)))
        self.assertTrue(any("form=negative index defect must be one of" in p
                            for p in self.conformance.indexed_shape_problems(
                                "v1", neg_unknown)))
        self.assertIn("form=single index defect must be '-', got 'structure'",
                      self.conformance.indexed_shape_problems("v1", single_bad))
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", neg_ok))

    # 9. targets_of validates binding convertibility (pending and ready carriers).
    def test_targets_of_validates_bindings_convertibility(self):
        probe = self.tmp / "v1" / "cases" / "bind-probe"

        def targets(payload):
            shutil.rmtree(str(probe), ignore_errors=True)
            probe.mkdir(parents=True)
            (probe / "entry.pxl").write_text("{}", encoding="utf-8")
            if not isinstance(payload, str):
                payload = json.dumps(payload)
            (probe / "bindings.json").write_text(payload, encoding="utf-8")
            return self.conformance.targets_of(probe)

        with self.assertRaises(ValueError) as caught:
            targets({"targets": [{"name": "a", "bindings": None},
                                 {"name": "b", "bindings": {}}]})
        self.assertIn("must be an object", str(caught.exception))
        for bad in ({"targets": [{"name": "a", "bindings": {"slot": [1, 2]}},
                                 {"name": "b", "bindings": {}}]},
                    {"targets": [{"name": "a", "bindings": {"slot": None}},
                                 {"name": "b", "bindings": {}}]},
                    {"targets": [{"name": "a", "bindings": {"slot": 1.5}},
                                 {"name": "b", "bindings": {}}]},
                    {"targets": [{"name": "a", "bindings": {"slot": "x\u0000y"}},
                                 {"name": "b", "bindings": {}}]},
                    {"slot": [1, 2]}):
            with self.assertRaises(ValueError, msg=repr(bad)):
                targets(bad)
        with self.assertRaises(ValueError) as caught:
            targets({"targets": [{"name": "a", "bindings": {"slot": "x\u0000y"}},
                                 {"name": "b", "bindings": {}}]})
        self.assertIn("NUL", str(caught.exception))
        with self.assertRaises(ValueError) as caught:
            targets({"slot": [1, 2]})
        self.assertIn("unsupported binding value", str(caught.exception))
        self.assertEqual([("a", {}), ("b", {"n": 1, "ok": True, "s": "v"})],
                         targets({"targets": [
                             {"name": "a"},
                             {"name": "b", "bindings": {"n": 1, "ok": True, "s": "v"}}]}))
        shutil.rmtree(str(probe), ignore_errors=True)
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("pending-bad-value", "bindings", "-", "pending: wait"),
            self.v1_row("ready-bad-value", "bindings", "entry.pxl"),
        ])
        self.write_case("v1", "pending-bad-value", {
            "entry.pxl": "{}",
            "notes.md": "pending: wait\n",
            "bindings.json": json.dumps({"targets": [
                {"name": "a", "bindings": {"slot": [1, 2]}},
                {"name": "b", "bindings": {}}]}),
        })
        self.write_case("v1", "ready-bad-value", {
            "entry.pxl": "{}",
            "notes.md": "notes\n",
            "bindings.json": json.dumps({"targets": [
                {"name": "a", "bindings": {"slot": [1, 2]}},
                {"name": "b", "bindings": {}}]}),
            "expected.a.pixels.sha256": "0" * 64 + "\n",
            "expected.b.pixels.sha256": "0" * 64 + "\n",
        })
        pending = self.tmp / "v1" / "cases" / "pending-bad-value"
        problems = self.conformance.indexed_shape_problems("v1", pending)
        self.assertTrue(any("pending bindings case is invalid" in p
                            and "unsupported binding value" in p for p in problems), problems)
        calls, _d, _p = self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/pending-bad-value", out)
        self.assertIn("FAIL v1/ready-bad-value", out)
        self.assertIn("unsupported binding value", out)
        self.assertEqual([], calls)

    # 10. Pixel digest files are strictly one lowercase hex line plus one LF.
    def test_pixel_digest_format_is_strict_everywhere(self):
        hex64 = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        path = self.tmp / "digest-probe"
        path.write_bytes(b"")
        # Extension §13.3.3/§13.3.4: exactly ^[0-9a-f]{64}\n$; the terminal LF is mandatory.
        for raw in ((hex64 + "\n").encode("ascii"),):
            path.write_bytes(raw)
            self.assertEqual(hex64, self.conformance.read_digest(path))
        for raw in (hex64.encode("ascii"), (hex64 + "\r\n").encode("ascii"),
                    (hex64 + "\n\n").encode("ascii"), (hex64 + "\n ").encode("ascii"),
                    (hex64 + "\r").encode("ascii"), (hex64.upper() + "\n").encode("ascii"),
                    ("0" * 63 + "\n").encode("ascii"), b"", b"\n",
                    b"\xef\xbb\xbf" + (hex64 + "\n").encode("ascii")):
            path.write_bytes(raw)
            with self.assertRaises(ValueError, msg=repr(raw)):
                self.conformance.read_digest(path)
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("single-bad-digest", "single", "entry.pxl,pixels"),
        ])
        case = self.write_case("v1", "single-bad-digest", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": hex64 + "\n\n",
        })
        problems = self.conformance.indexed_shape_problems("v1", case)
        self.assertTrue(any("expected pixel digest must be 64 lowercase hex + single LF" in p
                            for p in problems), problems)
        calls, _d, _p = self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("expected pixel digest must be 64 lowercase hex + single LF", out)
        self.assertEqual([], calls)
        base_case = self.write_case("base", "syn-bad-digest", {
            "expected.pxl": self.PXL,
            "input.png": minimal_png(4, 4, bytes(4 * 4 * 4)),
            "expected.pixels.sha256": hex64 + "\n\n",
            "notes.md": "notes\n",
        })

        def fake(binary, argv, workdir):
            if argv and argv[0] == "compile":
                Path(argv[argv.index("-o") + 1]).write_bytes(
                    minimal_png(4, 4, bytes(4 * 4 * 4)))
            return 0, "", ""

        self.conformance.run = fake
        report = self.conformance.Report()
        work = self.tmp / "work"
        work.mkdir(exist_ok=True)
        self.conformance.check_case("stub", "base", base_case, "compile", report, work)
        self.assertEqual(0, report.ok)
        self.assertEqual(1, len(report.failures), report.failures)
        self.assertIn("expected pixel digest must be 64 lowercase hex + single LF",
                      report.failures[0])
        shared = self.PXL.encode("utf-8")
        notes = ("## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n"
                 "- `members/alpha/expected.pxl` 与 `members/beta/expected.pxl` 必须逐字节相同;\n"
                 "- 两份 `expected.pixels.sha256` 也必须逐字节相同\n")
        batch = self.write_batch("batch-bad-digest", notes, {
            "alpha": {"pxl": shared, "digest": hex64 + "\n"},
            "beta": {"pxl": shared, "digest": hex64 + "\n\n"},
        })
        problems = self.batch_problems(batch)
        self.assertTrue(any("expected pixel digest must be 64 lowercase hex + single LF" in p
                            for p in problems), problems)
        calls, _d, _p = self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("expected pixel digest must be 64 lowercase hex + single LF", out)
        self.assertNotIn("metadata checks passed", out)

    # 7. Batch member notes need only the backticked source, not the sample: spelling.
    def test_batch_member_notes_need_only_the_backticked_source(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        shared = self.PXL.encode("utf-8")
        notes = "## aggregate\n\n- `manifest.tsv` 行数 = 成员目录数 = **2**;\n"
        batch = self.write_batch("batch-provenance", notes, {
            "alpha": {"pxl": shared, "digest": base_hex + "\n",
                      "notes": "- 来源:`" + self.SAMPLE_REL + "`\n"},
            "beta": {"pxl": shared, "digest": base_hex + "\n",
                     "notes": "- 来源:`" + self.SAMPLE_REL + "`\n"},
        })
        self.assertEqual([], self.conformance._batch_manifest_problems(
            batch, self.batch_rows(batch)))
        self.assertEqual([], self.batch_problems(batch))
        (batch / "members" / "alpha" / "notes.md").write_text(
            "- 来源:`item/material_family/wood/chain_overlay.png`\n", encoding="utf-8")
        problems = self.batch_problems(batch)
        self.assertIn("member alpha notes.md declares source "
                      "`item/material_family/wood/chain_overlay.png` but manifest.tsv input is `"
                      + self.SAMPLE_REL + "`", problems)
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("member alpha notes.md declares source", out)
        self.assertNotIn("metadata checks passed", out)


class RoundSeventeenConformanceTest(unittest.TestCase):
    """Round-17 findings: batch member document/artifact agreement, document-graph asset
    discovery, explicit digest claim groups, defect member code domain, fenced/contradictory
    aggregate counts, mandatory v1 index columns, bindings carriers on pending non-bindings
    rows, and strict LF-terminated pixel digests."""

    V1_HEADER = "case\tform\tdefect\texpected\tnotes\tcovers"
    BASE_HEADER = "case\tsource\tform\tsize\tcolors\tencoding\tcovers\tinput"
    SAMPLE = "sample:item/material_family/copper/chain_overlay.png"
    SAMPLE_REL = "item/material_family/copper/chain_overlay.png"
    PXL = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
           '"palette":["00000000"]}')
    BT = chr(96)

    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round17" / str(os.getpid())
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        self.conformance.CONF = self.tmp

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def write_index(self, suite, header, rows):
        target = (self.tmp / "CASES.tsv" if suite == "base"
                  else self.tmp / "v1" / "CASES.tsv")
        target.write_text(header + "\n" + "".join(row + "\n" for row in rows),
                          encoding="utf-8")

    def write_case(self, suite, name, files):
        base = (self.tmp / "cases" if suite == "base"
                else self.tmp / "v1" / "cases") / name
        base.mkdir(parents=True, exist_ok=True)
        for fname, data in files.items():
            path = base / fname
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(data, bytes):
                path.write_bytes(data)
            else:
                path.write_bytes(data.encode("utf-8"))
        return base

    def v1_row(self, name, form, expected="-", notes="-", defect="-", covers="-"):
        return "\t".join([name, form, defect, expected, notes, covers])

    def q(self, text):
        return self.BT + text + self.BT

    def run_main(self, *extra):
        argv = sys.argv
        out, err = io.StringIO(), io.StringIO()
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work")] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = self.conformance.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def install_compile_run(self, width=4, height=4, rgba=None):
        rgba = bytes(width * height * 4) if rgba is None else rgba
        digest = hashlib.sha256(rgba).hexdigest()
        png = minimal_png(width, height, rgba)
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            if argv and argv[0] == "decode":
                return 0, str(width) + " " + str(height) + "\n" + digest + "\n", ""
            if argv and argv[0] == "compile":
                Path(argv[argv.index("-o") + 1]).write_bytes(png)
                if "--deps" in argv:
                    deps_src = Path(workdir) / "expected.dependencies.tsv"
                    if deps_src.is_file():
                        Path(argv[argv.index("--deps") + 1]).write_bytes(
                            deps_src.read_bytes())
                return 0, "", ""
            return 0, "", ""

        self.conformance.run = fake
        return calls, digest, png

    def write_batch(self, name, notes, members):
        lines = ["member\tinput\tencoding\tcolors"]
        for member, spec in members.items():
            lines.append(member + "\t" + self.SAMPLE + "\t"
                         + spec.get("encoding", "char") + "\t" + spec.get("colors", "1"))
        files = {"notes.md": notes, "manifest.tsv": "\n".join(lines) + "\n"}
        batch = self.write_case("base", name, files)
        rgba = bytes(4 * 4 * 4)
        for member, spec in members.items():
            directory = batch / "members" / member
            directory.mkdir(parents=True, exist_ok=True)
            if spec.get("defect"):
                (directory / "input.png").write_bytes(minimal_png(4, 4, rgba))
                (directory / "expected.error").write_bytes(
                    spec.get("error", "PXL006\n").encode("utf-8"))
            else:
                (directory / "expected.pxl").write_bytes(
                    spec.get("pxl", self.PXL.encode("utf-8")))
                (directory / "input.png").write_bytes(minimal_png(4, 4, rgba))
                digest = spec.get("digest", hashlib.sha256(rgba).hexdigest() + "\n")
                (directory / "expected.pixels.sha256").write_bytes(digest.encode("utf-8"))
            (directory / "notes.md").write_bytes(
                spec.get("notes", "- 来源:" + self.q(self.SAMPLE_REL) + "\n").encode("utf-8"))
        self.write_index("base", "case\tform", [name + "\tbatch"])
        return batch

    def batch_rows(self, batch):
        lines = (batch / "manifest.tsv").read_text(encoding="utf-8").splitlines()
        header = lines[0].split("\t")
        return [dict(zip(header, line.split("\t"))) for line in lines[1:] if line]

    def batch_problems(self, batch):
        rows = self.batch_rows(batch)
        return self.conformance._batch_metadata_problems(
            batch, rows, [row["member"] for row in rows])

    # F2: stray input.pxl/entry.pxl in batch members and the document the member compiles.
    def test_batch_positive_member_stray_document_artifacts_fail(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        shared = self.PXL.encode("utf-8")
        notes = ("## aggregate\n\n- " + self.q("manifest.tsv")
                 + " 行数 = 成员目录数 = **2**;\n")
        batch = self.write_batch("batch-stray-input", notes, {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared, "digest": base_hex + "\n"},
        })
        self.assertEqual([], self.batch_problems(batch))
        alpha = batch / "members" / "alpha"
        # Reproduce the bypass: stray input.pxl holds the original document while the
        # validated expected.pxl is palette-mutated.
        (alpha / "input.pxl").write_bytes(shared)
        (alpha / "expected.pxl").write_bytes(
            ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
             '"palette":["FF0000FF"]}').encode("utf-8"))
        self.assertEqual("expected.pxl", self.conformance.document_of(alpha))
        problems = self.batch_problems(batch)
        self.assertTrue(any("positive member alpha must not carry input.pxl" in p
                            for p in problems), problems)
        member_problem = self.conformance._batch_member_problem(alpha, "no-probe")
        self.assertIsNotNone(member_problem)
        self.assertIn("input.pxl", member_problem)
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/batch-stray-input", out)
        self.assertNotIn("metadata checks passed", out)
        (alpha / "input.pxl").unlink()
        (alpha / "entry.pxl").write_bytes(b"{}")
        problems = self.batch_problems(batch)
        self.assertTrue(any("positive member alpha must not carry entry.pxl" in p
                            for p in problems), problems)
        self.assertIn("entry.pxl",
                      self.conformance._batch_member_problem(alpha, "no-probe"))

    def test_batch_defect_member_stray_document_artifacts_fail(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        shared = self.PXL.encode("utf-8")
        notes = ("## aggregate\n\n- " + self.q("manifest.tsv")
                 + " 行数 = 成员目录数 = **2**;\n"
                 "- 正例成员数 = **1**, 缺陷成员数 = **1**\n")
        batch = self.write_batch("batch-defect-stray", notes, {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "bad": {"defect": True, "encoding": "-", "colors": "-"},
        })
        self.assertEqual([], self.batch_problems(batch))
        bad = batch / "members" / "bad"
        for name in ("input.pxl", "entry.pxl", "expected.pxl"):
            (bad / name).write_bytes(b"{}")
            problems = self.batch_problems(batch)
            self.assertTrue(any("defect member bad must not carry " + name in p
                                for p in problems), problems)
            member_problem = self.conformance._batch_member_problem(bad, "no-probe")
            self.assertIsNotNone(member_problem)
            self.assertIn(name, member_problem)

    # F3: document-graph asset discovery.
    def test_invalid_utf8_and_deep_json_entry_documents_do_not_crash(self):
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("neg-invalid-utf8", "negative", "entry.pxl,error",
                        defect="structure"),
            self.v1_row("neg-deep-json", "negative", "entry.pxl,error",
                        defect="structure"),
        ])
        bad_utf8 = self.write_case("v1", "neg-invalid-utf8", {
            "entry.pxl": b"\xff\xfe{\xff\xff",
            "expected.error": "PXL006\n",
            "notes.md": "notes\n",
        })
        deep = self.write_case("v1", "neg-deep-json", {
            "entry.pxl": "[" * 1100 + "]" * 1100,
            "expected.error": "PXL006\n",
            "notes.md": "notes\n",
        })
        self.assertEqual([], self.conformance._declared_asset_paths(bad_utf8))
        self.assertEqual([], self.conformance._declared_asset_paths(deep))
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", bad_utf8))
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", deep))

        def fake(binary, argv, workdir):
            return 3, "", "PXL006: rejected\n"

        self.conformance.run = fake
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out + err)
        self.assertIn("passed 2, skipped 0, failed 0", out)
        self.assertNotIn("Traceback", out + err)

    def test_extensionless_pxl_child_and_png_named_pxl_are_handled_by_kind(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest()
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("graph-extless", "graph", "entry.pxl,pixels,dependencies"),
            self.v1_row("single-png-pxl-name", "single", "entry.pxl,pixels"),
        ])
        entry = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
                 '"palette":["00000000"],"assets":{"blade":{"kind":"pxl","path":"parts/blade"}},'
                 '"layers":[]}')
        blade = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
                 '"palette":["00000000"],"assets":{"bad":{"kind":"png","path":"../members/bad.png"}},'
                 '"layers":[]}')
        deps = ("entry\tpxl\tentry.pxl\t" + "0" * 64 + "\n"
                + "dependency\tpng\tmembers/bad.png\t" + "1" * 64 + "\n"
                + "dependency\tpxl\tparts/blade\t" + "2" * 64 + "\n")
        graph = self.write_case("v1", "graph-extless", {
            "entry.pxl": entry,
            "parts/blade": blade,
            "members/bad.png": minimal_png(4, 4, rgba),
            "expected.pixels.sha256": digest + "\n",
            "expected.dependencies.tsv": deps,
            "notes.md": "notes\n",
        })
        self.assertTrue(self.conformance._declares_members_asset(graph))
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", graph))
        png_entry = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
                     '"palette":["00000000"],"assets":{"pic":{"kind":"png","path":"assets/pic.pxl"}},'
                     '"layers":[]}')
        png_case = self.write_case("v1", "single-png-pxl-name", {
            "entry.pxl": png_entry,
            "assets/pic.pxl": b"\x89PNG\r\n\x1a\n\xff\xfe\x00binary",
            "expected.pixels.sha256": digest + "\n",
            "notes.md": "notes\n",
        })
        self.assertEqual(["assets/pic.pxl"],
                         self.conformance._declared_asset_paths(png_case))
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", png_case))
        calls, _d, _p = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 2, skipped 0, failed 0", out)

    def test_params_path_is_not_an_asset_declaration(self):
        digest = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("single-params-path", "single", "entry.pxl,pixels"),
        ])
        entry = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
                 '"palette":["00000000"],"params":{"path":"manifest.tsv"},"layers":[]}')
        case = self.write_case("v1", "single-params-path", {
            "entry.pxl": entry,
            "manifest.tsv": "member\tinput\tencoding\tcolors\n",
            "expected.pixels.sha256": digest + "\n",
            "notes.md": "notes\n",
        })
        self.assertEqual([], self.conformance._declared_asset_paths(case))
        problems = self.conformance.indexed_shape_problems("v1", case)
        self.assertIn("form=single case must not carry batch manifest.tsv", problems)
        calls, _d, _p = self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/single-params-path: form=single case must not carry batch"
                      " manifest.tsv", out)
        self.assertEqual([], calls)

    # F4: explicit digest claims validate their own listed group.
    def test_explicit_digest_claim_validates_its_own_group(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        other_hex = "2" * 64
        shared = self.PXL.encode("utf-8")
        notes = ("## aggregate\n\n- " + self.q("manifest.tsv")
                 + " 行数 = 成员目录数 = **3**;\n"
                 "- " + self.q("members/alpha/expected.pxl") + " 与 "
                 + self.q("members/beta/expected.pxl") + " 必须逐字节相同;\n"
                 "- " + self.q("members/alpha/expected.pixels.sha256") + " 与 "
                 + self.q("members/gamma/expected.pixels.sha256") + " 也必须逐字节相同\n")
        batch = self.write_batch("batch-digest-group", notes, {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared, "digest": base_hex + "\n"},
            "gamma": {"pxl": shared, "digest": other_hex + "\n"},
        })
        problems = self.batch_problems(batch)
        self.assertTrue(any("expected.pixels.sha256 files are byte-identical but"
                            " alpha, gamma differ" in p for p in problems), problems)
        (batch / "members" / "gamma" / "expected.pixels.sha256").write_bytes(
            (base_hex + "\n").encode("utf-8"))
        self.assertEqual([], self.batch_problems(batch))
        ghost_notes = ("## aggregate\n\n- " + self.q("manifest.tsv")
                       + " 行数 = 成员目录数 = **3**;\n"
                       "- " + self.q("members/alpha/expected.pxl") + " 与 "
                       + self.q("members/beta/expected.pxl") + " 必须逐字节相同;\n"
                       "- " + self.q("members/alpha/expected.pixels.sha256") + " 与 "
                       + self.q("members/ghost/expected.pixels.sha256")
                       + " 也必须逐字节相同\n")
        (batch / "notes.md").write_bytes(ghost_notes.encode("utf-8"))
        problems = self.batch_problems(batch)
        self.assertTrue(any("ghost" in p and "does not list" in p for p in problems),
                        problems)
        # Two explicit digest groups are both validated, not just the first.
        two_notes = ("## aggregate\n\n- " + self.q("manifest.tsv")
                     + " 行数 = 成员目录数 = **3**;\n\n"
                     "- " + self.q("members/alpha/expected.pixels.sha256") + " 与 "
                     + self.q("members/beta/expected.pixels.sha256")
                     + " 也必须逐字节相同\n\n"
                     "- " + self.q("members/beta/expected.pixels.sha256") + " 与 "
                     + self.q("members/gamma/expected.pixels.sha256")
                     + " 也必须逐字节相同\n")
        (batch / "members" / "gamma" / "expected.pixels.sha256").write_bytes(
            (other_hex + "\n").encode("utf-8"))
        (batch / "notes.md").write_bytes(two_notes.encode("utf-8"))
        problems = self.batch_problems(batch)
        self.assertTrue(any("beta, gamma differ" in p for p in problems), problems)

    # F5: defect members are extraction-side, so PXL001-PXL004 cannot be expected.
    def test_batch_defect_member_render_side_code_fails_metadata(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        shared = self.PXL.encode("utf-8")
        notes = ("## aggregate\n\n- " + self.q("manifest.tsv")
                 + " 行数 = 成员目录数 = **2**;\n"
                 "- 正例成员数 = **1**, 缺陷成员数 = **1**\n")
        batch = self.write_batch("batch-defect-code", notes, {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "bad": {"defect": True, "error": "PXL001\n", "encoding": "-", "colors": "-"},
        })
        problems = self.batch_problems(batch)
        self.assertTrue(any("defect member bad expects only PXL005 or PXL006, not PXL001"
                            in p for p in problems), problems)
        self.assertIn("PXL001", self.conformance._batch_member_problem(
            batch / "members" / "bad", "no-probe"))
        self.install_compile_run(rgba=bytes(4 * 4 * 4))
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL base/batch-defect-code", out)
        self.assertIn("expects only PXL005 or PXL006, not PXL001", out)
        self.assertNotIn("metadata checks passed", out)

    # F6: fenced headings/counts are ignored; contradictory total and split counts fail.
    def test_aggregate_fences_and_contradictory_counts(self):
        fence = self.BT * 3
        self.assertEqual("", self.conformance._aggregate_section(
            fence + "\n## aggregate\n- " + self.q("manifest.tsv") + " 行数 = 2\n"
            + fence + "\n"))
        self.assertEqual("", self.conformance._aggregate_section(
            "~~~\n## aggregate\n~~~\n"))
        fenced_section = self.conformance._aggregate_section(
            "## aggregate\n\n" + fence + "\n## other\n## aggregate\n"
            "- " + self.q("manifest.tsv") + " 行数 = 99\n" + fence + "\n\n"
            "- " + self.q("manifest.tsv") + " 行数 = 成员目录数 = **2**\n")
        self.assertIn("行数 = 成员目录数 = **2**", fenced_section)
        self.assertEqual([2], self.conformance._member_count_declarations(fenced_section))
        self.assertEqual([3, 4], self.conformance._member_count_declarations(
            "## aggregate\n\n- 行数 = 成员目录数 = **3** = **4**;\n"))
        self.assertEqual([2], self.conformance._member_count_declarations(
            "## aggregate\n\n- 行数 = 成员目录数\n  = **2**;\n"))
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        shared = self.PXL.encode("utf-8")
        batch = self.write_batch("batch-fence", "## aggregate\n", {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared, "digest": base_hex + "\n"},
        })

        def problems_for(notes):
            (batch / "notes.md").write_bytes(notes.encode("utf-8"))
            return self.batch_problems(batch)

        self.assertEqual([], problems_for(
            fence + "\n## aggregate\n- " + self.q("manifest.tsv")
            + " 行数 = 成员目录数 = **99**\n" + fence + "\n\n"
            "## aggregate\n\n- " + self.q("manifest.tsv")
            + " 行数 = 成员目录数 = **2**\n"))
        problems = problems_for(
            "## aggregate\n\n- 行数 = 成员目录数 = **3** = **4**;\n")
        self.assertTrue(any("does not state member count 2" in p for p in problems),
                        problems)
        mixed = self.write_batch("batch-split17", "## aggregate\n", {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "bad": {"defect": True, "encoding": "-", "colors": "-"},
        })

        def mixed_problems(notes):
            (mixed / "notes.md").write_bytes(notes.encode("utf-8"))
            return self.batch_problems(mixed)

        self.assertEqual([], mixed_problems(
            "## aggregate\n\n- 行数 = 成员目录数 = **2**;\n"
            "- 正例成员数 = **1**, 缺陷成员数 = **1**\n"))
        problems = mixed_problems(
            "## aggregate\n\n- 行数 = 成员目录数 = **2**;\n"
            "- 正例成员数 = **2**, 缺陷成员数 = **1**\n")
        self.assertTrue(any("正例 count that disagrees with 1" in p for p in problems),
                        problems)
        problems = mixed_problems(
            "## aggregate\n\n- 行数 = 成员目录数 = **2**;\n"
            "- 正例成员数 = **1**, 缺陷成员数 = **2**\n")
        self.assertTrue(any("缺陷 count that disagrees with 1" in p for p in problems),
                        problems)

    # F7: the v1 index mandatory columns are enforced on every v1 indexed case.
    def test_v1_index_missing_mandatory_column_fails_every_case(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest()
        self.write_index("v1", "case\tform\texpected\tnotes", [
            "single-ok\tsingle\tentry.pxl,pixels\t-",
        ])
        case = self.write_case("v1", "single-ok", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest + "\n",
        })
        problems = self.conformance.indexed_shape_problems("v1", case)
        self.assertIn("v1 CASES.tsv is missing required column: defect", problems)
        calls, _d, _p = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/single-ok: v1 CASES.tsv is missing required column: defect",
                      out)
        self.assertEqual([], calls)
        # The base index is unaffected by the v1 schema.
        self.write_index("base", "case\tform", ["base-ok\tsingle"])
        base = self.write_case("base", "base-ok", {
            "expected.pxl": self.PXL,
            "input.png": minimal_png(4, 4, rgba),
            "expected.pixels.sha256": digest + "\n",
            "notes.md": "notes\n",
        })
        self.assertEqual([], self.conformance.indexed_shape_problems("base", base))

    # F8: bindings.json is validated on every v1 indexed case, pending non-bindings too.
    def test_pending_single_with_invalid_bindings_carrier_fails_shape(self):
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("pending-single-bind", "single", "-", "pending: wait"),
        ])
        case = self.write_case("v1", "pending-single-bind", {
            "entry.pxl": "{}",
            "notes.md": "pending: wait for carrier\n",
            "bindings.json": json.dumps({"targets": [{"name": "a", "bindings": None}]}),
        })
        problems = self.conformance.indexed_shape_problems("v1", case)
        self.assertTrue(any("pending bindings case is invalid" in p
                            and "must be an object" in p for p in problems), problems)
        self.assertEqual("pending", self.conformance.classify(case))
        calls, _d, _p = self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/pending-single-bind", out)
        self.assertNotIn("SKIP v1/pending-single-bind", out)
        self.assertEqual([], calls)

    def test_pending_single_with_valid_bindings_carrier_is_skipped(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest()
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("pending-single-ok", "single", "-", "pending: wait"),
            self.v1_row("zz-valid", "single", "entry.pxl,pixels"),
        ])
        pending = self.write_case("v1", "pending-single-ok", {
            "entry.pxl": "{}",
            "notes.md": "pending: wait for carrier\n",
            "bindings.json": json.dumps({"targets": [
                {"name": "a", "bindings": {"n": 1}}]}),
        })
        self.assertEqual([], self.conformance.indexed_shape_problems("v1", pending))
        self.write_case("v1", "zz-valid", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest + "\n",
        })
        calls, _d, _p = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 1, failed 0", out)
        self.assertIn("SKIP v1/pending-single-ok", out)

    # F12: the terminal LF is mandatory in a pixel digest.
    def test_digest_without_terminal_lf_is_rejected(self):
        hex64 = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        path = self.tmp / "digest-no-lf"
        path.write_bytes(hex64.encode("ascii"))
        with self.assertRaises(ValueError):
            self.conformance.read_digest(path)
        path.write_bytes((hex64 + "\n").encode("ascii"))
        self.assertEqual(hex64, self.conformance.read_digest(path))
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("single-no-lf", "single", "entry.pxl,pixels"),
        ])
        case = self.write_case("v1", "single-no-lf", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": hex64,
        })
        problems = self.conformance.indexed_shape_problems("v1", case)
        self.assertTrue(any("single LF" in p for p in problems), problems)


class RoundEighteenConformanceTest(unittest.TestCase):
    """Round-18 findings: base named-target bindings, v1 header without `case`, adjacent
    Markdown list items as independent aggregate declarations, chained split counts,
    deeply nested bindings.json, and over-long declared asset paths."""

    V1_HEADER = "case\tform\tdefect\texpected\tnotes\tcovers"
    SAMPLE = "sample:item/material_family/copper/chain_overlay.png"
    SAMPLE_REL = "item/material_family/copper/chain_overlay.png"
    PXL = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
           '"palette":["00000000"]}')
    PXL_ALT = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
               '"palette":["FF0000FF"]}')
    BT = chr(96)

    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round18" / str(os.getpid())
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        self.conformance.CONF = self.tmp

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def write_index(self, suite, header, rows):
        target = (self.tmp / "CASES.tsv" if suite == "base"
                  else self.tmp / "v1" / "CASES.tsv")
        target.write_text(header + "\n" + "".join(row + "\n" for row in rows),
                          encoding="utf-8")

    def write_case(self, suite, name, files):
        base = (self.tmp / "cases" if suite == "base"
                else self.tmp / "v1" / "cases") / name
        base.mkdir(parents=True, exist_ok=True)
        for fname, data in files.items():
            path = base / fname
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(data, bytes):
                path.write_bytes(data)
            else:
                path.write_bytes(data.encode("utf-8"))
        return base

    def v1_row(self, name, form, expected="-", notes="-", defect="-", covers="-"):
        return "\t".join([name, form, defect, expected, notes, covers])

    def q(self, text):
        return self.BT + text + self.BT

    def run_main(self, *extra):
        argv = sys.argv
        out, err = io.StringIO(), io.StringIO()
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work")] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = self.conformance.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def install_compile_run(self, width=4, height=4, rgba=None):
        rgba = bytes(width * height * 4) if rgba is None else rgba
        digest = hashlib.sha256(rgba).hexdigest()
        png = minimal_png(width, height, rgba)
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            if argv and argv[0] == "decode":
                return 0, str(width) + " " + str(height) + "\n" + digest + "\n", ""
            if argv and argv[0] == "compile":
                Path(argv[argv.index("-o") + 1]).write_bytes(png)
                if "--deps" in argv:
                    deps_src = Path(workdir) / "expected.dependencies.tsv"
                    if deps_src.is_file():
                        Path(argv[argv.index("--deps") + 1]).write_bytes(
                            deps_src.read_bytes())
                return 0, "", ""
            return 0, "", ""

        self.conformance.run = fake
        return calls, digest, png

    def write_batch(self, name, notes, members):
        lines = ["member\tinput\tencoding\tcolors"]
        for member, spec in members.items():
            lines.append(member + "\t" + self.SAMPLE + "\t"
                         + spec.get("encoding", "char") + "\t" + spec.get("colors", "1"))
        files = {"notes.md": notes, "manifest.tsv": "\n".join(lines) + "\n"}
        batch = self.write_case("base", name, files)
        rgba = bytes(4 * 4 * 4)
        for member, spec in members.items():
            directory = batch / "members" / member
            directory.mkdir(parents=True, exist_ok=True)
            if spec.get("defect"):
                (directory / "input.png").write_bytes(minimal_png(4, 4, rgba))
                (directory / "expected.error").write_bytes(
                    spec.get("error", "PXL006\n").encode("utf-8"))
            else:
                (directory / "expected.pxl").write_bytes(
                    spec.get("pxl", self.PXL.encode("utf-8")))
                (directory / "input.png").write_bytes(minimal_png(4, 4, rgba))
                digest = spec.get("digest", hashlib.sha256(rgba).hexdigest() + "\n")
                (directory / "expected.pixels.sha256").write_bytes(digest.encode("utf-8"))
            (directory / "notes.md").write_bytes(
                spec.get("notes", "- 来源:" + self.q(self.SAMPLE_REL) + "\n").encode("utf-8"))
        self.write_index("base", "case\tform", [name + "\tbatch"])
        return batch

    def batch_rows(self, batch):
        lines = (batch / "manifest.tsv").read_text(encoding="utf-8").splitlines()
        header = lines[0].split("\t")
        return [dict(zip(header, line.split("\t"))) for line in lines[1:] if line]

    def batch_problems(self, batch):
        rows = self.batch_rows(batch)
        return self.conformance._batch_metadata_problems(
            batch, rows, [row["member"] for row in rows])

    def test_base_single_named_targets_bypasses_default_digest(self):
        rgba = bytes(4 * 4 * 4)
        good = hashlib.sha256(rgba).hexdigest()
        self.write_index("base", "case\tform", ["named-single\tsingle"])
        case = self.write_case("base", "named-single", {
            "expected.pxl": self.PXL,
            "input.png": minimal_png(4, 4, rgba),
            "expected.pixels.sha256": "0" * 64 + "\n",
            "bindings.json": json.dumps({"targets": [
                {"name": "overlay", "bindings": {}}]}),
            "notes.md": "notes\n",
        })
        calls, _d, _p = self.install_compile_run(rgba=rgba)
        for digest in ("0" * 64 + "\n", good + "\n"):
            (case / "expected.pixels.sha256").write_bytes(digest.encode("ascii"))
            calls.clear()
            code, out, _err = self.run_main("--binary", "stub")
            self.assertEqual(1, code, out)
            self.assertIn("base positive case must not use named bindings targets;"
                          " expected.pixels.sha256 is the only oracle", out)
            self.assertEqual([], [args for args in calls if args and args[0] == "compile"],
                             "named targets must fail before any compile")
        (case / "expected.pixels.sha256").unlink()
        (self.tmp / "CASES.tsv").unlink()
        calls.clear()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("base positive case must not use named bindings targets", out)
        self.assertEqual([], [args for args in calls if args and args[0] == "compile"])

    def test_base_batch_positive_member_named_targets_fails_metadata(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        shared = self.PXL.encode("utf-8")
        notes = ("## aggregate\n\n- " + self.q("manifest.tsv")
                 + " 行数 = 成员目录数 = **2**;\n"
                 "- 正例成员数 = **2**, 缺陷成员数 = **0**\n")
        batch = self.write_batch("batch-named-member", notes, {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared, "digest": base_hex + "\n"},
        })
        self.assertEqual([], self.batch_problems(batch))
        alpha = batch / "members" / "alpha"
        (alpha / "bindings.json").write_text(
            '{"targets": [{"name": "overlay", "bindings": {}}]}', encoding="utf-8")
        problems = self.batch_problems(batch)
        self.assertTrue(any("positive member alpha must not use named bindings targets" in p
                            for p in problems), problems)
        self.assertIn("must not use named bindings targets",
                      self.conformance._batch_member_problem(alpha, "no-probe"))
        self.install_compile_run()
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("positive member alpha must not use named bindings targets", out)
        self.assertNotIn("metadata checks passed", out)

    def test_base_negative_with_named_bindings_targets_still_runs(self):
        self.write_case("base", "negative/neg-bound-targets", {
            "input.pxl": self.PXL,
            "expected.error": "PXL006\n",
            "notes.md": "notes\n",
            "bindings.json": json.dumps({"targets": [
                {"name": "one", "bindings": {"slot": 1}},
                {"name": "two", "bindings": {"slot": 2}}]}),
        })
        calls = []
        self.conformance.run = lambda binary, argv, workdir: (
            calls.append(list(argv)), (3, "", "PXL006: rejected\n"))[1]
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertEqual(4, len(calls), calls)
        self.assertEqual(2, sum(1 for args in calls if args and args[0] == "check"), calls)

    def test_v1_bindings_form_named_targets_still_validate_per_target(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest()
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("bound-v1", "bindings", "entry.pxl"),
        ])
        self.write_case("v1", "bound-v1", {
            "entry.pxl": self.PXL,
            "expected.one.pixels.sha256": digest + "\n",
            "expected.two.pixels.sha256": digest + "\n",
            "bindings.json": json.dumps({"targets": [
                {"name": "one", "bindings": {"slot": 1}},
                {"name": "two", "bindings": {"slot": 2}}]}),
            "notes.md": "notes\n",
        })
        calls, _d, _p = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertEqual(2, len(calls), calls)

    def test_v1_header_without_case_column_fails_every_case(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest()
        self.write_index("v1", "form\tdefect\texpected\tnotes", [
            "single\t-\tentry.pxl,pixels\t-",
        ])
        case = self.write_case("v1", "single-ok", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest + "\n",
        })
        problems = self.conformance.indexed_shape_problems("v1", case)
        self.assertIn("v1 CASES.tsv is missing required column: case", problems)
        calls, _d, _p = self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out)
        self.assertIn("FAIL v1/single-ok: v1 CASES.tsv is missing required column: case",
                      out)
        self.assertEqual([], calls)

    def test_v1_unindexed_corpus_without_cases_tsv_still_passes(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest()
        self.write_case("v1", "single-unindexed", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest + "\n",
        })
        self.install_compile_run(rgba=rgba)
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 1, skipped 0, failed 0", out)

    def test_adjacent_markdown_list_items_are_independent_declarations(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        shared = self.PXL.encode("utf-8")
        notes = ("## aggregate\n\n"
                 "- 行数 = 成员目录数 = **2**\n"
                 "- 正例成员数 = **2**\n"
                 "- 缺陷成员数 = **0**\n")
        batch = self.write_batch("batch-adjacent", notes, {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared, "digest": base_hex + "\n"},
        })
        self.assertEqual([2], self.conformance._member_count_declarations(notes))
        self.assertEqual([2], self.conformance._split_count_declarations(notes, "正例"))
        self.assertEqual([0], self.conformance._split_count_declarations(notes, "缺陷"))
        self.assertEqual([], self.batch_problems(batch))
        self.install_compile_run(rgba=bytes(4 * 4 * 4))
        code, out, _err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out)
        self.assertIn("passed 2, skipped 0, failed 0", out)
        self.assertIn("metadata checks passed 1", out)
        wrapped = ("## aggregate\n\n"
                   "- 行数 = 成员目录数\n  = **2**\n"
                   "- 正例成员数 = **2**\n"
                   "- 缺陷成员数 = **0**\n")
        (batch / "notes.md").write_bytes(wrapped.encode("utf-8"))
        self.assertEqual([], self.batch_problems(batch))
        four = self.write_batch("batch-two-groups", (
            "## aggregate\n\n"
            "- 行数 = 成员目录数 = **4**\n"
            "- 正例成员数 = **4**\n"
            "- 缺陷成员数 = **0**\n"
            "- " + self.q("members/alpha/expected.pxl") + " 与 "
            + self.q("members/beta/expected.pxl") + " 必须逐字节相同\n"
            "- " + self.q("members/gamma/expected.pxl") + " 与 "
            + self.q("members/delta/expected.pxl") + " 必须逐字节相同\n"), {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared, "digest": base_hex + "\n"},
            "gamma": {"pxl": self.PXL_ALT.encode("utf-8"), "digest": base_hex + "\n"},
            "delta": {"pxl": self.PXL_ALT.encode("utf-8"), "digest": base_hex + "\n"},
        })
        self.assertEqual([], self.batch_problems(four))
        contradiction = ("## aggregate\n\n"
                         "- 行数 = 成员目录数 = **4** = **5**\n"
                         "- 正例成员数 = **4**\n"
                         "- 缺陷成员数 = **0**\n")
        (four / "notes.md").write_bytes(contradiction.encode("utf-8"))
        problems = self.batch_problems(four)
        self.assertTrue(any("does not state member count 4" in p for p in problems),
                        problems)

    def test_chained_split_counts_collect_every_attached_number(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        shared = self.PXL.encode("utf-8")
        batch = self.write_batch("batch-split-chain", "## aggregate\n", {
            "alpha": {"pxl": shared, "digest": base_hex + "\n"},
            "beta": {"pxl": shared, "digest": base_hex + "\n"},
        })

        def problems_for(notes):
            (batch / "notes.md").write_bytes(notes.encode("utf-8"))
            return self.batch_problems(batch)

        chained = ("## aggregate\n\n"
                   "- 行数 = 成员目录数 = **2**;\n"
                   "- 正例成员数 = **2** = **3**, 缺陷成员数 = **0**\n")
        declared = self.conformance._split_count_declarations(chained, "正例")
        self.assertIn(2, declared)
        self.assertIn(3, declared)
        problems = problems_for(chained)
        self.assertTrue(any("正例 count that disagrees with 2" in p for p in problems),
                        problems)
        problems = problems_for(
            "## aggregate\n\n"
            "- 行数 = 成员目录数 = **2**;\n"
            "- 正例成员数 = **2**, 缺陷成员数 = **0** = **1**\n")
        self.assertTrue(any("缺陷 count that disagrees with 0" in p for p in problems),
                        problems)
        self.assertEqual([], problems_for(
            "## aggregate\n\n"
            "- 行数 = 成员目录数 = **2**;\n"
            "- 正例成员数 = **2**, 缺陷成员数 = **0**\n"))
        self.assertEqual([], problems_for(
            "## aggregate\n\n"
            "- 行数 = 成员目录数 = **2**;\n"
            "- 正例成员数 = **2** = **2**, 缺陷成员数 = **0** = **0**\n"))
        real_style = ("## aggregate\n\n"
                      "2. 往返正例成员 **245** 个,已知缺陷成员 **10** 个,**245 + 10 = 255**;\n"
                      "3. 每个成员按 §13.2a(正例)或 §13.2c(缺陷成员)各自通过。\n")
        self.assertEqual([245],
                         self.conformance._split_count_declarations(real_style, "正例"))
        self.assertEqual([10],
                         self.conformance._split_count_declarations(real_style, "缺陷"))

    def test_deeply_nested_bindings_json_fails_per_case_without_traceback(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest()
        deep = "[" * 10000 + "]" * 10000
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("a-pending-deep", "single", "-", "pending: wait"),
            self.v1_row("zz-valid", "single", "entry.pxl,pixels"),
        ])
        pending = self.write_case("v1", "a-pending-deep", {
            "entry.pxl": "{}",
            "notes.md": "pending: wait\n",
            "bindings.json": deep,
        })
        with self.assertRaises(ValueError) as raised:
            self.conformance.targets_of(pending)
        self.assertIn("bindings.json nesting too deep", str(raised.exception))
        self.write_case("v1", "zz-valid", {
            "entry.pxl": self.PXL,
            "expected.pixels.sha256": digest + "\n",
            "notes.md": "notes\n",
        })
        calls, _d, _p = self.install_compile_run(rgba=rgba)
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out + err)
        self.assertIn("bindings.json nesting too deep", out)
        self.assertIn("FAIL v1/a-pending-deep", out)
        self.assertNotIn("Traceback", out + err)
        self.assertEqual(1, len(calls), calls)
        self.assertIn("zz-valid", " ".join(calls[0]))

        determinism = load("determinism")
        determinism.corpus.CONF = self.tmp
        det_calls = []

        def det_fake(binary, args, cwd, extra_env=None):
            det_calls.append(list(args))
            Path(args[args.index("-o") + 1]).write_bytes(minimal_png(4, 4, rgba))
            return 0, b"", b""

        determinism.run = det_fake
        argv = sys.argv
        det_out = io.StringIO()
        try:
            sys.argv = ["determinism.py", "--binary", "stub",
                        "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "detwork")]
            with contextlib.redirect_stdout(det_out), contextlib.redirect_stderr(io.StringIO()):
                det_code = determinism.main()
        finally:
            sys.argv = argv
        self.assertEqual(1, det_code, det_out.getvalue())
        self.assertIn("invalid bindings", det_out.getvalue())
        self.assertIn("bindings.json nesting too deep", det_out.getvalue())
        self.assertIn("targets 1, skipped 0, nondeterministic 1", det_out.getvalue())
        self.assertNotIn("Traceback", det_out.getvalue())

        differential = load("differential")
        differential.corpus.CONF = self.tmp
        diff_calls = []

        def diff_fake(command, args, cwd):
            diff_calls.append(list(args))
            return 0, b"same", b""

        differential.run = diff_fake
        argv = sys.argv
        diff_out = io.StringIO()
        try:
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java",
                        "--conformance-dir", str(self.tmp)]
            with contextlib.redirect_stdout(diff_out):
                diff_code = differential.main()
        finally:
            sys.argv = argv
        self.assertEqual(1, diff_code, diff_out.getvalue())
        self.assertIn("MISMATCH v1/a-pending-deep", diff_out.getvalue())
        self.assertIn("invalid bindings", diff_out.getvalue())
        self.assertIn("compared 1, mismatches 1", diff_out.getvalue())
        self.assertEqual(2, len(diff_calls), diff_calls)
        self.assertIn("entry.pxl", diff_calls[0])

    def test_overlong_declared_asset_path_is_treated_as_not_a_file(self):
        long_name = "a" * 300 + ".png"
        case = self.write_case("v1", "neg-long-asset", {
            "entry.pxl": json.dumps({"assets": {"a": {"kind": "png", "path": long_name}}}),
            "expected.error": "PXL006\n",
            "notes.md": "notes\n",
        })
        self.assertIsNone(self.conformance._case_asset_file(case, long_name))
        self.assertEqual([long_name], self.conformance._declared_asset_paths(case))
        from unittest import mock
        with mock.patch.object(Path, "is_file", side_effect=OSError(36, "File name too long")):
            self.assertIsNone(self.conformance._case_asset_file(case, "entry.pxl"))


class RoundNineteenConformanceTest(unittest.TestCase):
    """Round-19 findings: suite-wide v1 index validation, claim-local digest inheritance,
    malformed trailing count connectors, deep expected.pxl JSON, and explicit source provenance."""

    V1_HEADER = "case\tform\tdefect\texpected\tnotes\tcovers"
    SAMPLE = "sample:item/material_family/copper/chain_overlay.png"
    SAMPLE_REL = "item/material_family/copper/chain_overlay.png"
    PXL = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
           '"palette":["00000000"]}')
    PXL_ALT = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
               '"palette":["FF0000FF"]}')
    BT = chr(96)

    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round19" / str(os.getpid())
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        self.conformance.CONF = self.tmp

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def write_index(self, suite, header, rows):
        target = (self.tmp / "CASES.tsv" if suite == "base"
                  else self.tmp / "v1" / "CASES.tsv")
        target.write_text(header + "\n" + "".join(row + "\n" for row in rows),
                          encoding="utf-8")

    def write_case(self, suite, name, files):
        base = (self.tmp / "cases" if suite == "base"
                else self.tmp / "v1" / "cases") / name
        base.mkdir(parents=True, exist_ok=True)
        for fname, data in files.items():
            path = base / fname
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(data, bytes):
                path.write_bytes(data)
            else:
                path.write_bytes(data.encode("utf-8"))
        return base

    def v1_row(self, name, form, expected="-", notes="-", defect="-", covers="-"):
        return "\t".join([name, form, defect, expected, notes, covers])

    def q(self, text):
        return self.BT + text + self.BT

    def run_main(self, *extra):
        argv = sys.argv
        out, err = io.StringIO(), io.StringIO()
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work")] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = self.conformance.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def run_determinism(self, *extra):
        determinism = load("determinism")
        old_conf = determinism.corpus.CONF
        old_run = determinism.run
        out, err = io.StringIO(), io.StringIO()
        argv = sys.argv
        png = minimal_png(4, 4, bytes(4 * 4 * 4))

        def fake(binary, args, cwd, extra_env=None):
            if args and args[0] == "compile":
                Path(args[args.index("-o") + 1]).write_bytes(png)
            return 0, b"", b""

        try:
            determinism.corpus.CONF = self.tmp
            determinism.run = fake
            sys.argv = ["determinism.py", "--binary", "stub",
                        "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "detwork")] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = determinism.main()
        finally:
            sys.argv = argv
            determinism.corpus.CONF = old_conf
            determinism.run = old_run
        return code, out.getvalue(), err.getvalue()

    def run_differential(self, *extra):
        differential = load("differential")
        old_conf = differential.corpus.CONF
        old_run = differential.run
        calls = []
        out, err = io.StringIO(), io.StringIO()
        argv = sys.argv

        def fake(command, args, cwd):
            calls.append(list(args))
            return 0, b"", b""

        try:
            differential.corpus.CONF = self.tmp
            differential.run = fake
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java",
                        "--conformance-dir", str(self.tmp)] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = differential.main()
        finally:
            sys.argv = argv
            differential.corpus.CONF = old_conf
            differential.run = old_run
        return code, out.getvalue(), err.getvalue(), calls

    def install_compile_run(self, rgba_by_dir=None):
        default = bytes(4 * 4 * 4)
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            name = Path(workdir).name
            rgba = (rgba_by_dir or {}).get(name, default)
            digest = hashlib.sha256(rgba).hexdigest()
            if argv and argv[0] == "decode":
                return 0, "4 4\n" + digest + "\n", ""
            if argv and argv[0] == "compile":
                Path(argv[argv.index("-o") + 1]).write_bytes(minimal_png(4, 4, rgba))
                if "--deps" in argv:
                    deps_src = Path(workdir) / "expected.dependencies.tsv"
                    if deps_src.is_file():
                        Path(argv[argv.index("--deps") + 1]).write_bytes(
                            deps_src.read_bytes())
                return 0, "", ""
            return 0, "", ""

        self.conformance.run = fake
        return calls

    def write_batch(self, name, notes, members):
        lines = ["member\tinput\tencoding\tcolors"]
        for member, spec in members.items():
            lines.append(member + "\t" + self.SAMPLE + "\t"
                         + spec.get("encoding", "char") + "\t" + spec.get("colors", "1"))
        files = {"notes.md": notes, "manifest.tsv": "\n".join(lines) + "\n"}
        batch = self.write_case("base", name, files)
        default_rgba = bytes(4 * 4 * 4)
        for member, spec in members.items():
            directory = batch / "members" / member
            directory.mkdir(parents=True, exist_ok=True)
            rgba = spec.get("rgba", default_rgba)
            if spec.get("defect"):
                (directory / "input.png").write_bytes(minimal_png(4, 4, rgba))
                (directory / "expected.error").write_bytes(
                    spec.get("error", "PXL006\n").encode("utf-8"))
            else:
                pxl = spec.get("pxl", self.PXL)
                (directory / "expected.pxl").write_bytes(
                    pxl.encode("utf-8") if isinstance(pxl, str) else pxl)
                (directory / "input.png").write_bytes(minimal_png(4, 4, rgba))
                digest = spec.get("digest", hashlib.sha256(rgba).hexdigest() + "\n")
                (directory / "expected.pixels.sha256").write_bytes(digest.encode("utf-8"))
            (directory / "notes.md").write_bytes(
                spec.get("notes", "- 来源:" + self.q(self.SAMPLE_REL) + "\n").encode("utf-8"))
        self.write_index("base", "case\tform", [name + "\tbatch"])
        return batch

    def batch_rows(self, batch):
        lines = (batch / "manifest.tsv").read_text(encoding="utf-8").splitlines()
        header = lines[0].split("\t")
        return [dict(zip(header, line.split("\t"))) for line in lines[1:] if line]

    def batch_problems(self, batch):
        rows = self.batch_rows(batch)
        return self.conformance._batch_metadata_problems(
            batch, rows, [row["member"] for row in rows])

    # R19-3: v1 index validation independent of discovered case directories.
    def test_v1_missing_case_header_with_empty_cases_dir_fails_all_runners(self):
        (self.tmp / "v1" / "CASES.tsv").write_text(
            "form\tdefect\texpected\tnotes\n"
            "single\t-\tentry.pxl,pixels\t-\n", encoding="utf-8")
        self.assertEqual(["v1 CASES.tsv is missing required column: case"],
                         self.conformance.index_global_problems("v1"))
        self.assertEqual([], self.conformance.index_global_problems("base"))
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out + err)
        self.assertIn("FAIL v1/CASES.tsv: v1 CASES.tsv is missing required column: case", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertNotIn("Traceback", out + err)
        # --only must not filter the suite-level index problem away.
        code, out, err = self.run_main("--binary", "stub", "--only", "does-not-exist")
        self.assertEqual(1, code, out + err)
        self.assertIn("FAIL v1/CASES.tsv: v1 CASES.tsv is missing required column: case", out)
        self.assertNotIn("Traceback", out + err)

        det_code, det_out, det_err = self.run_determinism()
        self.assertEqual(1, det_code, det_out + det_err)
        self.assertIn("targets 0, skipped 0, nondeterministic 1", det_out)
        self.assertIn("v1/CASES.tsv", det_out)
        self.assertIn("missing required column: case", det_out)
        self.assertNotIn("Traceback", det_out + det_err)

        diff_code, diff_out, diff_err, calls = self.run_differential()
        self.assertEqual(1, diff_code, diff_out + diff_err)
        self.assertIn("MISMATCH v1/CASES.tsv", diff_out)
        self.assertIn("missing required column: case", diff_out)
        self.assertIn("compared 0, mismatches 1", diff_out)
        self.assertEqual([], calls)
        self.assertNotIn("Traceback", diff_out + diff_err)

    def test_v1_empty_and_header_only_index_fail_with_summary(self):
        index = self.tmp / "v1" / "CASES.tsv"
        index.write_text("", encoding="utf-8")
        self.assertEqual(["v1 CASES.tsv is empty"],
                         self.conformance.index_global_problems("v1"))
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out + err)
        self.assertIn("FAIL v1/CASES.tsv: v1 CASES.tsv is empty", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertNotIn("Traceback", out + err)
        index.write_text("case\tform\tdefect\texpected\tnotes\n", encoding="utf-8")
        self.assertEqual(["v1 CASES.tsv has no data rows"],
                         self.conformance.index_global_problems("v1"))
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out + err)
        self.assertIn("FAIL v1/CASES.tsv: v1 CASES.tsv has no data rows", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertNotIn("Traceback", out + err)

    def test_v1_truncated_data_row_without_case_cell_fails_but_valid_cases_run(self):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        index = self.tmp / "v1" / "CASES.tsv"
        # A row with fewer cells than the case column index has no case cell.
        index.write_text("form\tcase\tdefect\texpected\tnotes\n"
                         "single\tgood\t-\tentry.pxl,pixels\t-\n"
                         "single\n", encoding="utf-8")
        self.assertEqual(["v1 CASES.tsv line 3 has no case cell"],
                         self.conformance.index_global_problems("v1"))
        self.write_case("v1", "good", {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest,
        })
        calls = self.install_compile_run(rgba_by_dir={"good": rgba})
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out + err)
        self.assertIn("FAIL v1/CASES.tsv: v1 CASES.tsv line 3 has no case cell", out)
        self.assertIn("passed 1, skipped 0, failed 1", out)
        self.assertNotIn("Traceback", out + err)
        self.assertEqual(1, len(calls), calls)
        # An empty case cell is also missing its case cell.
        index.write_text("case\tform\tdefect\texpected\tnotes\n"
                         "\tsingle\t-\tentry.pxl,pixels\t-\n", encoding="utf-8")
        self.assertEqual(["v1 CASES.tsv line 2 has no case cell"],
                         self.conformance.index_global_problems("v1"))
        # A completely absent v1 index stays allowed for unindexed corpora.
        index.unlink()
        self.assertEqual([], self.conformance.index_global_problems("v1"))
        calls = self.install_compile_run(rgba_by_dir={"good": rgba})
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out + err)
        self.assertIn("passed 1, skipped 0, failed 0", out)
        self.assertEqual(1, len(calls), calls)

    # R19-4: digest inheritance is the last PXL group, not the union of all groups.
    def test_digest_inheritance_is_claim_local_between_independent_pairs(self):
        rgba1 = bytes(4 * 4 * 4)
        rgba2 = bytes([7]) * (4 * 4 * 4)
        notes = ("## aggregate\n\n"
                 "- 行数 = 成员目录数 = **4**\n"
                 "- 正例成员数 = **4**\n"
                 "- 缺陷成员数 = **0**\n"
                 "- " + self.q("members/alpha/expected.pxl") + " 与 "
                 + self.q("members/beta/expected.pxl") + " 必须逐字节相同\n"
                 "- 上述两份 " + self.q("expected.pixels.sha256") + " 也必须逐字节相同\n"
                 "- " + self.q("members/gamma/expected.pxl") + " 与 "
                 + self.q("members/delta/expected.pxl") + " 必须逐字节相同\n"
                 "- 上述两份 " + self.q("expected.pixels.sha256") + " 也必须逐字节相同\n")
        batch = self.write_batch("batch-two-pairs", notes, {
            "alpha": {"pxl": self.PXL, "rgba": rgba1},
            "beta": {"pxl": self.PXL, "rgba": rgba1},
            "gamma": {"pxl": self.PXL_ALT, "rgba": rgba2},
            "delta": {"pxl": self.PXL_ALT, "rgba": rgba2},
        })
        self.assertEqual([], self.batch_problems(batch))
        self.install_compile_run(rgba_by_dir={"gamma": rgba2, "delta": rgba2})
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out + err)
        self.assertIn("metadata checks passed 1", out)
        self.assertIn("passed 4, skipped 0, failed 0", out)

    def test_same_line_and_explicit_digest_claims_are_validated(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        other_hex = "2" * 64
        notes = ("## aggregate\n\n"
                 "- 行数 = 成员目录数 = **2**\n"
                 "- 正例成员数 = **2**\n"
                 "- 缺陷成员数 = **0**\n"
                 "- " + self.q("members/alpha/expected.pxl") + " 与 "
                 + self.q("members/beta/expected.pxl") + " 必须逐字节相同，两份 "
                 + self.q("expected.pixels.sha256") + " 也必须逐字节相同\n")
        batch = self.write_batch("batch-same-line", notes, {
            "alpha": {"pxl": self.PXL, "digest": base_hex + "\n"},
            "beta": {"pxl": self.PXL, "digest": base_hex + "\n"},
        })
        self.assertEqual([], self.batch_problems(batch))
        # The same-line digest claim inherits this line's PXL group and catches a mismatch.
        (batch / "members" / "beta" / "expected.pixels.sha256").write_bytes(
            (other_hex + "\n").encode("utf-8"))
        problems = self.batch_problems(batch)
        self.assertTrue(any("alpha, beta differ" in p for p in problems), problems)
        (batch / "members" / "beta" / "expected.pixels.sha256").write_bytes(
            (base_hex + "\n").encode("utf-8"))
        # A single explicit digest name must be validated, never dropped for the PXL group.
        ghost_single = ("## aggregate\n\n"
                        "- 行数 = 成员目录数 = **2**\n"
                        "- 正例成员数 = **2**\n"
                        "- 缺陷成员数 = **0**\n"
                        "- " + self.q("members/alpha/expected.pxl") + " 与 "
                        + self.q("members/beta/expected.pxl") + " 必须逐字节相同\n"
                        "- " + self.q("members/ghost/expected.pixels.sha256")
                        + " 也必须逐字节相同\n")
        (batch / "notes.md").write_bytes(ghost_single.encode("utf-8"))
        problems = self.batch_problems(batch)
        self.assertTrue(any("ghost" in p and "does not list" in p for p in problems),
                        problems)
        self.assertFalse(any("lists no group" in p for p in problems), problems)
        # A two-name explicit group with a ghost member is also rejected.
        ghost_pair = ghost_single.replace(
            self.q("members/ghost/expected.pixels.sha256"),
            self.q("members/alpha/expected.pixels.sha256") + " 与 "
            + self.q("members/ghost/expected.pixels.sha256"))
        (batch / "notes.md").write_bytes(ghost_pair.encode("utf-8"))
        problems = self.batch_problems(batch)
        self.assertTrue(any("ghost" in p and "does not list" in p for p in problems),
                        problems)
        self.assertFalse(any("lists no group" in p for p in problems), problems)

    def test_wrong_explicit_digest_group_fails(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        other_hex = "3" * 64
        notes = ("## aggregate\n\n"
                 "- 行数 = 成员目录数 = **3**\n"
                 "- 正例成员数 = **3**\n"
                 "- 缺陷成员数 = **0**\n"
                 "- " + self.q("members/alpha/expected.pxl") + " 与 "
                 + self.q("members/beta/expected.pxl") + " 必须逐字节相同\n"
                 "- " + self.q("members/alpha/expected.pixels.sha256") + " 与 "
                 + self.q("members/gamma/expected.pixels.sha256")
                 + " 也必须逐字节相同\n")
        batch = self.write_batch("batch-wrong-digest-group", notes, {
            "alpha": {"pxl": self.PXL, "digest": base_hex + "\n"},
            "beta": {"pxl": self.PXL, "digest": base_hex + "\n"},
            "gamma": {"pxl": self.PXL, "digest": other_hex + "\n"},
        })
        problems = self.batch_problems(batch)
        self.assertTrue(any("expected.pixels.sha256 files are byte-identical but"
                            " alpha, gamma differ" in p for p in problems), problems)

    def test_real_style_two_member_dedupe_with_numbered_lines_passes(self):
        notes = ("## aggregate\n\n"
                 "**去重组**(§13.7):\n\n"
                 "1. " + self.q("members/copper-chain-overlay/expected.pxl") + " 与 "
                 + self.q("members/wood-chain-overlay/expected.pxl")
                 + " 必须**逐字节相同**(不是「看起来一样」);\n"
                 "2. 两份 " + self.q("expected.pixels.sha256") + " 也必须逐字节相同;\n"
                 "3. " + self.q("manifest.tsv") + " 行数 = 成员目录数 = **2**。\n")
        batch = self.write_batch("batch-real-dedupe", notes, {
            "copper-chain-overlay": {"pxl": self.PXL},
            "wood-chain-overlay": {"pxl": self.PXL},
        })
        self.assertEqual([], self.batch_problems(batch))

    # R19-5: trailing connector after a chained count is malformed.
    def test_chained_count_trailing_connector_is_malformed(self):
        section = "## aggregate\n\n- 缺陷成员数 = **0** =\n"
        self.assertIn(None, self.conformance._split_count_declarations(section, "缺陷"))
        self.assertFalse(self.conformance._states_split_count(section, "缺陷", 0))
        section = "## aggregate\n\n- 正例成员数 = **0** = = **1**\n"
        self.assertIn(None, self.conformance._split_count_declarations(section, "正例"))
        self.assertFalse(self.conformance._states_split_count(section, "正例", 0))
        batch = self.write_batch("batch-bad-connector", "## aggregate\n", {
            "alpha": {"pxl": self.PXL},
            "beta": {"pxl": self.PXL},
        })

        def problems_for(notes):
            (batch / "notes.md").write_bytes(notes.encode("utf-8"))
            return self.batch_problems(batch)

        problems = problems_for("## aggregate\n\n"
                                "- 行数 = 成员目录数 = **2**\n"
                                "- 正例成员数 = **2**\n"
                                "- 缺陷成员数 = **0** =\n")
        self.assertTrue(any("缺陷 count that disagrees with 0" in p for p in problems),
                        problems)
        problems = problems_for("## aggregate\n\n"
                                "- 行数 = 成员目录数 = **2**\n"
                                "- 正例成员数 = **2** = = **2**\n"
                                "- 缺陷成员数 = **0**\n")
        self.assertTrue(any("正例 count that disagrees with 2" in p for p in problems),
                        problems)
        self.assertEqual([], problems_for(
            "## aggregate\n\n"
            "- 行数 = 成员目录数 = **2**\n"
            "- 正例成员数 = **2** = **2**\n"
            "- 缺陷成员数 = **0** = **0**\n"))
        self.assertEqual([], problems_for(
            "## aggregate\n\n"
            "- 行数 = 成员目录数 = **2**\n"
            "- 正例成员数 = **2**\n  = **2**\n"
            "- 缺陷成员数 = **0**\n  = **0**\n"))
        valid = ("## aggregate\n\n"
                 "- 行数 = 成员目录数 = **2**\n"
                 "- 正例成员数 = **2** = **2**\n"
                 "- 缺陷成员数 = **0** = **0**\n")
        self.assertEqual([2, 2], self.conformance._split_count_declarations(valid, "正例"))
        self.assertEqual([0, 0], self.conformance._split_count_declarations(valid, "缺陷"))

    # R19-6: deeply nested expected.pxl in a batch member must fail cleanly.
    def test_deep_expected_pxl_member_fails_without_traceback(self):
        deep = "[" * 10000 + "]" * 10000
        notes = ("## aggregate\n\n"
                 "- 行数 = 成员目录数 = **2**\n"
                 "- 正例成员数 = **2**\n"
                 "- 缺陷成员数 = **0**\n")
        batch = self.write_batch("batch-deep-pxl", notes, {
            "deep": {"pxl": deep},
            "good": {"pxl": self.PXL},
        })
        problems = self.batch_problems(batch)
        self.assertIn("positive member deep expected.pxl is not valid JSON: nesting too deep",
                      problems)
        self.assertFalse(any("good" in p for p in problems), problems)
        calls = self.install_compile_run()
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out + err)
        self.assertIn("positive member deep expected.pxl is not valid JSON: nesting too deep",
                      out)
        self.assertIn("FAIL base/batch-deep-pxl", out)
        self.assertIn("FAIL base/deep", out)
        self.assertIn("passed 1, skipped 0, failed 2", out)
        self.assertTrue(any(
            argv and argv[0] == "compile"
            and argv[argv.index("--asset-root") + 1]
            == str(batch / "members" / "good") for argv in calls), calls)
        self.assertNotIn("Traceback", out + err)
        det_code, det_out, det_err = self.run_determinism()
        self.assertEqual(0, det_code, det_out + det_err)
        self.assertNotIn("Traceback", det_out + det_err)
        self.assertIn("targets 2, skipped 1, nondeterministic 0", det_out)
        diff_code, diff_out, diff_err, diff_calls = self.run_differential()
        self.assertEqual(0, diff_code, diff_out + diff_err)
        self.assertIn("compared 2, mismatches 0", diff_out)
        self.assertNotIn("Traceback", diff_out + diff_err)
        self.assertEqual(4, len(diff_calls), diff_calls)

    # R19-8: explicit 来源 declaration must name the manifest's relative source.
    def test_provenance_explicit_source_declaration_must_match(self):
        other = "item/material_family/wood/chain_overlay.png"
        notes = ("## aggregate\n\n"
                 "- 行数 = 成员目录数 = **2**\n"
                 "- 正例成员数 = **2**\n"
                 "- 缺陷成员数 = **0**\n")
        wrong = ("- 来源:" + self.q(other) + "\n"
                 "- 另见 " + self.q(self.SAMPLE_REL) + "\n")
        batch = self.write_batch("batch-prov19", notes, {
            "alpha": {"pxl": self.PXL, "notes": wrong},
            "beta": {"pxl": self.PXL},
        })
        problems = self.batch_problems(batch)
        self.assertIn("member alpha notes.md declares source `" + other
                      + "` but manifest.tsv input is `" + self.SAMPLE_REL + "`", problems)
        self.assertFalse(any("beta" in p and "declares" in p for p in problems), problems)
        self.install_compile_run()
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out + err)
        self.assertIn("member alpha notes.md declares source", out)
        self.assertNotIn("metadata checks passed", out)
        self.assertNotIn("Traceback", out + err)
        # A correct declaration with a full-width colon and spaces passes.
        (batch / "members" / "alpha" / "notes.md").write_text(
            "- 来源： " + self.q(self.SAMPLE_REL)
            + "(逐字节副本;见 `samples/MANIFEST.tsv`)\n", encoding="utf-8")
        self.assertEqual([], self.batch_problems(batch))
        # Every explicit declaration must agree: a second contradictory one still fails.
        (batch / "members" / "alpha" / "notes.md").write_text(
            "- 来源:" + self.q(self.SAMPLE_REL) + "\n"
            "- 来源:" + self.q(other) + "\n", encoding="utf-8")
        problems = self.batch_problems(batch)
        self.assertIn("member alpha notes.md declares source `" + other
                      + "` but manifest.tsv input is `" + self.SAMPLE_REL + "`", problems)
        # Without any explicit 来源 declaration, the backticked expected path still works.
        (batch / "members" / "alpha" / "notes.md").write_text(
            "- 见 " + self.q(self.SAMPLE_REL) + "\n", encoding="utf-8")
        self.assertEqual([], self.batch_problems(batch))
        (batch / "members" / "alpha" / "notes.md").write_text(
            "- 见 `samples/MANIFEST.tsv`\n", encoding="utf-8")
        problems = self.batch_problems(batch)
        self.assertIn("member alpha notes.md must declare source `" + self.SAMPLE_REL + "`",
                      problems)

class RoundTwentyConformanceTest(unittest.TestCase):
    """Round-20 findings: canonical index paths, per-claim dedupe units, malformed UTF-8
    indexes, total-count trailing connectors, and explicit provenance declarations."""

    V1_HEADER = "case\tform\tdefect\texpected\tnotes\tcovers"
    SAMPLE = "sample:item/material_family/copper/chain_overlay.png"
    SAMPLE_REL = "item/material_family/copper/chain_overlay.png"
    PXL = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
           '"palette":["00000000"]}')
    PXL_ALT = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
               '"palette":["FF0000FF"]}')
    BT = chr(96)

    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round20" / str(os.getpid())
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        self.conformance.CONF = self.tmp

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def write_index(self, suite, header, rows):
        target = (self.tmp / "CASES.tsv" if suite == "base"
                  else self.tmp / "v1" / "CASES.tsv")
        target.write_text(header + "\n" + "".join(row + "\n" for row in rows),
                          encoding="utf-8")

    def write_case(self, suite, name, files):
        base = (self.tmp / "cases" if suite == "base"
                else self.tmp / "v1" / "cases") / name
        base.mkdir(parents=True, exist_ok=True)
        for fname, data in files.items():
            path = base / fname
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(data, bytes):
                path.write_bytes(data)
            else:
                path.write_bytes(data.encode("utf-8"))
        return base

    def v1_row(self, name, form, expected="-", notes="-", defect="-", covers="-"):
        return "\t".join([name, form, defect, expected, notes, covers])

    def q(self, text):
        return self.BT + text + self.BT

    def run_main(self, *extra):
        argv = sys.argv
        out, err = io.StringIO(), io.StringIO()
        try:
            sys.argv = ["conformance.py", "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "work")] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = self.conformance.main()
        finally:
            sys.argv = argv
        return code, out.getvalue(), err.getvalue()

    def run_determinism(self, *extra):
        determinism = load("determinism")
        old_conf = determinism.corpus.CONF
        old_run = determinism.run
        out, err = io.StringIO(), io.StringIO()
        argv = sys.argv
        png = minimal_png(4, 4, bytes(4 * 4 * 4))

        def fake(binary, args, cwd, extra_env=None):
            if args and args[0] == "compile":
                Path(args[args.index("-o") + 1]).write_bytes(png)
            return 0, b"", b""

        try:
            determinism.corpus.CONF = self.tmp
            determinism.run = fake
            sys.argv = ["determinism.py", "--binary", "stub",
                        "--conformance-dir", str(self.tmp),
                        "--work-dir", str(self.tmp / "detwork")] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = determinism.main()
        finally:
            sys.argv = argv
            determinism.corpus.CONF = old_conf
            determinism.run = old_run
        return code, out.getvalue(), err.getvalue()

    def run_differential(self, *extra):
        differential = load("differential")
        old_conf = differential.corpus.CONF
        old_run = differential.run
        calls = []
        out, err = io.StringIO(), io.StringIO()
        argv = sys.argv

        def fake(command, args, cwd):
            calls.append(list(args))
            return 0, b"", b""

        try:
            differential.corpus.CONF = self.tmp
            differential.run = fake
            sys.argv = ["differential.py", "--cpp", "fake-cpp", "--java", "fake-java",
                        "--conformance-dir", str(self.tmp)] + list(extra)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = differential.main()
        finally:
            sys.argv = argv
            differential.corpus.CONF = old_conf
            differential.run = old_run
        return code, out.getvalue(), err.getvalue(), calls

    def install_compile_run(self, rgba_by_dir=None):
        default = bytes(4 * 4 * 4)
        calls = []

        def fake(binary, argv, workdir):
            calls.append(list(argv))
            name = Path(workdir).name
            rgba = (rgba_by_dir or {}).get(name, default)
            digest = hashlib.sha256(rgba).hexdigest()
            if argv and argv[0] == "decode":
                return 0, "4 4\n" + digest + "\n", ""
            if argv and argv[0] == "compile":
                Path(argv[argv.index("-o") + 1]).write_bytes(minimal_png(4, 4, rgba))
                if "--deps" in argv:
                    deps_src = Path(workdir) / "expected.dependencies.tsv"
                    if deps_src.is_file():
                        Path(argv[argv.index("--deps") + 1]).write_bytes(
                            deps_src.read_bytes())
                return 0, "", ""
            return 0, "", ""

        self.conformance.run = fake
        return calls

    def write_batch(self, name, notes, members):
        lines = ["member\tinput\tencoding\tcolors"]
        for member, spec in members.items():
            lines.append(member + "\t" + self.SAMPLE + "\t"
                         + spec.get("encoding", "char") + "\t" + spec.get("colors", "1"))
        files = {"notes.md": notes, "manifest.tsv": "\n".join(lines) + "\n"}
        batch = self.write_case("base", name, files)
        default_rgba = bytes(4 * 4 * 4)
        for member, spec in members.items():
            directory = batch / "members" / member
            directory.mkdir(parents=True, exist_ok=True)
            rgba = spec.get("rgba", default_rgba)
            if spec.get("defect"):
                (directory / "input.png").write_bytes(minimal_png(4, 4, rgba))
                (directory / "expected.error").write_bytes(
                    spec.get("error", "PXL006\n").encode("utf-8"))
            else:
                pxl = spec.get("pxl", self.PXL)
                (directory / "expected.pxl").write_bytes(
                    pxl.encode("utf-8") if isinstance(pxl, str) else pxl)
                (directory / "input.png").write_bytes(minimal_png(4, 4, rgba))
                digest = spec.get("digest", hashlib.sha256(rgba).hexdigest() + "\n")
                (directory / "expected.pixels.sha256").write_bytes(digest.encode("utf-8"))
            (directory / "notes.md").write_bytes(
                spec.get("notes", "- 来源:" + self.q(self.SAMPLE_REL) + "\n").encode("utf-8"))
        self.write_index("base", "case\tform", [name + "\tbatch"])
        return batch

    def batch_rows(self, batch):
        lines = (batch / "manifest.tsv").read_text(encoding="utf-8").splitlines()
        header = lines[0].split("\t")
        return [dict(zip(header, line.split("\t"))) for line in lines[1:] if line]

    def batch_problems(self, batch):
        rows = self.batch_rows(batch)
        return self.conformance._batch_metadata_problems(
            batch, rows, [row["member"] for row in rows])

    def write_single_v1(self, name):
        rgba = bytes(4 * 4 * 4)
        digest = hashlib.sha256(rgba).hexdigest() + "\n"
        self.write_case("v1", name, {
            "entry.pxl": '{"width": 4, "height": 4}',
            "notes.md": "notes\n",
            "expected.pixels.sha256": digest,
        })

    # R20-3: canonical index case paths and lexical reconciliation.
    def test_noncanonical_index_case_cells_are_rejected(self):
        index = self.tmp / "v1" / "CASES.tsv"
        for cell in ("./x", "x/", "a//b", "a\\b", "x/../y"):
            index.write_text(
                self.V1_HEADER + "\n"
                + self.v1_row(cell, "single", expected="entry.pxl") + "\n",
                encoding="utf-8")
            problems = self.conformance.index_global_problems("v1")
            self.assertIn("v1 CASES.tsv line 2 case path is not canonical: " + cell,
                          problems)
        # All offenders are reported, not only the first.
        index.write_text(
            self.V1_HEADER + "\n"
            + self.v1_row("./x", "single", expected="entry.pxl") + "\n"
            + self.v1_row("y/", "single", expected="entry.pxl") + "\n",
            encoding="utf-8")
        problems = self.conformance.index_global_problems("v1")
        self.assertIn("v1 CASES.tsv line 2 case path is not canonical: ./x", problems)
        self.assertIn("v1 CASES.tsv line 3 case path is not canonical: y/", problems)
        # The base suite shares the canonical check.
        (self.tmp / "CASES.tsv").write_text(
            "case\tform\n./x\tsingle\n", encoding="utf-8")
        self.assertIn("base CASES.tsv line 2 case path is not canonical: ./x",
                      self.conformance.index_global_problems("base"))

    def test_case_variant_index_cell_fails_missing_directory_all_runners(self):
        self.write_single_v1("single-fill-4x4")
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("SINGLE-FILL-4X4", "single", expected="entry.pxl,pixels")])
        rgba = bytes(4 * 4 * 4)
        self.install_compile_run(rgba_by_dir={"single-fill-4x4": rgba})
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out + err)
        self.assertIn("FAIL v1/SINGLE-FILL-4X4: indexed case directory not found:"
                      " v1/SINGLE-FILL-4X4", out)
        self.assertNotIn("Traceback", out + err)

        det_code, det_out, det_err = self.run_determinism()
        self.assertEqual(1, det_code, det_out + det_err)
        self.assertIn("v1/SINGLE-FILL-4X4", det_out)
        self.assertIn("indexed case directory not found", det_out)
        self.assertIn("nondeterministic 1", det_out)
        self.assertNotIn("Traceback", det_out + det_err)

        diff_code, diff_out, diff_err, _calls = self.run_differential()
        self.assertEqual(1, diff_code, diff_out + diff_err)
        self.assertIn("MISMATCH v1/SINGLE-FILL-4X4", diff_out)
        self.assertIn("indexed case directory not found", diff_out)
        self.assertIn("mismatches 1", diff_out)
        self.assertNotIn("Traceback", diff_out + diff_err)

    def test_canonical_case_index_passes_all_runners(self):
        self.write_single_v1("single-fill-4x4")
        self.write_index("v1", self.V1_HEADER, [
            self.v1_row("single-fill-4x4", "single", expected="entry.pxl,pixels")])
        self.assertEqual([], self.conformance.index_global_problems("v1"))
        rgba = bytes(4 * 4 * 4)
        self.install_compile_run(rgba_by_dir={"single-fill-4x4": rgba})
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(0, code, out + err)
        self.assertIn("passed 1, skipped 0, failed 0", out)

        det_code, det_out, det_err = self.run_determinism()
        self.assertEqual(0, det_code, det_out + det_err)
        self.assertIn("targets 1, skipped 0, nondeterministic 0", det_out)

        diff_code, diff_out, diff_err, _calls = self.run_differential()
        self.assertEqual(0, diff_code, diff_out + diff_err)
        self.assertIn("compared 1, mismatches 0", diff_out)

    # R20-4: dedupe claims are per individual claim, not per logical line.
    def test_two_digest_claims_in_one_bullet_are_independent_pairs(self):
        rgba1 = bytes(4 * 4 * 4)
        rgba2 = bytes([7]) * (4 * 4 * 4)
        header = ("## aggregate\n\n"
                  "- 行数 = 成员目录数 = **4**\n"
                  "- 正例成员数 = **4**\n"
                  "- 缺陷成员数 = **0**\n")
        notes = header + ("- " + self.q("members/alpha/expected.pixels.sha256") + " 与 "
                          + self.q("members/beta/expected.pixels.sha256") + " 必须逐字节相同；"
                          + self.q("members/gamma/expected.pixels.sha256") + " 与 "
                          + self.q("members/delta/expected.pixels.sha256")
                          + " 必须逐字节相同。\n")
        batch = self.write_batch("batch-r20-two-digest-claims", notes, {
            "alpha": {"pxl": self.PXL, "rgba": rgba1},
            "beta": {"pxl": self.PXL, "rgba": rgba1},
            "gamma": {"pxl": self.PXL_ALT, "rgba": rgba2},
            "delta": {"pxl": self.PXL_ALT, "rgba": rgba2},
        })
        self.assertEqual([], self.batch_problems(batch))

    def test_two_pxl_claims_in_consecutive_prose_lines_are_independent_pairs(self):
        header = ("## aggregate\n\n"
                  "- 行数 = 成员目录数 = **4**\n"
                  "- 正例成员数 = **4**\n"
                  "- 缺陷成员数 = **0**\n")
        notes = header + (self.q("members/alpha/expected.pxl") + " 与 "
                          + self.q("members/beta/expected.pxl") + " 必须逐字节相同\n"
                          + self.q("members/gamma/expected.pxl") + " 与 "
                          + self.q("members/delta/expected.pxl") + " 期望像素摘要相同\n")
        batch = self.write_batch("batch-r20-two-pxl-prose", notes, {
            "alpha": {"pxl": self.PXL},
            "beta": {"pxl": self.PXL},
            "gamma": {"pxl": self.PXL_ALT},
            "delta": {"pxl": self.PXL_ALT},
        })
        self.assertEqual([], self.batch_problems(batch))

    def test_dedupe_explicit_ghost_and_wrong_group_fail(self):
        rgba1 = bytes(4 * 4 * 4)
        rgba2 = bytes([7]) * (4 * 4 * 4)
        header = ("## aggregate\n\n"
                  "- 行数 = 成员目录数 = **4**\n"
                  "- 正例成员数 = **4**\n"
                  "- 缺陷成员数 = **0**\n")
        pxl_claim = ("- " + self.q("members/alpha/expected.pxl") + " 与 "
                     + self.q("members/beta/expected.pxl") + " 必须逐字节相同\n")
        batch = self.write_batch("batch-r20-dedupe-negative", header, {
            "alpha": {"pxl": self.PXL, "rgba": rgba1},
            "beta": {"pxl": self.PXL, "rgba": rgba1},
            "gamma": {"pxl": self.PXL_ALT, "rgba": rgba2},
            "delta": {"pxl": self.PXL_ALT, "rgba": rgba2},
        })
        notes_path = batch / "notes.md"

        ghost = header + pxl_claim + ("- "
                                      + self.q("members/ghost/expected.pixels.sha256")
                                      + " 也必须逐字节相同\n")
        notes_path.write_text(ghost, encoding="utf-8")
        problems = self.batch_problems(batch)
        self.assertTrue(any("ghost" in p and "does not list" in p for p in problems),
                        problems)

        wrong = header + pxl_claim + ("- "
                                      + self.q("members/alpha/expected.pixels.sha256")
                                      + " 与 "
                                      + self.q("members/gamma/expected.pixels.sha256")
                                      + " 也必须逐字节相同\n")
        notes_path.write_text(wrong, encoding="utf-8")
        problems = self.batch_problems(batch)
        self.assertTrue(any("alpha, gamma differ" in p for p in problems), problems)

    def test_same_line_pxl_and_inherited_digest_passes(self):
        base_hex = hashlib.sha256(bytes(4 * 4 * 4)).hexdigest()
        header = ("## aggregate\n\n"
                  "- 行数 = 成员目录数 = **2**\n"
                  "- 正例成员数 = **2**\n"
                  "- 缺陷成员数 = **0**\n")
        notes = header + ("- " + self.q("members/alpha/expected.pxl") + " 与 "
                          + self.q("members/beta/expected.pxl") + " 必须逐字节相同，两份 "
                          + self.q("expected.pixels.sha256") + " 也必须逐字节相同\n")
        batch = self.write_batch("batch-r20-inherited-digest", notes, {
            "alpha": {"pxl": self.PXL, "digest": base_hex + "\n"},
            "beta": {"pxl": self.PXL, "digest": base_hex + "\n"},
        })
        self.assertEqual([], self.batch_problems(batch))

    # R20-9: malformed UTF-8 indexes fail with a summary, never a traceback.
    def test_malformed_utf8_index_fails_all_runners_without_traceback(self):
        index = self.tmp / "v1" / "CASES.tsv"
        index.write_bytes(b"case\tform\tdefect\texpected\tnotes\tcovers\n"
                          b"\xffrow\tsingle\t-\tentry.pxl\t-\t-\n")
        self.assertEqual(["v1 CASES.tsv is not valid UTF-8"],
                         self.conformance.index_global_problems("v1"))
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out + err)
        self.assertIn("FAIL v1/CASES.tsv: v1 CASES.tsv is not valid UTF-8", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertNotIn("Traceback", out + err)

        det_code, det_out, det_err = self.run_determinism()
        self.assertEqual(1, det_code, det_out + det_err)
        self.assertIn("v1/CASES.tsv", det_out)
        self.assertIn("v1 CASES.tsv is not valid UTF-8", det_out)
        self.assertIn("targets 0, skipped 0, nondeterministic 1", det_out)
        self.assertNotIn("Traceback", det_out + det_err)

        diff_code, diff_out, diff_err, calls = self.run_differential()
        self.assertEqual(1, diff_code, diff_out + diff_err)
        self.assertIn("MISMATCH v1/CASES.tsv", diff_out)
        self.assertIn("v1 CASES.tsv is not valid UTF-8", diff_out)
        self.assertIn("compared 0, mismatches 1", diff_out)
        self.assertEqual([], calls)
        self.assertNotIn("Traceback", diff_out + diff_err)
        index.unlink()

        base_index = self.tmp / "CASES.tsv"
        base_index.write_bytes(b"case\tform\n\xffrow\tsingle\n")
        self.assertEqual(["base CASES.tsv is not valid UTF-8"],
                         self.conformance.index_global_problems("base"))
        code, out, err = self.run_main("--binary", "stub")
        self.assertEqual(1, code, out + err)
        self.assertIn("FAIL CASES.tsv: base CASES.tsv is not valid UTF-8", out)
        self.assertIn("passed 0, skipped 0, failed 1", out)
        self.assertNotIn("Traceback", out + err)

        det_code, det_out, det_err = self.run_determinism()
        self.assertEqual(1, det_code, det_out + det_err)
        self.assertIn("CASES.tsv", det_out)
        self.assertIn("base CASES.tsv is not valid UTF-8", det_out)
        self.assertIn("targets 0, skipped 0, nondeterministic 1", det_out)
        self.assertNotIn("Traceback", det_out + det_err)

        diff_code, diff_out, diff_err, calls = self.run_differential()
        self.assertEqual(1, diff_code, diff_out + diff_err)
        self.assertIn("MISMATCH CASES.tsv", diff_out)
        self.assertIn("base CASES.tsv is not valid UTF-8", diff_out)
        self.assertIn("compared 0, mismatches 1", diff_out)
        self.assertEqual([], calls)
        self.assertNotIn("Traceback", diff_out + diff_err)

    # R20-10: total member count rejects a trailing connector like split counts do.
    def test_total_count_trailing_connector_is_malformed(self):
        section = "## aggregate\n\n- 行数 = 成员目录数 = **4** =\n"
        self.assertEqual([4, None], self.conformance._member_count_declarations(section))
        self.assertFalse(self.conformance._states_member_count(section, 4))
        section = "## aggregate\n\n- 行数 = 成员目录数 = **4** = = **4**\n"
        self.assertIn(None, self.conformance._member_count_declarations(section))
        self.assertFalse(self.conformance._states_member_count(section, 4))
        self.assertEqual([4], self.conformance._member_count_declarations(
            "## aggregate\n\n- 行数 = 成员目录数 = **4**\n"))
        self.assertEqual([4, 4], self.conformance._member_count_declarations(
            "## aggregate\n\n- 行数 = 成员目录数 = **4** = **4**\n"))
        self.assertEqual([4], self.conformance._member_count_declarations(
            "## aggregate\n\n- 行数 = 成员目录数\n  = **4**\n"))
        # The real corpus writes an equality phrase after the count; that stays valid.
        self.assertEqual([400], self.conformance._member_count_declarations(
            "## aggregate\n\n1. " + self.q("manifest.tsv")
            + " 行数 = 成员目录数 = **400** = " + self.q("## aggregate")
            + " 里写死的成员数;\n"))
        notes = ("## aggregate\n\n"
                 "- 行数 = 成员目录数 = **2** =\n"
                 "- 正例成员数 = **2**\n"
                 "- 缺陷成员数 = **0**\n")
        batch = self.write_batch("batch-r20-trailing-connector", notes, {
            "alpha": {"pxl": self.PXL},
            "beta": {"pxl": self.PXL},
        })
        problems = self.batch_problems(batch)
        self.assertTrue(any("does not state member count 2" in p for p in problems),
                        problems)

    # R20-6: explicit provenance declarations in plain, bold and wrapped forms.
    def test_provenance_plain_bold_and_wrapped_source_declarations(self):
        other = "item/material_family/wood/chain_overlay.png"
        header = ("## aggregate\n\n"
                  "- 行数 = 成员目录数 = **2**\n"
                  "- 正例成员数 = **2**\n"
                  "- 缺陷成员数 = **0**\n")
        batch = self.write_batch("batch-r20-provenance", header, {
            "alpha": {"pxl": self.PXL},
            "beta": {"pxl": self.PXL},
        })
        member_notes = batch / "members" / "alpha" / "notes.md"

        def problems_for(text):
            member_notes.write_text(text, encoding="utf-8")
            return self.batch_problems(batch)

        expected_problem = ("member alpha notes.md declares source " + self.q(other)
                            + " but manifest.tsv input is " + self.q(self.SAMPLE_REL))
        # Plain wrong path plus a later mention of the expected path: the wrong
        # explicit declaration must still fail and must not be rescued.
        problems = problems_for("- 来源： " + other + "\n- 另见 "
                                + self.q(self.SAMPLE_REL) + "\n")
        self.assertIn(expected_problem, problems)
        # Bold label with a wrong backticked value.
        problems = problems_for("**来源**：" + self.q(other) + "\n- 另见 "
                                + self.q(self.SAMPLE_REL) + "\n")
        self.assertIn(expected_problem, problems)
        # Correct wrapped forms, including closing bold after the colon and sample:.
        self.assertEqual([], problems_for("**来源**：" + self.q(self.SAMPLE_REL) + "\n"))
        self.assertEqual([], problems_for("**来源：** " + self.q(self.SAMPLE_REL) + "\n"))
        self.assertEqual([], problems_for("_来源_：" + self.q(self.SAMPLE_REL) + "\n"))
        self.assertEqual([], problems_for(self.q("来源") + "：" + self.q(self.SAMPLE_REL)
                                          + "\n"))
        self.assertEqual([], problems_for("**来源**："
                                          + self.q("sample:" + self.SAMPLE_REL) + "\n"))
        # Empty declared value is malformed even when the expected path appears later.
        problems = problems_for("- 来源：\n- 见 " + self.q(self.SAMPLE_REL) + "\n")
        self.assertTrue(any("member alpha notes.md declares source " + self.q("")
                            in p for p in problems), problems)
        # Contradictory explicit declarations: the wrong one still fails.
        problems = problems_for("- 来源：" + self.q(self.SAMPLE_REL) + "\n"
                                + "- 来源：" + other + "\n")
        self.assertIn(expected_problem, problems)
        # With no 来源 label at all, the old backticked-path fallback applies.
        self.assertEqual([], problems_for("- 见 " + self.q(self.SAMPLE_REL) + "\n"))
        problems = problems_for("- 见 " + other + "\n")
        self.assertIn("member alpha notes.md must declare source "
                      + self.q(self.SAMPLE_REL), problems)


class RoundTwentyOneConformanceTest(unittest.TestCase):
    """Round-21 findings: claim segmentation ignores backticked artifact tokens and keeps
    predicate-first claims whole; every same-line 来源 declaration is validated."""

    SAMPLE = "sample:item/material_family/copper/chain_overlay.png"
    SAMPLE_REL = "item/material_family/copper/chain_overlay.png"
    OTHER_REL = "item/material_family/wood/chain_overlay.png"
    PXL = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
           '"palette":["00000000"]}')
    PXL_ALT = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
               '"palette":["FF0000FF"]}')
    BT = chr(96)

    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round21" / str(os.getpid())
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        self.conformance.CONF = self.tmp

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def q(self, text):
        return self.BT + text + self.BT

    def header(self, count):
        return ("## aggregate\n\n"
                "- 行数 = 成员目录数 = **" + str(count) + "**\n"
                "- 正例成员数 = **" + str(count) + "**\n"
                "- 缺陷成员数 = **0**\n")

    def write_batch(self, name, notes, members):
        lines = ["member\tinput\tencoding\tcolors"]
        for member, spec in members.items():
            lines.append(member + "\t" + self.SAMPLE + "\t"
                         + spec.get("encoding", "char") + "\t" + spec.get("colors", "1"))
        batch = self.tmp / "cases" / name
        batch.mkdir(parents=True, exist_ok=True)
        (batch / "notes.md").write_text(notes, encoding="utf-8")
        (batch / "manifest.tsv").write_text("\n".join(lines) + "\n", encoding="utf-8")
        default_rgba = bytes(4 * 4 * 4)
        for member, spec in members.items():
            directory = batch / "members" / member
            directory.mkdir(parents=True, exist_ok=True)
            rgba = spec.get("rgba", default_rgba)
            pxl = spec.get("pxl", self.PXL)
            (directory / "expected.pxl").write_bytes(
                pxl.encode("utf-8") if isinstance(pxl, str) else pxl)
            (directory / "input.png").write_bytes(minimal_png(4, 4, rgba))
            digest = spec.get("digest", hashlib.sha256(rgba).hexdigest() + "\n")
            (directory / "expected.pixels.sha256").write_bytes(digest.encode("utf-8"))
            (directory / "notes.md").write_bytes(
                spec.get("notes", "- 来源:" + self.q(self.SAMPLE_REL) + "\n")
                .encode("utf-8"))
        return batch

    def batch_rows(self, batch):
        lines = (batch / "manifest.tsv").read_text(encoding="utf-8").splitlines()
        header = lines[0].split("\t")
        return [dict(zip(header, line.split("\t"))) for line in lines[1:] if line]

    def batch_problems(self, batch):
        rows = self.batch_rows(batch)
        return self.conformance._batch_metadata_problems(
            batch, rows, [row["member"] for row in rows])

    # R21 P2-3: a member named `identical` is part of a path, never a predicate.
    def test_dedupe_member_named_identical_is_not_split_mid_token(self):
        rgba = bytes(4 * 4 * 4)
        claim = ("- " + self.q("members/identical/expected.pixels.sha256") + " 与 "
                 + self.q("members/beta/expected.pixels.sha256") + " 必须逐字节相同\n")
        ghost = self.write_batch("batch-r21-identical-ghost",
                                 self.header(2) + claim, {
                                     "alpha": {"pxl": self.PXL, "rgba": rgba},
                                     "beta": {"pxl": self.PXL, "rgba": rgba},
                                 })
        problems = self.batch_problems(ghost)
        self.assertIn("## aggregate byte-identical expected.pixels.sha256 group lists identical which manifest.tsv does not list", problems)
        valid = self.write_batch("batch-r21-identical-valid",
                                 self.header(2) + claim, {
                                     "identical": {"pxl": self.PXL, "rgba": rgba},
                                     "beta": {"pxl": self.PXL, "rgba": rgba},
                                 })
        self.assertEqual([], self.batch_problems(valid))

    # R21 P2-3: a predicate before the artifact list keeps every token in one claim.
    def test_predicate_first_digest_claim_keeps_ghost_and_valid_pair(self):
        rgba = bytes(4 * 4 * 4)
        claim = ("- byte-identical digests: "
                 + self.q("members/alpha/expected.pixels.sha256") + " and "
                 + self.q("members/ghost/expected.pixels.sha256") + "\n")
        ghost = self.write_batch("batch-r21-predicate-first-ghost",
                                 self.header(2) + claim, {
                                     "alpha": {"pxl": self.PXL, "rgba": rgba},
                                     "beta": {"pxl": self.PXL, "rgba": rgba},
                                 })
        problems = self.batch_problems(ghost)
        self.assertTrue(any("ghost" in p and "does not list" in p for p in problems),
                        problems)
        valid_claim = ("- byte-identical digests: "
                       + self.q("members/alpha/expected.pixels.sha256") + " and "
                       + self.q("members/beta/expected.pixels.sha256") + "\n")
        valid = self.write_batch("batch-r21-predicate-first-valid",
                                 self.header(2) + valid_claim, {
                                     "alpha": {"pxl": self.PXL, "rgba": rgba},
                                     "beta": {"pxl": self.PXL, "rgba": rgba},
                                 })
        self.assertEqual([], self.batch_problems(valid))

    # R21 P2-3: comma-separated claims on one line stay independent.
    def test_claims_without_semicolon_are_validated_independently(self):
        rgba = bytes(4 * 4 * 4)
        claim = ("- " + self.q("members/alpha/expected.pxl") + " 与 "
                 + self.q("members/beta/expected.pxl") + " 必须逐字节相同，"
                 + self.q("members/gamma/expected.pxl") + " 与 "
                 + self.q("members/delta/expected.pxl") + " 也必须逐字节相同\n")
        valid = self.write_batch("batch-r21-comma-claims-valid",
                                 self.header(4) + claim, {
                                     "alpha": {"pxl": self.PXL, "rgba": rgba},
                                     "beta": {"pxl": self.PXL, "rgba": rgba},
                                     "gamma": {"pxl": self.PXL_ALT, "rgba": rgba},
                                     "delta": {"pxl": self.PXL_ALT, "rgba": rgba},
                                 })
        self.assertEqual([], self.batch_problems(valid))
        wrong = self.write_batch("batch-r21-comma-claims-wrong",
                                 self.header(4) + claim, {
                                     "alpha": {"pxl": self.PXL, "rgba": rgba},
                                     "beta": {"pxl": self.PXL, "rgba": rgba},
                                     "gamma": {"pxl": self.PXL_ALT, "rgba": rgba},
                                     "delta": {"pxl": self.PXL, "rgba": rgba},
                                 })
        problems = self.batch_problems(wrong)
        self.assertTrue(any("gamma, delta differ" in p for p in problems), problems)

    # R21 P2-3: the real dedupe batches still pass metadata.
    def test_real_corpus_dedupe_batches_still_pass_metadata(self):
        for name in ("real-chain-overlay-dedupe", "real-item-material-family-400"):
            batch = ROOT / "spec" / "conformance" / "cases" / name
            rows = self.batch_rows(batch)
            problems = self.conformance._batch_metadata_problems(
                batch, rows, [row["member"] for row in rows])
            self.assertEqual([], problems, name)

    # R21 P3-1: every 来源 label on a line is a declaration of its own.
    def test_provenance_same_line_contradictory_declarations_all_validated(self):
        batch = self.write_batch("batch-r21-provenance", self.header(2), {
            "alpha": {"pxl": self.PXL},
            "beta": {"pxl": self.PXL},
        })
        member_notes = batch / "members" / "alpha" / "notes.md"
        expected_problem = ("member alpha notes.md declares source " + self.q(self.OTHER_REL)
                            + " but manifest.tsv input is " + self.q(self.SAMPLE_REL))

        def problems_for(text):
            member_notes.write_text(text, encoding="utf-8")
            return self.batch_problems(batch)

        # Correct declaration followed by a wrong one on the same line.
        problems = problems_for("- 来源:" + self.q(self.SAMPLE_REL) + "；**来源**: "
                                + self.q(self.OTHER_REL) + "\n")
        self.assertIn(expected_problem, problems)
        # Wrong declaration followed by the correct one on the same line.
        problems = problems_for("- 来源:" + self.q(self.OTHER_REL) + "；来源: "
                                + self.q(self.SAMPLE_REL) + "\n")
        self.assertIn(expected_problem, problems)
        # Bold labels on both sides of the separator.
        problems = problems_for("**来源**：" + self.q(self.SAMPLE_REL) + "；**来源**："
                                + self.q(self.OTHER_REL) + "\n")
        self.assertIn(expected_problem, problems)
        problems = problems_for("**来源**：" + self.q(self.OTHER_REL) + "；**来源**："
                                + self.q(self.SAMPLE_REL) + "\n")
        self.assertIn(expected_problem, problems)
        # Multiline contradictory declarations still both validate.
        problems = problems_for("- 来源:" + self.q(self.SAMPLE_REL) + "\n"
                                + "- 来源:" + self.q(self.OTHER_REL) + "\n")
        self.assertIn(expected_problem, problems)
        # A later unrelated mention of the expected path never rescues a wrong declaration.
        problems = problems_for("- 来源:" + self.q(self.OTHER_REL) + "；另见 "
                                + self.q(self.SAMPLE_REL) + "\n")
        self.assertIn(expected_problem, problems)
        # Repeating the correct declaration on one line passes.
        self.assertEqual([], problems_for("- 来源:" + self.q(self.SAMPLE_REL) + "；来源: "
                                          + self.q(self.SAMPLE_REL) + "\n"))
        # An empty second declaration on the same line is malformed.
        problems = problems_for("- 来源:" + self.q(self.SAMPLE_REL) + "；来源:\n")
        self.assertTrue(any("member alpha notes.md declares source ``" in p
                            for p in problems), problems)
        # With no 来源 label, the backticked-expected-path fallback still applies.
        self.assertEqual([], problems_for("- 见 " + self.q(self.SAMPLE_REL) + "\n"))

    # R21 P3-1: all 657 real batch members still pass provenance/metadata checks.
    def test_real_corpus_member_provenance_still_passes(self):
        total = 0
        for name in ("real-chain-overlay-dedupe", "real-fluid-source-255",
                     "real-item-material-family-400"):
            batch = ROOT / "spec" / "conformance" / "cases" / name
            rows = self.batch_rows(batch)
            total += len(rows)
            problems = self.conformance._batch_metadata_problems(
                batch, rows, [row["member"] for row in rows])
            self.assertEqual([], problems, name)
        self.assertEqual(657, total)


class RoundTwentyTwoConformanceTest(unittest.TestCase):
    """Round-22 findings: multiple predicate-first claims on one comma-separated line are
    separate groups, and unquoted provenance paths keep their hyphens."""

    SAMPLE = "sample:item/material-family/copper/chain-overlay.png"
    SAMPLE_REL = "item/material-family/copper/chain-overlay.png"
    OTHER_REL = "item/material-family/wood/chain-overlay.png"
    UNDERSCORE_SAMPLE = "sample:item/material_family/wood/chain_overlay.png"
    UNDERSCORE_REL = "item/material_family/wood/chain_overlay.png"
    PXL = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
           '"palette":["00000000"]}')
    PXL_ALT = ('{"format":"PXL","version":1,"width":4,"height":4,"encoding":"char",'
               '"palette":["FF0000FF"]}')
    BT = chr(96)

    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round22" / str(os.getpid())
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        self.conformance.CONF = self.tmp

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def q(self, text):
        return self.BT + text + self.BT

    def header(self, count):
        return ("## aggregate\n\n"
                "- 行数 = 成员目录数 = **" + str(count) + "**\n"
                "- 正例成员数 = **" + str(count) + "**\n"
                "- 缺陷成员数 = **0**\n")

    def write_batch(self, name, notes, members, sample=None):
        sample = sample or self.SAMPLE
        rel = sample[len("sample:"):] if sample.startswith("sample:") else sample
        lines = ["member\tinput\tencoding\tcolors"]
        for member, spec in members.items():
            lines.append(member + "\t" + sample + "\t"
                         + spec.get("encoding", "char") + "\t" + spec.get("colors", "1"))
        batch = self.tmp / "cases" / name
        batch.mkdir(parents=True, exist_ok=True)
        (batch / "notes.md").write_text(notes, encoding="utf-8")
        (batch / "manifest.tsv").write_text("\n".join(lines) + "\n", encoding="utf-8")
        default_rgba = bytes(4 * 4 * 4)
        for member, spec in members.items():
            directory = batch / "members" / member
            directory.mkdir(parents=True, exist_ok=True)
            rgba = spec.get("rgba", default_rgba)
            pxl = spec.get("pxl", self.PXL)
            (directory / "expected.pxl").write_bytes(
                pxl.encode("utf-8") if isinstance(pxl, str) else pxl)
            (directory / "input.png").write_bytes(minimal_png(4, 4, rgba))
            digest = spec.get("digest", hashlib.sha256(rgba).hexdigest() + "\n")
            (directory / "expected.pixels.sha256").write_bytes(digest.encode("utf-8"))
            (directory / "notes.md").write_bytes(
                spec.get("notes", "- 来源:" + self.q(rel) + "\n")
                .encode("utf-8"))
        return batch

    def batch_rows(self, batch):
        lines = (batch / "manifest.tsv").read_text(encoding="utf-8").splitlines()
        header = lines[0].split("\t")
        return [dict(zip(header, line.split("\t"))) for line in lines[1:] if line]

    def batch_problems(self, batch):
        rows = self.batch_rows(batch)
        return self.conformance._batch_metadata_problems(
            batch, rows, [row["member"] for row in rows])

    # R22-5: two predicate-first claims on one comma-separated line are two groups.
    def test_predicate_first_two_group_comma_claim_validates_each_group(self):
        claim = ("- byte-identical: "
                 + self.q("members/alpha/expected.pixels.sha256") + ", "
                 + self.q("members/beta/expected.pixels.sha256") + ", byte-identical: "
                 + self.q("members/gamma/expected.pixels.sha256") + ", "
                 + self.q("members/delta/expected.pixels.sha256") + "\n")
        units = self.conformance._claim_units(claim.strip())
        self.assertEqual(2, len(units), units)
        self.assertIn("members/alpha/", units[0])
        self.assertIn("members/beta/", units[0])
        self.assertNotIn("members/gamma/", units[0])
        self.assertIn("members/gamma/", units[1])
        self.assertIn("members/delta/", units[1])
        self.assertNotIn("members/alpha/", units[1])
        rgba1 = bytes(4 * 4 * 4)
        rgba2 = bytes([7]) * (4 * 4 * 4)
        rgba3 = bytes([9]) * (4 * 4 * 4)
        valid = self.write_batch("batch-r22-predicate-first-valid", self.header(4) + claim, {
            "alpha": {"pxl": self.PXL, "rgba": rgba1},
            "beta": {"pxl": self.PXL, "rgba": rgba1},
            "gamma": {"pxl": self.PXL_ALT, "rgba": rgba2},
            "delta": {"pxl": self.PXL_ALT, "rgba": rgba2},
        })
        self.assertEqual([], self.batch_problems(valid))
        wrong = self.write_batch("batch-r22-predicate-first-wrong", self.header(4) + claim, {
            "alpha": {"pxl": self.PXL, "rgba": rgba1},
            "beta": {"pxl": self.PXL, "rgba": rgba1},
            "gamma": {"pxl": self.PXL_ALT, "rgba": rgba2},
            "delta": {"pxl": self.PXL_ALT, "rgba": rgba3},
        })
        problems = self.batch_problems(wrong)
        self.assertTrue(any("gamma, delta differ" in p for p in problems), problems)
        self.assertFalse(any("alpha, beta, gamma, delta" in p for p in problems), problems)
        # The same two-group shape over PXL claims splits independently too.
        pxl_claim = ("- byte-identical: "
                     + self.q("members/alpha/expected.pxl") + ", "
                     + self.q("members/beta/expected.pxl") + ", byte-identical: "
                     + self.q("members/gamma/expected.pxl") + ", "
                     + self.q("members/delta/expected.pxl") + "\n")
        self.assertEqual(2, len(self.conformance._claim_units(pxl_claim.strip())))
        valid_pxl = self.write_batch("batch-r22-predicate-first-pxl-valid",
                                     self.header(4) + pxl_claim, {
                                         "alpha": {"pxl": self.PXL},
                                         "beta": {"pxl": self.PXL},
                                         "gamma": {"pxl": self.PXL_ALT},
                                         "delta": {"pxl": self.PXL_ALT},
                                     })
        self.assertEqual([], self.batch_problems(valid_pxl))
        wrong_pxl = self.write_batch("batch-r22-predicate-first-pxl-wrong",
                                     self.header(4) + pxl_claim, {
                                         "alpha": {"pxl": self.PXL},
                                         "beta": {"pxl": self.PXL},
                                         "gamma": {"pxl": self.PXL_ALT},
                                         "delta": {"pxl": self.PXL},
                                     })
        problems = self.batch_problems(wrong_pxl)
        self.assertTrue(any("gamma, delta differ" in p for p in problems), problems)

    # R22-5: a single predicate-first comma member list stays one group.
    def test_single_predicate_first_comma_member_list_stays_one_group(self):
        claim = ("- byte-identical: "
                 + self.q("members/alpha/expected.pixels.sha256") + ", "
                 + self.q("members/beta/expected.pixels.sha256") + ", "
                 + self.q("members/gamma/expected.pixels.sha256") + "\n")
        self.assertEqual(1, len(self.conformance._claim_units(claim.strip())))
        rgba1 = bytes(4 * 4 * 4)
        rgba2 = bytes([7]) * (4 * 4 * 4)
        valid = self.write_batch("batch-r22-single-valid", self.header(3) + claim, {
            "alpha": {"rgba": rgba1},
            "beta": {"rgba": rgba1},
            "gamma": {"rgba": rgba1},
        })
        self.assertEqual([], self.batch_problems(valid))
        wrong = self.write_batch("batch-r22-single-wrong", self.header(3) + claim, {
            "alpha": {"rgba": rgba1},
            "beta": {"rgba": rgba1},
            "gamma": {"rgba": rgba2},
        })
        problems = self.batch_problems(wrong)
        self.assertTrue(any("alpha, beta, gamma differ" in p for p in problems), problems)

    # R22-5: existing predicate-last, and-list, semicolon and chained controls hold.
    def test_existing_dedupe_claim_controls_still_pass(self):
        rgba1 = bytes(4 * 4 * 4)
        rgba2 = bytes([7]) * (4 * 4 * 4)
        digest1 = hashlib.sha256(rgba1).hexdigest() + "\n"
        predicate_last = ("- " + self.q("members/alpha/expected.pxl") + " 与 "
                          + self.q("members/beta/expected.pxl") + " 必须逐字节相同，"
                          + self.q("members/gamma/expected.pxl") + " 与 "
                          + self.q("members/delta/expected.pxl") + " 也必须逐字节相同\n")
        self.assertEqual(2, len(self.conformance._claim_units(predicate_last.strip())))
        batch = self.write_batch("batch-r22-controls-predicate-last",
                                 self.header(4) + predicate_last, {
                                     "alpha": {"pxl": self.PXL},
                                     "beta": {"pxl": self.PXL},
                                     "gamma": {"pxl": self.PXL_ALT},
                                     "delta": {"pxl": self.PXL_ALT},
                                 })
        self.assertEqual([], self.batch_problems(batch))
        and_claim = ("- byte-identical digests: "
                     + self.q("members/alpha/expected.pixels.sha256") + " and "
                     + self.q("members/beta/expected.pixels.sha256") + "\n")
        self.assertEqual(1, len(self.conformance._claim_units(and_claim.strip())))
        batch = self.write_batch("batch-r22-controls-and", self.header(2) + and_claim, {
            "alpha": {"rgba": rgba1},
            "beta": {"rgba": rgba1},
        })
        self.assertEqual([], self.batch_problems(batch))
        semicolon = ("- " + self.q("members/alpha/expected.pixels.sha256") + " 与 "
                     + self.q("members/beta/expected.pixels.sha256") + " 必须逐字节相同；"
                     + self.q("members/gamma/expected.pixels.sha256") + " 与 "
                     + self.q("members/delta/expected.pixels.sha256")
                     + " 必须逐字节相同。\n")
        self.assertEqual(2, len(self.conformance._claim_units(semicolon.strip())))
        batch = self.write_batch("batch-r22-controls-semicolon", self.header(4) + semicolon, {
            "alpha": {"rgba": rgba1},
            "beta": {"rgba": rgba1},
            "gamma": {"rgba": rgba2},
            "delta": {"rgba": rgba2},
        })
        self.assertEqual([], self.batch_problems(batch))
        chained = ("- " + self.q("members/alpha/expected.pxl") + " 与 "
                   + self.q("members/beta/expected.pxl") + " 必须逐字节相同，两份 "
                   + self.q("expected.pixels.sha256") + " 也必须逐字节相同\n")
        self.assertEqual(2, len(self.conformance._claim_units(chained.strip())))
        batch = self.write_batch("batch-r22-controls-chained", self.header(2) + chained, {
            "alpha": {"pxl": self.PXL, "digest": digest1},
            "beta": {"pxl": self.PXL, "digest": digest1},
        })
        self.assertEqual([], self.batch_problems(batch))

    # R22-6: plain hyphenated provenance paths are one token, never truncated at `-`.
    def test_hyphenated_plain_provenance_path_accepted_and_wrong_rejected(self):
        batch = self.write_batch("batch-r22-hyphen-provenance", self.header(2), {
            "alpha": {"pxl": self.PXL},
            "beta": {"pxl": self.PXL},
        })
        member_notes = batch / "members" / "alpha" / "notes.md"
        expected_problem = ("member alpha notes.md declares source " + self.q(self.OTHER_REL)
                            + " but manifest.tsv input is " + self.q(self.SAMPLE_REL))

        def problems_for(text):
            member_notes.write_text(text, encoding="utf-8")
            return self.batch_problems(batch)

        self.assertEqual([], problems_for("- 来源: " + self.SAMPLE_REL + "\n"))
        self.assertEqual([], problems_for("- 来源: sample:" + self.SAMPLE_REL + "\n"))
        self.assertEqual([], problems_for("- 来源： " + self.SAMPLE_REL
                                          + "；见 `samples/MANIFEST.tsv`\n"))
        self.assertEqual([], problems_for("**来源**：" + self.SAMPLE_REL + "\n"))
        self.assertEqual([], problems_for("- 来源: `" + self.SAMPLE_REL + "`\n"))
        self.assertEqual([], problems_for("- 来源: \"" + self.SAMPLE_REL + "\"\n"))
        self.assertEqual([], problems_for("- 来源: '" + self.SAMPLE_REL + "'\n"))
        problems = problems_for("- 来源: " + self.OTHER_REL + "\n")
        self.assertIn(expected_problem, problems)
        problems = problems_for("- 来源: " + self.SAMPLE_REL + "；来源: "
                                + self.OTHER_REL + "\n")
        self.assertIn(expected_problem, problems)
        problems = problems_for("- 来源: " + self.OTHER_REL + "，来源: "
                                + self.SAMPLE_REL + "\n")
        self.assertIn(expected_problem, problems)
        # Underscore paths keep their existing behaviour.
        underscore = self.write_batch("batch-r22-underscore-provenance", self.header(2), {
            "alpha": {"pxl": self.PXL},
            "beta": {"pxl": self.PXL},
        }, sample=self.UNDERSCORE_SAMPLE)
        (underscore / "members" / "alpha" / "notes.md").write_text(
            "- 来源: " + self.UNDERSCORE_REL + "\n", encoding="utf-8")
        self.assertEqual([], self.batch_problems(underscore))

    # R22: real corpus dedupe batches still pass metadata.
    def test_real_corpus_dedupe_batches_still_pass_metadata(self):
        total = 0
        for name in ("real-chain-overlay-dedupe", "real-fluid-source-255",
                     "real-item-material-family-400"):
            batch = ROOT / "spec" / "conformance" / "cases" / name
            rows = self.batch_rows(batch)
            total += len(rows)
            problems = self.conformance._batch_metadata_problems(
                batch, rows, [row["member"] for row in rows])
            self.assertEqual([], problems, name)
        self.assertEqual(657, total)


class RoundTwentySevenConformanceTest(unittest.TestCase):
    """Round-27 findings: profile selection and exponent-bearing zero literals."""

    def setUp(self):
        self.conformance = load("conformance")
        shutil.rmtree(str(WORK), ignore_errors=True)
        self.tmp = WORK / "round27" / str(os.getpid())
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        self.conformance.CONF = self.tmp

    def tearDown(self):
        shutil.rmtree(str(self.tmp), ignore_errors=True)
        shutil.rmtree(str(WORK), ignore_errors=True)

    def test_size_from_document_tolerates_huge_exponent_in_unrelated_field(self):
        case = self.tmp / "v1" / "cases" / "exp-zero"
        case.mkdir(parents=True)
        (case / "entry.pxl").write_text(
            '{"width":4,"height":4,"layers":[{"ops":[{"op":"fill",'
            '"slot":0e9999999999999999999}]}]}', encoding="utf-8")
        self.assertEqual((4, 4), self.conformance._size_from_document(case))

    def test_profile_selection_excludes_case_and_maps_batch_members(self):
        (self.tmp / "profiles.tsv").write_text(
            "pxl-v1\tcomponents\tinclude_all\t-\n"
            "pxl-v1\tcomponents\texclude\tsingle-palette-grid-4x4\n", encoding="utf-8")
        (self.tmp / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\n"
            "single-fill-4x4\tsingle\t-\tentry.pxl,pixels\tn\n"
            "single-palette-grid-4x4\tsingle\t-\tentry.pxl,pixels\tn\n"
            "real-chain-overlay-dedupe\tbatch\t-\tentry.pxl,pixels\tn\n", encoding="utf-8")
        selection = self.conformance.select_profile("pxl-v1")
        cases_root = self.tmp / "v1" / "cases"
        self.assertTrue(self.conformance._profile_selected(
            "v1", cases_root / "single-fill-4x4", selection))
        self.assertFalse(self.conformance._profile_selected(
            "v1", cases_root / "single-palette-grid-4x4", selection))
        self.assertTrue(self.conformance._profile_selected(
            "v1", cases_root / "real-chain-overlay-dedupe" / "members" / "copper", selection))
        with self.assertRaises(SystemExit):
            self.conformance.select_profile("no-such-profile")

    def test_profile_stale_case_reference_is_rejected(self):
        (self.tmp / "profiles.tsv").write_text(
            "pxl-v1\tcomponents\tinclude_all\t-\n"
            "pxl-v1\tcomponents\texclude\tno-such-case\n", encoding="utf-8")
        (self.tmp / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\n"
            "single-fill-4x4\tsingle\t-\tentry.pxl,pixels\tn\n", encoding="utf-8")
        with self.assertRaises(SystemExit):
            self.conformance.select_profile("pxl-v1")

    def test_profile_unknown_suite_is_rejected(self):
        (self.tmp / "profiles.tsv").write_text(
            "pxl-v1\tbase\tinclude_all\t-\n"
            "pxl-v1\tcomponnets\tinclude_all\t-\n", encoding="utf-8")
        (self.tmp / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\n", encoding="utf-8")
        with self.assertRaises(SystemExit):
            self.conformance.select_profile("pxl-v1")

    def test_profile_exclusion_outside_inclusion_is_rejected(self):
        (self.tmp / "profiles.tsv").write_text(
            "pxl-v1\tcomponents\tinclude\tsingle-fill-4x4\n"
            "pxl-v1\tcomponents\texclude\tsingle-palette-grid-4x4\n", encoding="utf-8")
        (self.tmp / "v1" / "CASES.tsv").write_text(
            "case\tform\tdefect\texpected\tnotes\n"
            "single-fill-4x4\tsingle\t-\tentry.pxl,pixels\tn\n"
            "single-palette-grid-4x4\tsingle\t-\tentry.pxl,pixels\tn\n", encoding="utf-8")
        with self.assertRaises(SystemExit):
            self.conformance.select_profile("pxl-v1")


if __name__ == "__main__":
    unittest.main()
