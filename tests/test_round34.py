"""Round-34 regressions: dotted source identity, dotted asset root, huge native bindings."""

import contextlib
import io
import os
import shutil
import subprocess
import sys
import threading
import unittest
import uuid
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
COMPILER = REPO / "compiler" / "python"
if str(COMPILER) not in sys.path:
    sys.path.insert(0, str(COMPILER))

from texel_compiler import PxlError, cli, pxlcompile  # noqa: E402
from texel_compiler.resolver import FileSystemResolver, MemoryResolver, is_directory  # noqa: E402

VB = chr(92) * 2 + chr(63) + chr(92)
WORK = REPO / "tests" / "_tmp"
DOC = ('{"format":"PXL","version":1,"encoding":"char","width":1,"height":1,'
       '"palette":["FFFFFFFF"],"layers":[{"name":"base","blend":"normal",'
       '"ops":[{"op":"fill","slot":1}]}]}')


def _write_dotted(path, payload):
    if os.name == "nt":
        with open(VB + str(path), "wb") as stream:
            stream.write(payload)
    else:
        Path(path).write_bytes(payload)


def _read_dotted(path):
    if os.name == "nt":
        with open(VB + str(path), "rb") as stream:
            return stream.read()
    return Path(path).read_bytes()


def _remove_tree(base):
    if os.name != "nt":
        shutil.rmtree(str(base), ignore_errors=True)
        return
    stack = [VB + str(base)]
    while stack:
        current = stack.pop()
        try:
            names = os.listdir(current)
        except OSError:
            continue
        if not names:
            try:
                os.rmdir(current)
            except OSError:
                pass
            continue
        for name in names:
            child = current + chr(92) + name
            is_dir = False
            try:
                is_dir = bool(os.stat(child).st_mode & 0o040000)
            except OSError:
                continue
            if is_dir:
                stack.append(current)
                stack.append(child)
                break
            try:
                os.unlink(child)
            except OSError:
                pass
        else:
            try:
                os.rmdir(current)
            except OSError:
                pass


class DottedSourceIdentityTest(unittest.TestCase):
    """F45-02：输出/清单不得覆盖 resolver 实际读到的尾点源文件。"""

    def setUp(self):
        if os.name != "nt":
            self.skipTest("尾点文件名只在 Windows NTFS 上有意义")
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r34_dotted_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        self.leaf = self.base / "leaf"
        self.leaf.mkdir()
        (self.leaf / "x.pxl").write_bytes(b"{}")
        self.dotted = self.leaf / "x.pxl."
        _write_dotted(self.dotted, DOC.encode("utf-8"))
        self.addCleanup(_remove_tree, self.base)

    def _run(self, args):
        environment = dict(os.environ)
        environment["PYTHONPATH"] = str(COMPILER)
        environment["PYTHONIOENCODING"] = "utf-8"
        return subprocess.run([sys.executable, "-m", "texel_compiler"] + args,
                              cwd=str(REPO), env=environment,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def test_conflicting_source_uses_actual_read_identity(self):
        resolver = FileSystemResolver(self.leaf)
        compiled = pxlcompile.compile_target("x.pxl.", resolver, {})
        self.assertEqual(VB + str(self.dotted),
                         [item.host_path for item in compiled.dependencies][0])
        self.assertEqual("x.pxl.",
                         pxlcompile.conflicting_source(VB + str(self.dotted), self.leaf,
                                                       compiled.dependencies))
        self.assertIsNone(pxlcompile.conflicting_source(str(self.leaf / "x.pxl"),
                                                        self.leaf, compiled.dependencies))
        # 普通拼写按 Win32 语义指向无点兄弟 x.pxl（不是源文件）；C++ CLI 同样放行。
        self.assertIsNone(pxlcompile.conflicting_source(str(self.dotted), self.leaf,
                                                        compiled.dependencies))

    def test_compile_output_to_dotted_source_is_cli002(self):
        before = _read_dotted(self.dotted)
        completed = self._run(["compile", "x.pxl.", "--asset-root", str(self.leaf),
                              "-o", VB + str(self.dotted)])
        self.assertEqual(2, completed.returncode, completed.stderr)
        self.assertIn(b"CLI002", completed.stderr)
        self.assertEqual(before, _read_dotted(self.dotted), "源文件不得被改写")

    def test_check_deps_to_dotted_source_is_cli002(self):
        before = _read_dotted(self.dotted)
        completed = self._run(["check", "x.pxl.", "--asset-root", str(self.leaf),
                              "--deps", VB + str(self.dotted)])
        self.assertEqual(2, completed.returncode, completed.stderr)
        self.assertIn(b"CLI002", completed.stderr)
        self.assertEqual(before, _read_dotted(self.dotted), "源文件不得被改写")

    def test_plain_spelling_never_touches_the_dotted_source(self):
        before = _read_dotted(self.dotted)
        completed = self._run(["compile", "x.pxl.", "--asset-root", str(self.leaf),
                              "-o", str(self.dotted)])
        self.assertEqual(before, _read_dotted(self.dotted), "带点源文件必须保持原样")
        self.assertNotIn(b"Traceback", completed.stderr)

    def test_legacy_batch_output_to_dotted_input_is_cli002(self):
        before = _read_dotted(self.dotted)
        completed = self._run(["-o", str(self.dotted), str(self.dotted)])
        self.assertEqual(2, completed.returncode, completed.stderr)
        self.assertIn(b"CLI002", completed.stderr)
        self.assertEqual(before, _read_dotted(self.dotted), "源文件不得被改写")


class PlainOutputIdentityTest(unittest.TestCase):
    """F49-01：普通拼写输出落到无点兄弟，不是尾点源文件；无点兄弟不存在时也不得误报 CLI002。"""

    def setUp(self):
        if os.name != "nt":
            self.skipTest("尾点文件名只在 Windows NTFS 上有意义")
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r38_plain_out_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        self.root = self.base / "root"
        self.root.mkdir()
        self.dotted = self.root / "b.pxl."
        _write_dotted(self.dotted, DOC.encode("utf-8"))
        self.addCleanup(_remove_tree, self.base)

    def _run(self, args):
        environment = dict(os.environ)
        environment["PYTHONPATH"] = str(COMPILER)
        environment["PYTHONIOENCODING"] = "utf-8"
        return subprocess.run([sys.executable, "-m", "texel_compiler"] + args,
                              cwd=str(REPO), env=environment,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def test_plain_output_to_dotted_name_creates_sibling(self):
        sibling = self.root / "b.pxl"
        completed = self._run(["compile", "b.pxl.", "--asset-root", str(self.root),
                               "-o", str(sibling)])
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue(sibling.exists(), "普通拼写输出必须落到无点兄弟")
        self.assertEqual(DOC.encode("utf-8"), _read_dotted(self.dotted), "尾点源必须保持原样")

    def test_plain_deps_to_dotted_name_creates_sibling(self):
        sibling = self.root / "b.pxl"
        completed = self._run(["check", "b.pxl.", "--asset-root", str(self.root),
                               "--deps", str(sibling)])
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue(sibling.exists(), "普通拼写 --deps 必须落到无点兄弟")
        self.assertEqual(DOC.encode("utf-8"), _read_dotted(self.dotted), "尾点源必须保持原样")

    def test_plain_output_with_existing_sibling_still_allowed(self):
        sibling = self.root / "b.pxl"
        sibling.write_bytes(b"{}")
        completed = self._run(["compile", "b.pxl.", "--asset-root", str(self.root),
                               "-o", str(sibling)])
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue(sibling.read_bytes().startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertEqual(DOC.encode("utf-8"), _read_dotted(self.dotted), "尾点源必须保持原样")

    # F50-04：上一版测试只传了无点兄弟作为输出，父提交也能通过。这里输出用**普通拼写
    # 本身带尾点**的路径，且无点兄弟不存在——这才是 432684c 误判 CLI002 的形态。
    def test_plain_dotted_output_spelling_creates_sibling(self):
        sibling = self.root / "b.pxl"
        self.assertFalse(sibling.exists())
        completed = self._run(["compile", "b.pxl.", "--asset-root", str(self.root),
                               "-o", str(self.dotted)])
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue(sibling.exists(), "普通尾点输出拼写必须创建无点兄弟")
        self.assertTrue(sibling.read_bytes().startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertEqual(DOC.encode("utf-8"), _read_dotted(self.dotted), "尾点源必须保持原样")

    def test_plain_dotted_deps_spelling_creates_sibling(self):
        sibling = self.root / "b.pxl"
        self.assertFalse(sibling.exists())
        completed = self._run(["check", "b.pxl.", "--asset-root", str(self.root),
                               "--deps", str(self.dotted)])
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue(sibling.exists(), "普通尾点 --deps 拼写必须创建无点兄弟")
        self.assertIn(b"b.pxl.", sibling.read_bytes())
        self.assertEqual(DOC.encode("utf-8"), _read_dotted(self.dotted), "尾点源必须保持原样")

    def test_slash_verbatim_output_to_dotted_source_is_cli002(self):
        # F50-02：//?/ 前缀经 Path() 变成真正的 \\?\ 逐字路径；身份检查必须与发布一致。
        before = _read_dotted(self.dotted)
        slash = "//?/" + self.root.as_posix().replace(chr(92), "/") + "/b.pxl."
        completed = self._run(["compile", "b.pxl.", "--asset-root", str(self.root),
                               "-o", slash])
        self.assertEqual(2, completed.returncode, completed.stderr)
        self.assertIn(b"CLI002", completed.stderr)
        self.assertEqual(before, _read_dotted(self.dotted), "尾点源必须保持原样")

    def test_slash_verbatim_deps_to_dotted_source_is_cli002(self):
        before = _read_dotted(self.dotted)
        slash = "//?/" + self.root.as_posix().replace(chr(92), "/") + "/b.pxl."
        completed = self._run(["check", "b.pxl.", "--asset-root", str(self.root),
                               "--deps", slash])
        self.assertEqual(2, completed.returncode, completed.stderr)
        self.assertIn(b"CLI002", completed.stderr)
        self.assertEqual(before, _read_dotted(self.dotted), "尾点源必须保持原样")


class MidDottedDirectoryIdentityTest(unittest.TestCase):
    """F50-01：中间目录的尾点/空格由宿主解析；身份检查不得逐段 rstrip 造成误判。"""

    def setUp(self):
        if os.name != "nt":
            self.skipTest("尾点多点目录只在 Windows NTFS 上有意义")
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r42_mid_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        self.root = self.base / "root"
        self.root.mkdir()
        os.makedirs(VB + str(self.root / "safe.."))
        _write_dotted(self.root / "safe.." / "entry.pxl", DOC.encode("utf-8"))
        self.addCleanup(_remove_tree, self.base)

    def _run(self, args):
        environment = dict(os.environ)
        environment["PYTHONPATH"] = str(COMPILER)
        environment["PYTHONIOENCODING"] = "utf-8"
        return subprocess.run([sys.executable, "-m", "texel_compiler"] + args,
                              cwd=str(REPO), env=environment,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def test_output_into_safe_dotdot_directory_is_cli002(self):
        # 源是 root/safe../entry.pxl；普通拼写 safe.. 就是它本身，覆盖它必须被拦。
        before = _read_dotted(self.root / "safe.." / "entry.pxl")
        completed = self._run(["compile", "safe../entry.pxl", "--asset-root", str(self.root),
                               "-o", str(self.root / "safe.." / "entry.pxl")])
        self.assertEqual(2, completed.returncode, completed.stderr)
        self.assertIn(b"CLI002", completed.stderr)
        self.assertEqual(before, _read_dotted(self.root / "safe.." / "entry.pxl"),
                         "尾点多点目录中的源不得被改写")

    def test_deps_into_safe_dotdot_directory_is_cli002(self):
        before = _read_dotted(self.root / "safe.." / "entry.pxl")
        completed = self._run(["check", "safe../entry.pxl", "--asset-root", str(self.root),
                               "--deps", str(self.root / "safe.." / "entry.pxl")])
        self.assertEqual(2, completed.returncode, completed.stderr)
        self.assertIn(b"CLI002", completed.stderr)
        self.assertEqual(before, _read_dotted(self.root / "safe.." / "entry.pxl"),
                         "尾点多点目录中的源不得被改写")

    def test_output_to_plain_safe_directory_is_allowed_and_distinct(self):
        # root/safe/entry.pxl 与 root/safe../entry.pxl 是两个不同的文件。
        plain = self.root / "safe"
        plain.mkdir()
        (plain / "entry.pxl").write_bytes(b"{}")
        completed = self._run(["compile", "safe../entry.pxl", "--asset-root", str(self.root),
                               "-o", str(self.root / "safe" / "entry.pxl")])
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue((plain / "entry.pxl").read_bytes().startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertEqual(DOC.encode("utf-8"), _read_dotted(self.root / "safe.." / "entry.pxl"),
                         "另一个目录的源不得被改写")


class DottedSiblingOutputTest(unittest.TestCase):
    """F52-03：首次创建合法 dotted 兄弟目录中的输出不得被误判为覆盖源。"""

    def setUp(self):
        if os.name != "nt":
            self.skipTest("尾点多点目录只在 Windows NTFS 上有意义")
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r52_sib_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        self.root = self.base / "dir"
        self.root.mkdir()
        (self.root / "entry.pxl").write_bytes(DOC.encode("utf-8"))
        self.addCleanup(_remove_tree, self.base)

    def _run(self, args):
        environment = dict(os.environ)
        environment["PYTHONPATH"] = str(COMPILER)
        environment["PYTHONIOENCODING"] = "utf-8"
        return subprocess.run([sys.executable, "-m", "texel_compiler"] + args,
                              cwd=str(REPO), env=environment,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def _check(self, spelling):
        folder = self.base / spelling
        os.mkdir(VB + str(folder))
        dest = folder / "entry.pxl"
        # 输出指向已存在的字面目录 dir.. / dir (尾空格) / dir.. (尾空格) 中尚不存在的 entry.pxl
        completed = self._run(["compile", "entry.pxl", "--asset-root", str(self.root),
                               "-o", str(dest)])
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue(_read_dotted(dest).startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertEqual(DOC.encode("utf-8"), (self.root / "entry.pxl").read_bytes(),
                         "入口源文件必须保持原样")
        os.remove(VB + str(dest))
        completed = self._run(["check", "entry.pxl", "--asset-root", str(self.root),
                               "--deps", str(dest)])
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue(_read_dotted(dest).startswith(b"entry\tpxl\tentry.pxl"))
        self.assertEqual(DOC.encode("utf-8"), (self.root / "entry.pxl").read_bytes())

    def test_first_creation_in_dotted_sibling_stays_allowed(self):
        for spelling in ("dir..", "dir ", "dir.. "):
            self._check(spelling)

    def test_explicit_verbatim_output_keeps_literal_leaf(self):
        # F53-01：显式 \\?\ 输出必须保留逐字语义，不能把缺失的 entry.pxl. 折成
        # 无点的入口源而误拒（与 F50-04 普通拼写方向相反）。
        case = self.base / "verbatim"
        root = case / "root"
        root.mkdir(parents=True)
        entry = root / "entry.pxl"
        entry.write_bytes(DOC.encode("utf-8"))
        # F54-03：输出与入口同父目录；旧实现若剥掉尾点就会命中入口，测试才抓得住回归。
        dest = root / "entry.pxl."
        target = VB + str(dest)
        completed = self._run(["compile", "entry.pxl", "--asset-root", str(root), "-o", target])
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue(_read_dotted(dest).startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertEqual(DOC.encode("utf-8"), entry.read_bytes(), "入口不得被改写")
        os.unlink(target)
        completed = self._run(["check", "entry.pxl", "--asset-root", str(root),
                               "--deps", target])
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue(_read_dotted(dest).startswith(b"entry\tpxl\t"))
        self.assertEqual(DOC.encode("utf-8"), entry.read_bytes(), "入口不得被改写")

    def test_explicit_verbatim_dotted_parent_is_distinct_from_plain_source(self):
        # F53-01：逐字 dir.\entry.pxl 指向字面 dir. 目录；普通 dir\entry.pxl 是入口，
        # 不能预测成同一个文件而误拒。
        case = self.base / "verbdir"
        plain = case / "dir"
        plain.mkdir(parents=True)
        entry = plain / "entry.pxl"
        entry.write_bytes(DOC.encode("utf-8"))
        dotted_dir = case / "dir."
        os.mkdir(VB + str(dotted_dir))
        target = VB + str(dotted_dir) + chr(92) + "entry.pxl"
        completed = self._run(["compile", "entry.pxl", "--asset-root", str(plain), "-o", target])
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue(_read_dotted(dotted_dir / "entry.pxl").startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertEqual(DOC.encode("utf-8"), entry.read_bytes(), "普通入口不得被改写")


class DottedAssetRootTest(unittest.TestCase):
    """F45-03 Python 侧：只有 roots. 存在时，普通/相对拼写都必须认这个目录。"""

    def setUp(self):
        if os.name != "nt":
            self.skipTest("尾点目录只在 Windows NTFS 上有意义")
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r34_root_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        self.root = self.base / "roots."
        os.makedirs(VB + str(self.root))
        _write_dotted(self.root / "a.pxl", DOC.encode("utf-8"))
        self.addCleanup(_remove_tree, self.base)

    def _run(self, args, cwd):
        environment = dict(os.environ)
        environment["PYTHONPATH"] = str(COMPILER)
        environment["PYTHONIOENCODING"] = "utf-8"
        return subprocess.run([sys.executable, "-m", "texel_compiler"] + args,
                              cwd=str(cwd), env=environment,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def test_absolute_plain_dotted_root_compiles(self):
        completed = self._run(["check", "a.pxl", "--asset-root", str(self.root)], REPO)
        self.assertEqual(0, completed.returncode, completed.stderr)

    def test_relative_plain_dotted_root_compiles(self):
        completed = self._run(["check", "a.pxl", "--asset-root", "roots."], self.base)
        self.assertEqual(0, completed.returncode, completed.stderr)

    def test_plain_sibling_is_not_used_when_dotted_root_is_absent(self):
        # F46-04：只有无点兄弟 onlyplain 存在时，--asset-root onlyplain. 不得静默读它。
        plain = self.base / "onlyplain"
        plain.mkdir()
        (plain / "entry.pxl").write_text(DOC, encoding="utf-8")
        self.assertFalse(is_directory(self.base / "onlyplain."))
        self.assertTrue(is_directory(plain))
        self.assertEqual(("MISSING", None),
                         FileSystemResolver(self.base / "onlyplain.").fetch("entry.pxl"))
        completed = self._run(["check", "entry.pxl", "--asset-root", "onlyplain."], self.base)
        self.assertEqual(4, completed.returncode, completed.stderr)
        self.assertIn(b"CLI001", completed.stderr)

    def test_resolver_has_no_instance_level_read_state(self):
        # F46-05：单次读取的宿主路径不得走实例字段，否则共享 resolver 的并发 fetch 会串写。
        resolver = FileSystemResolver(self.root)
        self.assertFalse(hasattr(resolver, "_last_host_path"))


class SharedResolverConcurrencyTest(unittest.TestCase):
    """F46-05：同一 FileSystemResolver 被两个线程交错调用时，host_path 不得串写。"""

    def setUp(self):
        if os.name != "nt":
            self.skipTest("尾点文件名只在 Windows NTFS 上有意义")
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r35_shared_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        self.root = self.base / "root"
        self.root.mkdir()
        (self.root / "entry.pxl").write_bytes(b"plain")
        self.dotted = self.root / "file.pxl."
        _write_dotted(self.dotted, DOC.encode("utf-8"))
        self.addCleanup(_remove_tree, self.base)

    def test_interleaved_fetch_keeps_each_host_path(self):
        resolver = FileSystemResolver(self.root)
        first_entered = threading.Event()
        second_done = threading.Event()
        original_read_bytes = Path.read_bytes
        dotted_suffix = "file.pxl."

        def coordinated_read(path):
            if str(path).endswith(dotted_suffix) and not first_entered.is_set():
                first_entered.set()
                second_done.wait(5)
            return original_read_bytes(path)

        Path.read_bytes = coordinated_read
        results = {}
        errors = []

        def first():
            try:
                results["first"] = resolver.fetch("file.pxl.")
            except BaseException as failure:  # noqa: BLE001
                errors.append(failure)

        def second():
            try:
                first_entered.wait(5)
                results["second"] = resolver.fetch("entry.pxl")
            except BaseException as failure:  # noqa: BLE001
                errors.append(failure)
            finally:
                second_done.set()

        try:
            worker = threading.Thread(target=first)
            worker.start()
            second()
            worker.join(10)
        finally:
            Path.read_bytes = original_read_bytes
        self.assertEqual([], errors)
        self.assertEqual("OK", results["first"][0])
        self.assertEqual("OK", results["second"][0])
        self.assertEqual(VB + str(self.dotted), resolver.host_path("file.pxl."))
        self.assertEqual(VB + str(self.root / "entry.pxl"),
                         resolver.host_path("entry.pxl"))


class NtPrefixedRootTest(unittest.TestCase):
    """F47-01：\\??\\ 前缀的 asset root 不得被再次包装成 \\\\?\\ 拼写。"""

    def setUp(self):
        if os.name != "nt":
            self.skipTest("原生 NT 前缀只在 Windows 上有意义")
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r36_nt_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        self.root = self.base / "root"
        os.makedirs(VB + str(self.root / "safe."))
        os.makedirs(VB + str(self.root / "onlyplain"))
        for path in (self.root / "entry.pxl",
                     self.root / "safe." / "entry.pxl",
                     self.root / "onlyplain" / "entry.pxl"):
            with open(VB + str(path), "wb") as stream:
                stream.write(DOC.encode("utf-8"))
        self.addCleanup(_remove_tree, self.base)

    def _nt(self, path):
        return chr(92) + "??" + chr(92) + str(path)

    def _run(self, args, cwd):
        environment = dict(os.environ)
        environment["PYTHONPATH"] = str(COMPILER)
        environment["PYTHONIOENCODING"] = "utf-8"
        return subprocess.run([sys.executable, "-m", "texel_compiler"] + args,
                              cwd=str(cwd), env=environment,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def test_nt_prefixed_plain_root_compiles(self):
        completed = self._run(["check", "entry.pxl", "--asset-root", self._nt(self.root)], self.base)
        self.assertEqual(0, completed.returncode, completed.stderr)

    def test_nt_prefixed_dotted_root_compiles(self):
        dotted = self._nt(self.root) + chr(92) + "safe."
        completed = self._run(["check", "entry.pxl", "--asset-root", dotted], self.base)
        self.assertEqual(0, completed.returncode, completed.stderr)
        resolver = FileSystemResolver(Path(dotted))
        self.assertEqual("OK", resolver.fetch("entry.pxl")[0])
        self.assertEqual(VB + str(self.root / "safe.") + chr(92) + "entry.pxl",
                         resolver.host_path("entry.pxl"))

    def test_nt_plain_root_reads_trailing_dot_entries(self):
        # F48-02：NT 普通 root 下的尾点文件/尾点目录是合法的，不得因逐段
        # _escapes 与终点 _is_inside 的锚点不一致而被判成 ESCAPE。
        dotted_file = self.root / "leaf.pxl."
        _write_dotted(dotted_file, DOC.encode("utf-8"))
        root = self._nt(self.root)
        for entry in ("entry.pxl", "leaf.pxl.", "safe./entry.pxl"):
            completed = self._run(["check", entry, "--asset-root", root], self.base)
            self.assertEqual(0, completed.returncode,
                             entry + ": " + completed.stderr.decode("utf-8", "replace"))
        resolver = FileSystemResolver(root)
        self.assertEqual("OK", resolver.fetch("leaf.pxl.")[0])
        self.assertEqual("OK", resolver.fetch("safe./entry.pxl")[0])

    def test_nt_prefixed_missing_dotted_root_does_not_fall_back(self):
        dotted = self._nt(self.root) + chr(92) + "onlyplain."
        completed = self._run(["check", "entry.pxl", "--asset-root", dotted], self.base)
        self.assertEqual(4, completed.returncode, completed.stderr)
        self.assertIn(b"CLI001", completed.stderr)
        resolver = FileSystemResolver(Path(dotted))
        self.assertEqual(("MISSING", None), resolver.fetch("entry.pxl"))


    def test_nt_prefixed_output_and_deps_publish_literal_target_without_cwd_side_effects(self):
        # F54-04：原生 NT 前缀输出/清单在构造 Path 前必须统一成 \\?\ 逐字拼写，
        # 否则 staging 会把 \??\ 当相对路径拼到 cwd 下（3.8/3.9）或报 WinError 123（3.12/3.14）。
        work = self.base / "ntout"
        work.mkdir()
        target = self.root / "entry.pxl."
        completed = self._run(["compile", "entry.pxl", "--asset-root", str(self.root),
                               "-o", self._nt(target)], work)
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertTrue(_read_dotted(target).startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertEqual(DOC.encode("utf-8"), (self.root / "entry.pxl").read_bytes())
        self.assertEqual([], sorted(work.iterdir()), "不得在 cwd 下创建 \\??\\ 拼写出的目录树")
        os.unlink(VB + str(target))
        completed = self._run(["check", "entry.pxl", "--asset-root", str(self.root),
                               "--deps", self._nt(target)], work)
        self.assertEqual(0, completed.returncode, completed.stderr)
        self.assertIn(b"entry\tpxl\tentry.pxl", _read_dotted(target))
        self.assertEqual(DOC.encode("utf-8"), (self.root / "entry.pxl").read_bytes())
        self.assertEqual([], sorted(work.iterdir()))

class HugeNativeBindingTest(unittest.TestCase):
    """B-01：原生 int 绑定超过 4300 位时不得泄漏 ValueError。"""

    def _doc(self, used):
        slot = '"$n"' if used else "1"
        return ('{"format":"PXL","version":1,"encoding":"char","width":1,"height":1,'
                '"palette":["FFFFFFFF"],"params":{"n":{"type":"integer"}},'
                '"layers":[{"name":"base","blend":"normal",'
                '"ops":[{"op":"fill","slot":' + slot + '}]}]}')

    def test_used_huge_native_matches_string_binding(self):
        resolver = MemoryResolver({"entry.pxl": self._doc(True).encode("utf-8")})
        native = 10 ** 4300
        text = "1" + "0" * 4300
        with self.assertRaises(PxlError) as from_native:
            pxlcompile.compile_target("entry.pxl", resolver, {"n": native})
        with self.assertRaises(PxlError) as from_text:
            pxlcompile.compile_target("entry.pxl", resolver, {"n": text})
        self.assertEqual("PXL002", from_native.exception.code)
        self.assertEqual(from_text.exception.message, from_native.exception.message)

    def test_unused_huge_native_binding_still_compiles(self):
        resolver = MemoryResolver({"entry.pxl": self._doc(False).encode("utf-8")})
        compiled = pxlcompile.compile_target("entry.pxl", resolver, {"n": 10 ** 4300})
        self.assertEqual(bytes.fromhex("FFFFFFFF"), compiled.rgba)

class HostIdentityFailureTest(unittest.TestCase):
    """F51：身份查询失败必须拒绝写出，不能当作“不冲突”；缺失父目录的 .. 落点也要拦。"""

    def setUp(self):
        WORK.mkdir(parents=True, exist_ok=True)
        self.root = WORK / ("r51_identity_" + uuid.uuid4().hex[:8])
        self.root.mkdir()
        self.entry = self.root / "entry.pxl"
        self.entry.write_bytes(DOC.encode("utf-8"))
        self.addCleanup(_remove_tree, self.root)

    def _inject_stat_failure(self, case):
        import errno as _errno
        from unittest import mock
        from texel_compiler import resolver as resolver_module
        real_os = resolver_module.os
        seen = []

        class HostProxy(object):
            name = os.name

            def __getattr__(self, key):
                return getattr(real_os, key)

            def stat(self, path, *args, **kwargs):
                if sys._getframe(1).f_code.co_name == "host_identity":
                    seen.append(str(path))
                    if case is not None and len(seen) == 1:
                        number = getattr(_errno, case)
                        raise OSError(number, os.strerror(number), path)
                return real_os.stat(path, *args, **kwargs)

        return mock.patch.object(resolver_module, "os", HostProxy()), seen

    def _run_in_process(self, argv):
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            code = cli.main(argv)
        return code, err.getvalue()

    def test_stat_eio_rejects_output_and_deps(self):
        # F51-01：第一次身份 stat 抛 EIO 不是“不存在”。
        for mode, option in (("compile", "-o"), ("check", "--deps")):
            patcher, seen = self._inject_stat_failure("EIO")
            with patcher:
                code, err = self._run_in_process(
                    [mode, "entry.pxl", "--asset-root", str(self.root), option, str(self.entry)])
            self.assertEqual(4, code, err)
            self.assertIn("CLI003", err)
            self.assertNotIn("Traceback", err)
            self.assertTrue(seen, "身份查询必须真的被调用")
            self.assertEqual(DOC.encode("utf-8"), self.entry.read_bytes(), "源文件必须保持原样")
            self.assertEqual(["entry.pxl"], sorted(p.name for p in self.root.iterdir()))

    def test_stat_eacces_rejects_output(self):
        patcher, seen = self._inject_stat_failure("EACCES")
        with patcher:
            code, err = self._run_in_process(
                ["compile", "entry.pxl", "--asset-root", str(self.root), "-o", str(self.entry)])
        self.assertEqual(4, code, err)
        self.assertIn("CLI003", err)
        self.assertEqual(DOC.encode("utf-8"), self.entry.read_bytes())
        self.assertEqual(["entry.pxl"], sorted(p.name for p in self.root.iterdir()))

    def test_conflicting_source_propagates_identity_errors(self):
        # 核心 helper 不再吞异常返回 None（F51-01 根因）。
        from unittest import mock
        from texel_compiler import resolver as resolver_module
        import texel_compiler.pxlcompile as pxlcompile_module

        class Entry(object):
            logical_path = "entry.pxl"
            host_path = str(self.entry)

        def boom(path):
            raise OSError(5, "injected identity failure")

        with mock.patch.object(pxlcompile_module, "host_identity", side_effect=boom):
            with self.assertRaises(OSError):
                pxlcompile.conflicting_source(str(self.entry), self.root, [Entry()])

    def test_identity_failure_is_absent_after_missing_directory(self):
        # F51-03：missing 不存在时 missing/../entry.pxl 首次 stat ENOENT；staging 会创建
        # missing 并把落点送回已有源，因此必须在任何写出前识别为冲突、且不建目录。
        for mode, option in (("compile", "-o"), ("check", "--deps")):
            target = str(self.root) + os.sep + "missing" + os.sep + ".." + os.sep + "entry.pxl"
            code, err = self._run_in_process(
                [mode, "entry.pxl", "--asset-root", str(self.root), option, target])
            self.assertEqual(2, code, err)
            self.assertIn("CLI002", err)
            self.assertEqual(DOC.encode("utf-8"), self.entry.read_bytes(), "源文件必须保持原样")
            self.assertFalse((self.root / "missing").exists(), "拒绝前不得创建 missing 目录")
            self.assertEqual(["entry.pxl"], sorted(p.name for p in self.root.iterdir()))

    def test_trailing_slash_and_dot_spellings_rejected(self):
        # F51-02：发布阶段 Path(candidate) 去掉尾随 / 与 /.，身份探测必须同一规范化。
        base = str(self.root) + os.sep + "entry.pxl"
        for spelling in (base + os.sep, base + os.sep + "."):
            for mode, option in (("compile", "-o"), ("check", "--deps")):
                code, err = self._run_in_process(
                    [mode, "entry.pxl", "--asset-root", str(self.root), option, spelling])
                self.assertEqual(2, code, err)
                self.assertIn("CLI002", err)
                self.assertEqual(DOC.encode("utf-8"), self.entry.read_bytes())
                self.assertEqual(["entry.pxl"], sorted(p.name for p in self.root.iterdir()))



if __name__ == "__main__":
    unittest.main()
