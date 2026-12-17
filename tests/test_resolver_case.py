"""§8.2：CASE_MISMATCH 判的是**整条逻辑路径**折叠后与现有文件相等——
目录段仅大小写不同而末段不存在时，该逻辑路径并不存在，应为 MISSING（PXL009）。"""

import shutil
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "compiler/python"))

from texel_compiler import resolver  # noqa: E402

WORK = REPO / "tests" / "_tmp" / "resolver_case"


class CaseMismatchScopeTest(unittest.TestCase):
    def setUp(self):
        if WORK.exists():
            shutil.rmtree(WORK)
        (WORK / "root" / "parts").mkdir(parents=True)
        (WORK / "root" / "parts" / "blade.pxl").write_text("hello", encoding="utf-8")

    def tearDown(self):
        if WORK.exists():
            shutil.rmtree(WORK, ignore_errors=True)

    def _fetch(self, logical):
        return resolver.FileSystemResolver(WORK / "root").fetch(logical)[0]

    def test_exact_path_is_ok(self):
        self.assertEqual(resolver.OK, self._fetch("parts/blade.pxl"))

    def test_whole_path_folded_match_is_case_mismatch(self):
        self.assertEqual(resolver.CASE_MISMATCH, self._fetch("Parts/blade.pxl"))

    def test_folded_directory_with_missing_leaf_is_missing(self):
        self.assertEqual(resolver.MISSING, self._fetch("Parts/missing.pxl"))

    def test_memory_resolver_agrees(self):
        mem = resolver.MemoryResolver({"parts/blade.pxl": b"hello"})
        self.assertEqual(resolver.CASE_MISMATCH, mem.fetch("Parts/blade.pxl")[0])
        self.assertEqual(resolver.MISSING, mem.fetch("Parts/missing.pxl")[0])


if __name__ == "__main__":
    unittest.main()
