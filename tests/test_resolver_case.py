"""§8.2：CASE_MISMATCH 判的是**整条逻辑路径**折叠后与现有文件相等——
目录段仅大小写不同而末段不存在时，该逻辑路径并不存在，应为 MISSING（PXL009）。"""

import os
import shutil
import sys
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "compiler/python"))

from texel_compiler import resolver  # noqa: E402

WORK = REPO / "tests" / "_tmp" / "resolver_case"


def _extended_path(path):
    """Windows 扩展长度路径；其他平台原样返回。"""
    text = str(path)
    if os.name != "nt":
        return text
    if text.startswith("\\\\?\\"):
        return text
    return "\\\\?\\" + os.path.abspath(text)


def _remove_tree(base):
    try:
        if os.name == "nt":
            extended = _extended_path(base)
            if os.path.isdir(extended):
                shutil.rmtree(extended)
        elif base.exists():
            shutil.rmtree(base)
    except OSError:
        pass
    if base.exists():
        shutil.rmtree(base, ignore_errors=True)


def _write_verbatim(root, name, data):
    """按原样目录项创建文件（Windows 走 \\\\?\\，保留尾随点/空格）。"""
    base = _extended_path(root)
    target = base + os.sep + name.replace("/", os.sep)
    parent = os.path.dirname(target)
    try:
        if parent and not os.path.isdir(parent):
            os.makedirs(parent)
        with open(target, "wb") as handle:
            handle.write(data)
        names = os.listdir(os.path.dirname(target))
    except OSError as failure:
        raise unittest.SkipTest("宿主不能创建尾随点/空格目录项: " + str(failure))
    if os.path.basename(target) not in names:
        raise unittest.SkipTest("宿主文件系统改写了目录项拼写: " + name)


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


class CaseFoldedSiblingBranchTest(unittest.TestCase):
    """兄弟目录仅大小写不同（GEAR 与 Gear）：完整折叠路径在任何一支里都必须被找到。"""

    def test_folded_match_in_later_sibling_branch(self):
        base = WORK / "siblings"
        if base.exists():
            shutil.rmtree(base)
        root = base / "root"
        (root / "GEAR").mkdir(parents=True)
        (root / "Gear").mkdir(exist_ok=True)
        (root / "Gear" / "blade.pxl").write_text("hello", encoding="utf-8")
        try:
            if (root / "GEAR" / "blade.pxl").exists():
                self.skipTest("大小写不敏感的文件系统上两个名字是同一个目录")
            resolver_ = resolver.FileSystemResolver(root)
            self.assertEqual(resolver.CASE_MISMATCH, resolver_.fetch("gear/blade.pxl")[0])
            self.assertEqual(resolver.MISSING, resolver_.fetch("gear/absent.pxl")[0])
        finally:
            shutil.rmtree(base, ignore_errors=True)


class ExactEmptyDirectoryDoesNotHideFoldedSiblingTest(unittest.TestCase):
    """精确项存在但走不通时，仍要试折叠兄弟项：空的 root/parts/ 不能把
    root/Parts/blade.pxl 的 CASE_MISMATCH 掩盖成 MISSING。"""

    def test_folded_sibling_file_behind_empty_exact_directory(self):
        base = WORK / "empty_exact_dir"
        if base.exists():
            shutil.rmtree(base)
        root = base / "root"
        (root / "parts").mkdir(parents=True)
        (root / "Parts").mkdir(exist_ok=True)
        (root / "Parts" / "blade.pxl").write_text("hello", encoding="utf-8")
        try:
            if (root / "parts" / "blade.pxl").exists():
                self.skipTest("大小写不敏感的文件系统上两个名字是同一个目录")
            resolver_ = resolver.FileSystemResolver(root)
            self.assertEqual(resolver.CASE_MISMATCH, resolver_.fetch("parts/blade.pxl")[0])
            self.assertEqual(resolver.OK, resolver_.fetch("Parts/blade.pxl")[0])
            self.assertEqual(resolver.MISSING, resolver_.fetch("parts/absent.pxl")[0])
        finally:
            shutil.rmtree(base, ignore_errors=True)

    def test_folded_sibling_in_middle_segment_behind_empty_exact_directory(self):
        base = WORK / "empty_exact_middle"
        if base.exists():
            shutil.rmtree(base)
        root = base / "root"
        (root / "DEEP").mkdir(parents=True)
        (root / "deep" / "inner").mkdir(parents=True)
        (root / "deep" / "inner" / "blade.pxl").write_text("hello", encoding="utf-8")
        try:
            if (root / "DEEP" / "inner" / "blade.pxl").exists():
                self.skipTest("大小写不敏感的文件系统上两个名字是同一个目录")
            resolver_ = resolver.FileSystemResolver(root)
            self.assertEqual(resolver.CASE_MISMATCH, resolver_.fetch("DEEP/inner/blade.pxl")[0])
            self.assertEqual(resolver.OK, resolver_.fetch("deep/inner/blade.pxl")[0])
        finally:
            shutil.rmtree(base, ignore_errors=True)


class AmbiguousAliasTerminationTest(unittest.TestCase):
    """24 层、每层两个仅大小写不同的目录别名（AA / Aa）：不记忆失败子树就会走成 2^24。"""

    def test_chain_of_case_aliases_terminates_quickly(self):
        base = WORK / "memo"
        if base.exists():
            shutil.rmtree(base)
        base.mkdir(parents=True)
        try:
            root = base / "root"
            root.mkdir()
            depth = 24
            previous = root
            try:
                for level in range(depth):
                    following = root / (".level%d" % (level + 1))
                    following.mkdir()
                    for alias in ("AA", "Aa"):
                        os.symlink(str(following), str(previous / alias), target_is_directory=True)
                    previous = following
            except (OSError, NotImplementedError):
                self.skipTest("该平台不允许创建符号链接（Windows 需开发者模式/特权）")
            logical = ("aa/" * depth) + "missing.pxl"
            started = time.monotonic()
            status = resolver.FileSystemResolver(root).fetch(logical)[0]
            elapsed = time.monotonic() - started
            self.assertEqual(resolver.MISSING, status)
            self.assertLess(elapsed, 10.0, "失败搜索必须按目录身份记忆，不能指数级重复")
        finally:
            shutil.rmtree(base, ignore_errors=True)


class AsciiCaseFoldingTest(unittest.TestCase):
    """§8.2：折叠只指 ASCII A-Z 与 a-z 的互换；非 ASCII 名字（如 U+212A）不与 ASCII 段折叠相等。"""

    def test_memory_resolver_non_ascii_on_disk_name_is_missing(self):
        mem = resolver.MemoryResolver({"\u212a.pxl": b"x"})
        self.assertEqual(resolver.MISSING, mem.fetch("k.pxl")[0])
        self.assertEqual(resolver.OK, mem.fetch("\u212a.pxl")[0])

    def test_memory_resolver_ascii_folding_unchanged(self):
        mem = resolver.MemoryResolver({"K.pxl": b"x"})
        self.assertEqual(resolver.CASE_MISMATCH, mem.fetch("k.pxl")[0])

    def test_filesystem_resolver_non_ascii_name_is_missing(self):
        base = WORK / "ascii_fold_kelvin"
        if base.exists():
            shutil.rmtree(base)
        root = base / "root"
        root.mkdir(parents=True)
        try:
            (root / "\u212a.pxl").write_text("hello", encoding="utf-8")
            if not (root / "\u212a.pxl").exists() or (root / "k.pxl").exists():
                self.skipTest("宿主文件系统把 U+212A 与 k 视为同一名字")
            resolver_ = resolver.FileSystemResolver(root)
            self.assertEqual(resolver.MISSING, resolver_.fetch("k.pxl")[0])
        finally:
            shutil.rmtree(base, ignore_errors=True)

    def test_filesystem_resolver_ascii_case_mismatch_unchanged(self):
        base = WORK / "ascii_fold_upper"
        if base.exists():
            shutil.rmtree(base)
        root = base / "root"
        root.mkdir(parents=True)
        try:
            (root / "K.pxl").write_text("hello", encoding="utf-8")
            if "K.pxl" not in os.listdir(str(root)):
                self.skipTest("宿主文件系统改写了 K.pxl 的目录项拼写")
            resolver_ = resolver.FileSystemResolver(root)
            self.assertEqual(resolver.CASE_MISMATCH, resolver_.fetch("k.pxl")[0])
        finally:
            shutil.rmtree(base, ignore_errors=True)


class TrailingDotVerbatimTest(unittest.TestCase):
    """Round-20 P2：Windows 普通路径会把尾随点吃掉，必须用 \\\\?\\ 扩展路径访问。

    三个复现：
      - 只有 C.PXL. 时请求 c.pxl. 必须是 CASE_MISMATCH（不是 MISSING）；
      - 只有 b.pxl. 时请求 b.pxl. 必须 OK 并读回该文件字节；
      - a.pxl 与 a.pxl. 并存时请求 a.pxl. 必须读到带点的那个。
    """

    def _make_root(self, name):
        base = WORK / name
        _remove_tree(base)
        root = base / "root"
        root.mkdir(parents=True)
        self.addCleanup(_remove_tree, base)
        return root

    def test_only_trailing_dot_upper_name_requested_lower_is_case_mismatch(self):
        root = self._make_root("verbatim_case_mismatch")
        _write_verbatim(root, "C.PXL.", b"upper")
        resolver_ = resolver.FileSystemResolver(root)
        status, payload = resolver_.fetch("c.pxl.")
        self.assertEqual(resolver.CASE_MISMATCH, status)
        self.assertIsNone(payload)

    def test_only_trailing_dot_exact_name_is_ok_with_bytes(self):
        root = self._make_root("verbatim_exact_ok")
        _write_verbatim(root, "b.pxl.", b"dotted-bytes")
        resolver_ = resolver.FileSystemResolver(root)
        status, payload = resolver_.fetch("b.pxl.")
        self.assertEqual(resolver.OK, status)
        self.assertEqual(b"dotted-bytes", payload)

    def test_trailing_dot_request_reads_dotted_sibling_not_undotted(self):
        root = self._make_root("verbatim_siblings")
        _write_verbatim(root, "a.pxl", b"undotted")
        _write_verbatim(root, "a.pxl.", b"dotted")
        resolver_ = resolver.FileSystemResolver(root)
        self.assertEqual((resolver.OK, b"dotted"), resolver_.fetch("a.pxl."))
        self.assertEqual((resolver.OK, b"undotted"), resolver_.fetch("a.pxl"))

    def test_ordinary_names_and_case_folding_still_work(self):
        root = self._make_root("verbatim_ordinary")
        _write_verbatim(root, "Plain.pxl", b"plain")
        _write_verbatim(root, "other.pxl", b"other")
        resolver_ = resolver.FileSystemResolver(root)
        self.assertEqual((resolver.OK, b"plain"), resolver_.fetch("Plain.pxl"))
        self.assertEqual((resolver.CASE_MISMATCH, None), resolver_.fetch("plain.pxl"))
        self.assertEqual((resolver.MISSING, None), resolver_.fetch("missing.pxl"))
        self.assertEqual((resolver.OK, b"other"), resolver_.fetch("other.pxl"))

    def test_trailing_dot_directory_segment_is_verbatim(self):
        root = self._make_root("verbatim_directory")
        _write_verbatim(root, "parts./blade.pxl.", b"nested")
        resolver_ = resolver.FileSystemResolver(root)
        self.assertEqual((resolver.OK, b"nested"), resolver_.fetch("parts./blade.pxl."))
        self.assertEqual((resolver.CASE_MISMATCH, None), resolver_.fetch("Parts./blade.pxl."))

    def test_extended_root_passed_by_caller_is_preserved(self):
        root = self._make_root("verbatim_extended_root")
        _write_verbatim(root, "x.pxl.", b"x")
        extended_root = Path(_extended_path(root))
        resolver_ = resolver.FileSystemResolver(extended_root)
        self.assertEqual((resolver.OK, b"x"), resolver_.fetch("x.pxl."))
        self.assertEqual((resolver.CASE_MISMATCH, None), resolver_.fetch("X.pxl."))


class RelativeRootVerbatimTest(unittest.TestCase):
    """Round-21 P2-1：普通 CLI 用法下的相对 asset root 也必须走 \\\\?\\ 扩展前缀。

    只按绝对 root 判断时，相对 root 会退回普通 Win32 路径：``a.pxl.`` 被规范化成
    ``a.pxl`` 读到错误文件，``b.pxl.`` / ``parts./leaf.pxl`` 变成 MISSING，
    ``c.pxl.`` 丢掉 CASE_MISMATCH。
    """

    def test_relative_root_preserves_trailing_dot_names(self):
        if os.name != "nt":
            self.skipTest("尾随点逐字访问是 Windows NTFS 行为")
        base = WORK / "relative_verbatim_root"
        _remove_tree(base)
        root = base / "root"
        root.mkdir(parents=True)
        self.addCleanup(_remove_tree, base)
        _write_verbatim(root, "a.pxl", b"plain")
        _write_verbatim(root, "a.pxl.", b"dot")
        _write_verbatim(root, "b.pxl.", b"b")
        _write_verbatim(root, "C.PXL.", b"c")
        _write_verbatim(root, "parts./leaf.pxl", b"leaf")
        previous = os.getcwd()
        os.chdir(str(base))
        try:
            resolver_ = resolver.FileSystemResolver("root")
            self.assertEqual("root", str(resolver_.root))
            self.assertEqual((resolver.OK, b"dot"), resolver_.fetch("a.pxl."))
            self.assertEqual((resolver.OK, b"plain"), resolver_.fetch("a.pxl"))
            self.assertEqual((resolver.OK, b"b"), resolver_.fetch("b.pxl."))
            self.assertEqual((resolver.CASE_MISMATCH, None), resolver_.fetch("c.pxl."))
            self.assertEqual((resolver.OK, b"leaf"), resolver_.fetch("parts./leaf.pxl"))
        finally:
            os.chdir(previous)


if __name__ == "__main__":
    unittest.main()
