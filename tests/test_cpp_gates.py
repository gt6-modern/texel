"""Regression coverage for the C++ gate scripts' own failure modes.

These tests never need a built compiler: they exercise the guard rails that stop a gate from
reporting green while observing nothing (relative work dirs, missing baselines, empty corpora).
"""

import importlib.util
import os
import shutil
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "compiler" / "cpp" / "tools"
WORK = ROOT / "tests" / "_tmp" / "cpp_gates"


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


if __name__ == "__main__":
    unittest.main()