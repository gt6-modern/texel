"""Round-16 P3-13 回归：深歧义目录路径不得耗尽 Python 递归栈。

每段路径同时有精确项与仅 ASCII 大小写不同的折叠兄弟项时，旧实现沿歧义分支递归
（每段约 2 帧 Python 栈）：600 个 a/ 段 + x.pxl（1205 字节，合法逻辑路径）在默认
递归上限 1000 下触发 RecursionError；被 except RuntimeError 吞掉时还会把存在的
精确文件错判成 MISSING。

Windows 路径长度限制不允许真的建 600 层目录，这里用内存目录树替换
FileSystemResolver 依赖的目录枚举 / stat / resolve / read 原语；树的大小为
O(depth)：每层 a 是精确项并继续向下，A 是空的折叠兄弟死路。
"""

import os
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "compiler/python"))

from texel_compiler import resolver  # noqa: E402

DEPTH = 600
VIRTUAL_ROOT = REPO / "tests" / "_tmp" / "virtual_depth" / "root"


class _Entry(object):
    __slots__ = ("name",)

    def __init__(self, name):
        self.name = name


class _Stat(object):
    __slots__ = ("st_mode",)

    def __init__(self, st_mode):
        self.st_mode = st_mode


class VirtualCaseTree(object):
    """大小写敏感的内存目录树（只在字符串上，不碰磁盘）。"""

    def __init__(self, root, depth):
        self.root = root
        self.root_key = str(root)
        self.prefix = self.root_key + os.sep
        self.dirs = {}
        self.files = {}
        self.ids = {}
        self._next_id = 1
        current = root
        self._add_dir(current)
        for _ in range(depth):
            folded = current / "A"
            exact = current / "a"
            self._add_dir(folded)
            self._add_dir(exact)
            current = exact
        self._add_file(current / "x.pxl", b"deep")

    def _add_dir(self, path):
        key = str(path)
        if key in self.dirs:
            return
        self.dirs[key] = []
        self.ids[key] = self._next_id
        self._next_id += 1
        if key != self.root_key:
            parent_key = str(path.parent)
            name = path.name
            if parent_key in self.dirs and name not in self.dirs[parent_key]:
                self.dirs[parent_key].append(name)

    def _add_file(self, path, data):
        key = str(path)
        self.files[key] = data
        self.ids[key] = self._next_id
        self._next_id += 1
        parent_key = str(path.parent)
        if path.name not in self.dirs[parent_key]:
            self.dirs[parent_key].append(path.name)

    def is_virtual(self, path):
        key = str(path)
        return key == self.root_key or key.startswith(self.prefix)

    def identity(self, path):
        return self.ids.get(str(path))


class _VirtualFileSystem(object):
    """在 with 块内把 Path 的目录 / stat / resolve / read 原语接到虚拟树上。"""

    def __init__(self, tree):
        self.tree = tree
        self._patches = []

    def __enter__(self):
        tree = self.tree
        original_iterdir = Path.iterdir
        original_resolve = Path.resolve
        original_stat = Path.stat
        original_lstat = Path.lstat
        original_read_bytes = Path.read_bytes

        def iterdir(path):
            key = str(path)
            if key in tree.dirs:
                return [_Entry(name) for name in tree.dirs[key]]
            if tree.is_virtual(path):
                raise NotADirectoryError(20, "virtual path is not a directory", key)
            return original_iterdir(path)

        def resolve(path, strict=False):
            if tree.is_virtual(path):
                return path
            return original_resolve(path, strict=strict)

        def stat(path):
            key = str(path)
            if key in tree.files:
                return _Stat(0o100644)
            if key in tree.dirs:
                return _Stat(0o040755)
            if tree.is_virtual(path):
                raise FileNotFoundError(2, "no such virtual path", key)
            return original_stat(path)

        def lstat(path):
            key = str(path)
            if key in tree.files:
                return _Stat(0o100644)
            if key in tree.dirs:
                return _Stat(0o040755)
            if tree.is_virtual(path):
                raise FileNotFoundError(2, "no such virtual path", key)
            return original_lstat(path)

        def read_bytes(path):
            key = str(path)
            if key in tree.files:
                return tree.files[key]
            if tree.is_virtual(path):
                raise FileNotFoundError(2, "no such virtual file", key)
            return original_read_bytes(path)

        self._patches = [
            patch.object(Path, "iterdir", iterdir),
            patch.object(Path, "resolve", resolve),
            patch.object(Path, "stat", stat),
            patch.object(Path, "lstat", lstat),
            patch.object(Path, "read_bytes", read_bytes),
        ]
        for item in self._patches:
            item.start()
        return self

    def __exit__(self, exc_type, exc_value, traceback):
        for item in reversed(self._patches):
            item.stop()
        self._patches = []
        return False


class _VirtualResolver(resolver.FileSystemResolver):
    """目录身份取自虚拟树，避免对不存在的长路径调用 os.stat。"""

    def __init__(self, root, tree):
        resolver.FileSystemResolver.__init__(self, root)
        self._tree = tree

    def _directory_identity(self, path):
        return self._tree.identity(path)


class DeepAmbiguousDirectoryTest(unittest.TestCase):
    def _fetch(self, logical):
        tree = VirtualCaseTree(VIRTUAL_ROOT, DEPTH)
        with _VirtualFileSystem(tree):
            return _VirtualResolver(VIRTUAL_ROOT, tree).fetch(logical)

    def test_exact_path_600_segments_deep_is_ok(self):
        logical = ("a/" * DEPTH) + "x.pxl"
        self.assertEqual(1205, len(logical))
        status, data = self._fetch(logical)
        self.assertEqual(resolver.OK, status)
        self.assertEqual(b"deep", data)

    def test_missing_leaf_600_segments_deep_is_missing(self):
        status, data = self._fetch(("a/" * DEPTH) + "absent.pxl")
        self.assertEqual(resolver.MISSING, status)
        self.assertIsNone(data)

    def test_folded_leaf_only_600_segments_deep_is_case_mismatch(self):
        status, data = self._fetch(("a/" * DEPTH) + "X.pxl")
        self.assertEqual(resolver.CASE_MISMATCH, status)
        self.assertIsNone(data)

    def test_empty_exact_sibling_at_depth_does_not_hide_folded_chain(self):
        logical = ("a/" * 300) + "A/" + ("a/" * 299) + "x.pxl"
        status, data = self._fetch(logical)
        self.assertEqual(resolver.CASE_MISMATCH, status)
        self.assertIsNone(data)


if __name__ == "__main__":
    unittest.main()
