"""Round-9 review regressions: Win32 parent/NT prefix publishing, Java dotted conflict,
C++ conformance profile selection, v1 reference oracle verbatim reads."""

import hashlib
import json
import os
import shutil
import subprocess
import sys
import unittest
import uuid
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
WORK = REPO / "tests" / "_tmp"
VB = chr(92) * 2 + chr(63) + chr(92)
NT = chr(92) + "??" + chr(92)
CANDIDATES = (
    REPO / "build" / "cpp" / "Release" / "texel-compiler-cpp.exe",
    REPO / "build" / "cpp" / "texel-compiler-cpp.exe",
    REPO / "build" / "cpp" / "Release" / "texel-compiler-cpp",
    REPO / "build" / "cpp" / "texel-compiler-cpp",
)
ENTRY = ('{"format":"PXL","version":1,"encoding":"char","width":1,"height":1,'
         '"palette":["FF0000FF"],"layers":[{"name":"base","blend":"normal",'
         '"ops":[{"op":"fill","slot":1}]}]}')


def _write_verbatim(path, payload):
    with open(VB + str(path), "wb") as stream:
        stream.write(payload)


def _read_verbatim(path):
    with open(VB + str(path), "rb") as stream:
        return stream.read()


def _remove_tree(base):
    if os.name != "nt":
        # POSIX 上 VB 前缀不存在；rmtree 不跟随符号链接，能安全清理 junction-like 目录链接。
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


def _find_cpp_cli():
    override = os.environ.get("TEXEL_CPP_CLI")
    for candidate in ([Path(override)] if override else []) + list(CANDIDATES):
        if candidate.is_file():
            return candidate
    return None


class CppParentAndVerbatimTest(unittest.TestCase):
    """R9-1/R9-2: dotted intermediate directories and native NT prefixes publish where Win32
    actually resolves the full target, never into a sibling directory or sibling file."""

    def setUp(self):
        if os.name != "nt":
            self.skipTest("Win32 尾点/尾空格目录与 verbatim 前缀只在 Windows 有意义")
        self.cli = _find_cpp_cli()
        if self.cli is None:
            self.skipTest("texel-compiler-cpp 未构建")
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r9_cpp_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        self.root = self.base / "root"
        self.root.mkdir()
        (self.root / "entry.pxl").write_text(ENTRY, encoding="utf-8")
        self.addCleanup(_remove_tree, self.base)

    def _run(self, args):
        return subprocess.run([str(self.cli)] + args,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def test_dotted_intermediate_directory_is_not_redirected_to_sibling(self):
        # R9-1: Win32 把 dir..\out.png 的 dir.. 当字面中间目录；旧实现用 parent_path()
        # 单独打开 dir..，命中无点的 dir，把产物写进兄弟目录。
        os.mkdir(VB + str(self.base / "dir"))
        # 只挑 Win32 在中间分量位置保留原名、而在单独打开父目录时会被削成 dir 的拼写。
        names = ["dir..", "dir.. ", "dir "]
        for name in names:
            os.mkdir(VB + str(self.base / name))
        for index, name in enumerate(names):
            for option in ("-o", "--deps"):
                leaf = "p%d-%s.file" % (index, "compile" if option == "-o" else "check")
                target = self.base / name / leaf
                sibling = self.base / "dir" / leaf
                _write_verbatim(target, b"dotted data")
                _write_verbatim(sibling, b"sibling data")
                mode, opt = ("compile", "-o") if option == "-o" else ("check", "--deps")
                completed = self._run([mode, "entry.pxl", "--asset-root", str(self.root),
                                       opt, str(target)])
                self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
                data = _read_verbatim(target)
                if opt == "-o":
                    self.assertTrue(data.startswith(b"\x89PNG\r\n\x1a\n"))
                else:
                    self.assertIn(b"entry\tpxl\tentry.pxl", data)
                self.assertEqual(b"sibling data", _read_verbatim(sibling),
                                 name + " / " + opt + ": 兄弟目录不得被改写")

    def test_missing_dotted_parent_is_created_literally(self):
        # R9-1 建目录侧：dir.. 不存在时，必须建出字面的 dir.. 目录而不是无点 dir。
        out = self.base / "fresh.." / "out.png"
        completed = self._run(["compile", "entry.pxl", "--asset-root", str(self.root),
                               "-o", str(out)])
        self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertTrue(_read_verbatim(out).startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertFalse((self.base / "fresh").exists(), "不得创建无点的兄弟目录")
        self.assertIn("fresh..", os.listdir(VB + str(self.base)))

    def test_drive_relative_output_stays_in_current_directory(self):
        # F52-02: E:review.png 的父路径 E: 是该盘的当前目录；补分隔符会变成 E:\ 卷根。
        for option in ("-o", "--deps"):
            work = self.base / ("drive-" + ("out" if option == "-o" else "deps"))
            work.mkdir()
            drive = os.path.splitdrive(str(work))[0]
            target = drive + "review" + (".png" if option == "-o" else ".tsv")
            mode, opt = ("compile", "-o") if option == "-o" else ("check", "--deps")
            completed = subprocess.run(
                [str(self.cli), mode, "entry.pxl", "--asset-root", str(self.root),
                 opt, target], cwd=str(work), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
            written = work / ("review" + (".png" if option == "-o" else ".tsv"))
            self.assertTrue(written.is_file(), option + ": 盘符相对输出必须落在该盘当前目录")
            if option == "-o":
                self.assertTrue(written.read_bytes().startswith(b"\x89PNG\r\n\x1a\n"))
            else:
                self.assertIn(b"entry\tpxl\tentry.pxl", written.read_bytes())

    def test_native_nt_prefix_keeps_trailing_dot_leaf(self):
        # R9-2: \??\ 与 \\?\ 同为逐字命名空间；旧实现只认 \\?\，把 out.png. 剥成
        # out.png，Win32 打开带点文件、C++ 却改写无点兄弟。
        for option in ("-o", "--deps"):
            stem = "nt-" + ("out" if option == "-o" else "deps")
            dotted = self.base / (stem + ".file.")
            sibling = self.base / (stem + ".file")
            _write_verbatim(dotted, b"dotted data")
            _write_verbatim(sibling, b"sibling data")
            mode, opt = ("compile", "-o") if option == "-o" else ("check", "--deps")
            completed = self._run([mode, "entry.pxl", "--asset-root", str(self.root),
                                   opt, NT + str(dotted)])
            self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
            data = _read_verbatim(dotted)
            if opt == "-o":
                self.assertTrue(data.startswith(b"\x89PNG\r\n\x1a\n"), option)
            else:
                self.assertIn(b"entry\tpxl\tentry.pxl", data)
            self.assertEqual(b"sibling data", _read_verbatim(sibling),
                             option + ": 无点兄弟不得被改写")

    def test_distinct_dotted_and_plain_directories_are_not_same_target(self):
        # R10-03：同时存在 dir 与 dir..（或尾空格目录）时，中间分量按字面目录解析；
        # 双产物 -o dir..\a --deps dir\a 是两个不同文件，不得误报 CLI002。
        for name in ("dir..", "dir "):
            with self.subTest(name=name):
                folder = self.base / ("pair-" + str(len(name)) + str(ord(name[-1])))
                folder.mkdir()
                plain = folder / "dir"
                plain.mkdir()
                os.mkdir(VB + str(folder / name))
                first = folder / name / "a"
                second = plain / "a"
                completed = self._run(["compile", "entry.pxl", "--asset-root", str(self.root),
                                       "-o", str(first), "--deps", str(second)])
                self.assertEqual(0, completed.returncode,
                                 completed.stderr.decode("utf-8", "replace"))
                self.assertTrue(_read_verbatim(first).startswith(b"\x89PNG\r\n\x1a\n"))
                self.assertTrue(_read_verbatim(second).startswith(b"entry\tpxl\tentry.pxl"))
                self.assertFalse(os.path.samefile(str(first), str(second)))

    def test_literal_dotted_output_is_not_confused_with_plain_source(self):
        # R10-03 源冲突方向：源在普通 dir\entry.pxl，输出是字面 dir..\entry.pxl（或尾空格
        # 目录）时必须成功写进字面目录，不能把中间目录折成 dir 误报与源相同。
        for name in ("dir..", "dir "):
            for mode, opt in (("compile", "-o"), ("check", "--deps")):
                with self.subTest(name=name, mode=mode):
                    folder = self.base / ("src-" + str(len(name)) + str(ord(name[-1])) + mode)
                    folder.mkdir()
                    plain = folder / "dir"
                    plain.mkdir()
                    source = plain / "entry.pxl"
                    source.write_text(ENTRY, encoding="utf-8")
                    os.mkdir(VB + str(folder / name))
                    target = folder / name / "entry.pxl"
                    _write_verbatim(target, b"old")
                    completed = self._run([mode, "entry.pxl", "--asset-root", str(plain),
                                           opt, str(target)])
                    self.assertEqual(0, completed.returncode,
                                     completed.stderr.decode("utf-8", "replace"))
                    self.assertEqual(ENTRY, source.read_text(encoding="utf-8"),
                                     "普通目录里的源不得被改写")
                    data = _read_verbatim(target)
                    if opt == "-o":
                        self.assertTrue(data.startswith(b"\x89PNG\r\n\x1a\n"))
                    else:
                        self.assertTrue(data.startswith(b"entry\tpxl\tentry.pxl"))

    def test_slash_verbatim_prefix_publishes_output_and_manifest(self):
        # R10-04：//?/E:/... 形式的扩展前缀必须与 \\?\ 同等处理，已存在父目录不得报
        # Access denied；缺失父目录也要能创建。
        for missing in (False, True):
            for mode, opt in (("compile", "-o"), ("check", "--deps")):
                with self.subTest(missing=missing, mode=mode):
                    folder = self.base / ("slash-" + str(missing) + mode)
                    folder.mkdir()
                    parent = folder / "fresh" if missing else folder
                    target = parent / ("out.png" if mode == "compile" else "deps.tsv")
                    request = "//?/" + target.as_posix()
                    completed = self._run([mode, "entry.pxl", "--asset-root", str(self.root),
                                           opt, request])
                    self.assertEqual(0, completed.returncode,
                                     completed.stderr.decode("utf-8", "replace"))
                    data = target.read_bytes()
                    if mode == "compile":
                        self.assertTrue(data.startswith(b"\x89PNG\r\n\x1a\n"))
                    else:
                        self.assertTrue(data.startswith(b"entry\tpxl\tentry.pxl"))

    def test_slash_verbatim_prefix_keeps_trailing_dot_and_missing_dotted_parent(self):
        # R11-01：//?/ 只在建目录时被识别，会让带尾点的输出走普通 Win32 规范化：
        # 写进无点兄弟，或把缺失的 fresh.. 建成 fresh。入口统一规范化为 \\?\ 后，
        # 所有身份判定、锁与发布都保持逐字语义。
        for option, leaf in (("-o", "slash-out.file."), ("--deps", "slash-deps.file.")):
            with self.subTest(option=option):
                dotted = self.base / leaf
                sibling = self.base / leaf[:-1]
                _write_verbatim(dotted, b"dotted data")
                _write_verbatim(sibling, b"sibling data")
                request = "//?/" + dotted.as_posix()
                mode, opt = ("compile", "-o") if option == "-o" else ("check", "--deps")
                completed = self._run([mode, "entry.pxl", "--asset-root", str(self.root),
                                       opt, request])
                self.assertEqual(0, completed.returncode,
                                 completed.stderr.decode("utf-8", "replace"))
                data = _read_verbatim(dotted)
                if opt == "-o":
                    self.assertTrue(data.startswith(b"\x89PNG\r\n\x1a\n"))
                else:
                    self.assertTrue(data.startswith(b"entry\tpxl\tentry.pxl"))
                self.assertEqual(b"sibling data", _read_verbatim(sibling),
                                 option + ": //?/ 不得改写无点兄弟")
        out = self.base / "slashfresh.." / "out.png"
        completed = self._run(["compile", "entry.pxl", "--asset-root", str(self.root),
                               "-o", "//?/" + out.as_posix()])
        self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertTrue(_read_verbatim(out).startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertFalse((self.base / "slashfresh").exists(), "不得创建无点兄弟目录")
        self.assertIn("slashfresh..", os.listdir(VB + str(self.base)))

    def test_slash_verbatim_prefix_conflicts_with_literal_dotted_asset(self):
        # R11-01：逐字输出 //?/.../paint.pxl. 就是字面素材 paint.pxl. 本身；入口规范化后
        # 必须与 \\?\ 一样报 CLI002，不能折成无点兄弟并静默发布。
        doc = {"format": "PXL", "version": 1, "encoding": "char", "width": 1, "height": 1,
               "palette": ["FF0000FF"],
               "layers": [{"name": "base", "blend": "normal",
                           "ops": [{"op": "fill", "slot": 1}]}]}
        entry = dict(doc, assets={"paint": {"kind": "pxl", "path": "paint.pxl."}},
                     layers=[{"name": "base", "blend": "normal",
                              "ops": [{"op": "stamp", "asset": "paint", "x": 0, "y": 0}]}])
        for mode, opt in (("compile", "-o"), ("check", "--deps")):
            with self.subTest(mode=mode):
                folder = self.base / ("slash-conflict-" + mode)
                folder.mkdir()
                (folder / "entry.pxl").write_text(json.dumps(entry), encoding="utf-8")
                _write_verbatim(folder / "paint.pxl.", json.dumps(doc).encode("utf-8"))
                request = "//?/" + (folder / "paint.pxl.").as_posix()
                completed = self._run([mode, "entry.pxl", "--asset-root", str(folder),
                                       opt, request])
                self.assertEqual(2, completed.returncode,
                                 completed.stderr.decode("utf-8", "replace"))
                self.assertIn(b"CLI002", completed.stderr)
                self.assertFalse((folder / "paint.pxl").exists(),
                                 "逐字源冲突不得写出无点兄弟")
                self.assertTrue(_read_verbatim(folder / "paint.pxl.").startswith(b"{\"format\""))

    def test_verbatim_missing_prefix_before_dotdot_conflicts_without_creating_dir(self):
        # R11-02（Windows 逐字路径对称面）：staging 会创建缺失的 missing 目录，所以
        # \\?\...\missing\..\entry.pxl 指向源本身；必须在建目录/加锁之前判为 CLI002。
        for mode, opt in (("compile", "-o"), ("check", "--deps")):
            with self.subTest(mode=mode):
                folder = self.base / ("vb-missing-" + mode)
                folder.mkdir()
                (folder / "entry.pxl").write_text(ENTRY, encoding="utf-8")
                request = VB + str(folder / "missing" / ".." / "entry.pxl")
                completed = self._run([mode, "entry.pxl", "--asset-root", str(folder),
                                       opt, request])
                self.assertEqual(2, completed.returncode,
                                 completed.stderr.decode("utf-8", "replace"))
                self.assertIn(b"CLI002", completed.stderr)
                self.assertFalse((folder / "missing").exists(),
                                 "源冲突必须在建目录之前报出")
                self.assertEqual([], list(folder.glob(".texel-lock.*")))
                self.assertEqual(ENTRY, (folder / "entry.pxl").read_text(encoding="utf-8"))

    def test_verbatim_missing_dir_dotdot_pops_existing_parent(self):
        # R11 复审 P3：sub 已存在、a 缺失时，sub\a\..\..\entry.pxl 的第二个 .. 还要越过
        # 已存在的 sub，最终落到源文件本身；必须在建目录/加锁前判为 CLI002（与 Python 一致）。
        for mode, opt in (("compile", "-o"), ("check", "--deps")):
            with self.subTest(mode=mode):
                folder = self.base / ("vb-cross-" + mode)
                (folder / "sub").mkdir(parents=True)
                (folder / "entry.pxl").write_text(ENTRY, encoding="utf-8")
                request = VB + str(folder / "sub" / "a" / ".." / ".." / "entry.pxl")
                completed = self._run([mode, "entry.pxl", "--asset-root", str(folder),
                                       opt, request])
                self.assertEqual(2, completed.returncode,
                                 completed.stderr.decode("utf-8", "replace"))
                self.assertIn(b"CLI002", completed.stderr)
                self.assertFalse((folder / "sub" / "a").exists(),
                                 "源冲突必须在建目录之前报出")
                self.assertEqual([], list(folder.rglob(".texel-lock.*")))
                self.assertEqual(ENTRY, (folder / "entry.pxl").read_text(encoding="utf-8"))


class CppPosixLinkDotDotTest(unittest.TestCase):
    """R10-02: POSIX resolves an existing directory link before applying a following `..`."""

    def setUp(self):
        if os.name == "nt":
            self.skipTest("POSIX 先解析目录链接再处理 .. 的语义在 Windows 上不适用")
        self.cli = _find_cpp_cli()
        if self.cli is None:
            self.skipTest("texel-compiler-cpp 未构建")
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r10_posix_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        (self.base / "tree" / "child").mkdir(parents=True)
        try:
            (self.base / "link").symlink_to("tree/child", target_is_directory=True)
        except (OSError, NotImplementedError) as failure:
            self.skipTest("无法创建目录符号链接: " + str(failure))
        (self.base / "entry.pxl").write_text(ENTRY, encoding="utf-8")
        self.addCleanup(_remove_tree, self.base)

    def _run(self, args):
        return subprocess.run([str(self.cli)] + args, cwd=str(self.base),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def test_link_dotdot_output_and_manifest_resolve_through_link(self):
        for mode, opt in (("compile", "-o"), ("check", "--deps")):
            target = self.base / "tree" / "entry.pxl"
            if target.exists():
                target.unlink()
            completed = self._run([mode, "entry.pxl", "--asset-root", ".", opt,
                                   "link/../entry.pxl"])
            self.assertEqual(0, completed.returncode,
                             completed.stderr.decode("utf-8", "replace"))
            data = target.read_bytes()
            if mode == "compile":
                self.assertTrue(data.startswith(b"\x89PNG\r\n\x1a\n"))
            else:
                self.assertTrue(data.startswith(b"entry\tpxl\tentry.pxl"))
            self.assertEqual(ENTRY, (self.base / "entry.pxl").read_text(encoding="utf-8"),
                             "真实入口源文件必须保持原样")

    def test_link_dotdot_dual_outputs_are_distinct(self):
        completed = self._run(["compile", "entry.pxl", "--asset-root", ".",
                               "-o", "link/../pair.png", "--deps", "pair.png"])
        self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertTrue((self.base / "tree" / "pair.png").read_bytes()
                        .startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertTrue((self.base / "pair.png").read_bytes()
                        .startswith(b"entry\tpxl\tentry.pxl"))

    def _lock_files(self):
        found = []
        for root, _dirs, files in os.walk(str(self.base), followlinks=False):
            for name in files:
                if name.startswith(".texel-lock."):
                    found.append(os.path.join(root, name))
        return found

    def test_missing_prefix_before_dotdot_conflicts_without_side_effects(self):
        # R11-02：staging 会把缺失的 missing 建成目录，所以 missing/../entry.pxl 的
        # 实际落点是仓库根的 entry.pxl；必须在建目录和加锁之前判为源冲突。
        for mode, opt in (("compile", "-o"), ("check", "--deps")):
            with self.subTest(mode=mode):
                completed = self._run([mode, "entry.pxl", "--asset-root", ".",
                                       opt, "missing/../entry.pxl"])
                self.assertEqual(2, completed.returncode,
                                 completed.stderr.decode("utf-8", "replace"))
                self.assertIn(b"CLI002", completed.stderr)
                self.assertFalse((self.base / "missing").exists())
                self.assertEqual([], self._lock_files())
                self.assertEqual(ENTRY, (self.base / "entry.pxl").read_text(encoding="utf-8"))

    def test_missing_prefix_before_dotdot_predicts_dual_and_nested_targets(self):
        completed = self._run(["compile", "entry.pxl", "--asset-root", ".",
                               "-o", "missing/../out.png", "--deps", "out.png"])
        self.assertEqual(2, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertIn(b"CLI002", completed.stderr)
        self.assertFalse((self.base / "missing").exists())
        self.assertFalse((self.base / "out.png").exists())
        self.assertEqual([], self._lock_files())
        (self.base / "out").mkdir()
        completed = self._run(["compile", "entry.pxl", "--asset-root", ".",
                               "-o", "out/a.png",
                               "--deps", "missing/../out/a.png/b.tsv"])
        self.assertEqual(4, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertIn(b"CLI003", completed.stderr)
        self.assertFalse((self.base / "missing").exists())
        self.assertFalse((self.base / "out" / "a.png").exists())
        self.assertEqual([], self._lock_files())

    def test_missing_prefix_dotdot_still_publishes_distinct_target(self):
        completed = self._run(["compile", "entry.pxl", "--asset-root", ".",
                               "-o", "missing/../valid.png"])
        self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertTrue((self.base / "valid.png").read_bytes()
                        .startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertEqual(ENTRY, (self.base / "entry.pxl").read_text(encoding="utf-8"))


class CppConformanceProfileSelectionTest(unittest.TestCase):
    """R9-4: profile mode follows spec/conformance/tools/profile_select.py semantics."""

    def setUp(self):
        self.tmp = WORK / ("r9_profile_" + uuid.uuid4().hex[:8])
        (self.tmp / "cases").mkdir(parents=True)
        (self.tmp / "v1" / "cases").mkdir(parents=True)
        self.addCleanup(shutil.rmtree, str(self.tmp), True)

    def _write_case(self, name):
        case = self.tmp / "v1" / "cases" / name
        case.mkdir()
        (case / "entry.pxl").write_text(ENTRY, encoding="utf-8")

    def _run_runner(self):
        return subprocess.run(
            [sys.executable, str(REPO / "compiler" / "cpp" / "tools" / "conformance.py"),
             "--conformance-dir", str(self.tmp), "--profile", "pxl-v1", "--list"],
            cwd=str(REPO), stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def _index(self, case_names):
        lines = ["case\tform\tdefect\texpected\tnotes"]
        for name in case_names:
            lines.append(name + "\tsingle\t-\tentry.pxl,pixels\tn")
        (self.tmp / "v1" / "CASES.tsv").write_text("\n".join(lines) + "\n", encoding="utf-8")

    def test_orphan_directory_not_registered_in_index_is_not_selected(self):
        self._index(["single-fill-4x4"])
        self._write_case("single-fill-4x4")
        self._write_case("orphan-copy")
        (self.tmp / "profiles.tsv").write_text("pxl-v1\tcomponents\tinclude_all\t-\n",
                                               encoding="utf-8")
        completed = self._run_runner()
        self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertTrue(completed.stdout.decode("utf-8").strip().startswith("total 1 {"),
                        completed.stdout)

    def test_selected_suite_without_index_is_rejected(self):
        self._write_case("single-fill-4x4")
        (self.tmp / "profiles.tsv").write_text(
            "pxl-v1\tcomponents\tinclude_all\t-\npxl-v1\tbase\tinclude_all\t-\n",
            encoding="utf-8")
        completed = self._run_runner()
        self.assertNotEqual(0, completed.returncode)
        self.assertNotIn(b"passed 1", completed.stdout)

    def test_other_profile_rows_do_not_affect_selected_profile(self):
        # F52-08: 别的档案里写了非法 suite 不能连累当前档案（公共选择器同样先过滤档案名）。
        self._index(["single-fill-4x4"])
        self._write_case("single-fill-4x4")
        (self.tmp / "profiles.tsv").write_text(
            "pxl-v1\tcomponents\tinclude_all\t-\nother\tv1\tinclude_all\t-\n",
            encoding="utf-8")
        completed = self._run_runner()
        self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertTrue(completed.stdout.decode("utf-8").strip().startswith("total 1 {"),
                        completed.stdout)

    def test_unknown_v1_suite_alias_is_rejected(self):
        self._index(["single-fill-4x4"])
        self._write_case("single-fill-4x4")
        (self.tmp / "profiles.tsv").write_text("pxl-v1\tv1\tinclude_all\t-\n",
                                               encoding="utf-8")
        completed = self._run_runner()
        self.assertNotEqual(0, completed.returncode)
        self.assertNotIn(b"passed 1", completed.stdout)

    def test_whitespace_around_profile_name_is_stripped_before_filter(self):
        # F53-03：与 profile_select 一致先 strip 各列；" pxl-v1" 属于当前档案，其非法
        # suite/action 必须被拒绝，不能当成别的档案跳过。
        self._index(["single-fill-4x4"])
        self._write_case("single-fill-4x4")
        for second in (" pxl-v1\tv1\tinclude_all\t-\n",
                       "pxl-v1 \tcomponents\tINVALID\t-\n"):
            (self.tmp / "profiles.tsv").write_text(
                "pxl-v1\tcomponents\tinclude_all\t-\n" + second, encoding="utf-8")
            completed = self._run_runner()
            self.assertNotEqual(0, completed.returncode, second)
            self.assertNotIn(b"passed 1", completed.stdout)


    def test_non_lf_separator_after_indented_comment_does_not_swallow_rows(self):
        # F54-01：splitlines() 对齐公共选择器；\u2028/\x0c 后的有效行不能被缩进注释吞掉。
        self._index(["red", "blue"])
        self._write_case("red")
        self._write_case("blue")
        (self.tmp / "profiles.tsv").write_text(
            "pxl-v1\tcomponents\tinclude\tred\n"
            "\t# note\u2028pxl-v1\tcomponents\tinclude\tblue\n",
            encoding="utf-8")
        completed = self._run_runner()
        self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertTrue(completed.stdout.decode("utf-8").strip().startswith("total 2 {"),
                        completed.stdout)
        # 非法结构（\x0c 不是单元格分隔符）不能被当成四列通过。
        (self.tmp / "profiles.tsv").write_text(
            "pxl-v1\t\x0ccomponents\tinclude_all\t-\n", encoding="utf-8")
        completed = self._run_runner()
        self.assertNotEqual(0, completed.returncode, "\x0c 不得被当作 tab 分隔符")
    def test_empty_base_suite_during_include_all_is_allowed(self):
        # R10-07：公共选择器的 include_all 只是把该 suite 索引里的用例加入集合；索引文件
        # 存在但只有表头（空套件）不报错。缺索引仍必须拒绝（见上一条用例）。
        (self.tmp / "CASES.tsv").write_text("case\tform\tdefect\texpected\tnotes\n", encoding="utf-8")
        self._index(["single-fill-4x4"])
        self._write_case("single-fill-4x4")
        (self.tmp / "profiles.tsv").write_text(
            "pxl-v1\tcomponents\tinclude_all\t-\npxl-v1\tbase\tinclude_all\t-\n",
            encoding="utf-8")
        completed = self._run_runner()
        self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertTrue(completed.stdout.decode("utf-8").strip().startswith("total 1 {"),
                        completed.stdout)


class V1OracleDottedAssetTest(unittest.TestCase):
    """R9-5: the reference oracle must read the exact directory entry named by the document."""

    def test_dotted_asset_is_not_read_as_plain_sibling(self):
        if os.name != "nt":
            self.skipTest("尾点文件只在 Windows NTFS 上有意义")
        sys.path.insert(0, str(REPO / "spec" / "conformance" / "v1" / "tools"))
        sys.path.insert(0, str(REPO / "spec" / "conformance" / "tools"))
        import compiler_render_ref as oracle
        WORK.mkdir(parents=True, exist_ok=True)
        base = WORK / ("r9_oracle_" + uuid.uuid4().hex[:8])
        base.mkdir()
        self.addCleanup(_remove_tree, base)
        doc = {"format": "PXL", "version": 1, "width": 1, "height": 1, "encoding": "char",
               "palette": ["FF0000FF"],
               "layers": [{"name": "base", "blend": "normal", "ops": [{"op": "fill", "slot": 1}]}]}
        _write_verbatim(base / "paint.pxl.", json.dumps(doc).encode("utf-8"))
        blue = dict(doc, palette=["0000FFFF"])
        (base / "paint.pxl").write_text(json.dumps(blue), encoding="utf-8")
        entry = dict(doc, assets={"paint": {"kind": "pxl", "path": "paint.pxl."}},
                     layers=[{"name": "base", "blend": "normal",
                              "ops": [{"op": "stamp", "asset": "paint", "x": 0, "y": 0}]}])
        (base / "entry.pxl").write_text(json.dumps(entry), encoding="utf-8")
        rendered = oracle.render_entry(base)
        self.assertEqual("ff0000ff", rendered[2].hex(), "oracle 必须读带点素材（红），不是蓝色兄弟")

    def test_dotted_intermediate_directory_is_enumerated_verbatim(self):
        # F52-05: 目录枚举必须与类型判断/读取用同一个逐字宿主拼写。
        if os.name != "nt":
            self.skipTest("尾点目录只在 Windows NTFS 上有意义")
        sys.path.insert(0, str(REPO / "spec" / "conformance" / "v1" / "tools"))
        sys.path.insert(0, str(REPO / "spec" / "conformance" / "tools"))
        import compiler_render_ref as oracle
        WORK.mkdir(parents=True, exist_ok=True)
        base = WORK / ("r9_oracledir_" + uuid.uuid4().hex[:8])
        base.mkdir()
        self.addCleanup(_remove_tree, base)
        doc = {"format": "PXL", "version": 1, "width": 1, "height": 1, "encoding": "char",
               "palette": ["FF0000FF"],
               "layers": [{"name": "base", "blend": "normal", "ops": [{"op": "fill", "slot": 1}]}]}
        (base / "dir").mkdir()          # 无点兄弟目录存在但为空，制造误读条件
        os.mkdir(VB + str(base / "dir."))
        _write_verbatim(base / "dir." / "paint.pxl", json.dumps(doc).encode("utf-8"))
        entry = dict(doc, assets={"paint": {"kind": "pxl", "path": "dir./paint.pxl"}},
                     layers=[{"name": "base", "blend": "normal",
                              "ops": [{"op": "stamp", "asset": "paint", "x": 0, "y": 0}]}])
        (base / "entry.pxl").write_text(json.dumps(entry), encoding="utf-8")
        rendered = oracle.render_entry(base)
        self.assertEqual("ff0000ff", rendered[2].hex(), "oracle 必须枚举字面 dir. 并读其中素材")

    def test_relative_and_drive_root_relative_base_are_accepted(self):
        # F52-06: 合法相对基目录、含结构性 .. 的绝对路径、盘符根相对路径都必须可用。
        if os.name != "nt":
            self.skipTest("盘符根相对路径只在 Windows 上有意义")
        sys.path.insert(0, str(REPO / "spec" / "conformance" / "v1" / "tools"))
        sys.path.insert(0, str(REPO / "spec" / "conformance" / "tools"))
        import compiler_render_ref as oracle
        WORK.mkdir(parents=True, exist_ok=True)
        base = WORK / ("r9_oraclerel_" + uuid.uuid4().hex[:8])
        (base / "sub").mkdir(parents=True)
        self.addCleanup(_remove_tree, base)
        (base / "entry.pxl").write_text(ENTRY, encoding="utf-8")
        previous = os.getcwd()
        os.chdir(str(base / "sub"))
        try:
            rendered = oracle.render_entry("..")
            self.assertEqual("ff0000ff", rendered[2].hex())
        finally:
            os.chdir(previous)
        for form in (str(base / "sub" / ".."), os.path.splitdrive(str(base))[1]):
            rendered = oracle.render_entry(form)
            self.assertEqual("ff0000ff", rendered[2].hex(), form)

    def test_volume_guid_base_path_reads_same_entry(self):
        # F53-02：合法的 \\?\Volume{GUID}\ 基目录不能被当成相对路径拼到 cwd。
        if os.name != "nt":
            self.skipTest("卷 GUID 路径只在 Windows 上有意义")
        sys.path.insert(0, str(REPO / "spec" / "conformance" / "v1" / "tools"))
        sys.path.insert(0, str(REPO / "spec" / "conformance" / "tools"))
        import compiler_render_ref as oracle
        WORK.mkdir(parents=True, exist_ok=True)
        base = WORK / ("r9_oraclevol_" + uuid.uuid4().hex[:8])
        base.mkdir()
        self.addCleanup(_remove_tree, base)
        (base / "entry.pxl").write_text(ENTRY, encoding="utf-8")
        drive = os.path.splitdrive(str(base))[0] + chr(92)
        try:
            completed = subprocess.run(["mountvol", drive, "/L"],
                                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        except OSError as failure:
            self.skipTest("无法取得卷 GUID: " + str(failure))
        volume = completed.stdout.decode("utf-8", "replace").strip()
        if completed.returncode != 0 or not volume.startswith(VB + "Volume{"):
            self.skipTest("mountvol 未返回卷 GUID: " + volume[:60])
        volume_base = volume.rstrip(chr(92)) + chr(92) + str(base)[len(drive):]
        self.assertTrue(os.path.samefile(volume_base, str(base)))
        rendered = oracle.render_entry(volume_base)
        self.assertEqual("ff0000ff", rendered[2].hex(),
                         "卷 GUID 基目录必须读同一份红色入口")


    def test_volume_guid_without_separator_is_rejected(self):
        # F54-02：缺少 `}` 后的根分隔符时原路径不存在，oracle 不得自动补 \ 变成有效目录。
        if os.name != "nt":
            self.skipTest("卷 GUID 路径只在 Windows 上有意义")
        sys.path.insert(0, str(REPO / "spec" / "conformance" / "v1" / "tools"))
        sys.path.insert(0, str(REPO / "spec" / "conformance" / "tools"))
        import compiler_render_ref as oracle
        WORK.mkdir(parents=True, exist_ok=True)
        base = WORK / ("r9_oraclenosep_" + uuid.uuid4().hex[:8])
        base.mkdir()
        self.addCleanup(_remove_tree, base)
        (base / "entry.pxl").write_text(ENTRY, encoding="utf-8")
        drive = os.path.splitdrive(str(base))[0] + chr(92)
        try:
            completed = subprocess.run(["mountvol", drive, "/L"],
                                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        except OSError as failure:
            self.skipTest("无法取得卷 GUID: " + str(failure))
        volume = completed.stdout.decode("utf-8", "replace").strip()
        if completed.returncode != 0 or not volume.startswith(VB + "Volume{"):
            self.skipTest("mountvol 未返回卷 GUID: " + volume[:60])
        bad = volume.rstrip(chr(92)) + str(base)[len(drive):]
        with self.assertRaises(Exception) as raised:
            oracle.render_entry(bad)
        self.assertIn("PXL009", str(raised.exception))

class JavaDottedAssetRebuildTest(unittest.TestCase):
    """R9-3: Java conflicts must use the resolver's actual host path; repeated builds stay green."""

    def setUp(self):
        if os.name != "nt":
            self.skipTest("尾点素材只在 Windows NTFS 上有意义")
        cli_jar = REPO / "compiler" / "java" / "cli" / "build" / "libs" / "cli-0.1.0.jar"
        core_jar = REPO / "compiler" / "java" / "core" / "build" / "libs" / "core-0.1.0.jar"
        if not cli_jar.is_file() or not core_jar.is_file():
            self.skipTest("Java jars 未构建")
        self.cp = str(cli_jar) + ";" + str(core_jar)
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r9_java_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        self.addCleanup(_remove_tree, self.base)

    def _run_java(self, args):
        return subprocess.run(["java", "-cp", self.cp, "io.github.texel.cli.Main"] + args,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def test_repeated_compile_and_check_with_dotted_asset(self):
        doc = {'format': 'PXL', 'version': 1, 'width': 1, 'height': 1, 'encoding': 'char',
               'palette': ['FF0000FF'],
               'layers': [{'name': 'base', 'blend': 'normal', 'ops': [{'op': 'fill', 'slot': 1}]}]}
        entry = dict(doc, assets={'paint': {'kind': 'pxl', 'path': 'paint.pxl.'}},
                     layers=[{'name': 'base', 'blend': 'normal',
                              'ops': [{'op': 'stamp', 'asset': 'paint', 'x': 0, 'y': 0}]}])
        for mode in ("compile", "check"):
            folder = self.base / mode
            folder.mkdir()
            (folder / "entry.pxl").write_text(json.dumps(entry), encoding="utf-8")
            target = folder / "paint.pxl"
            source = folder / "paint.pxl."
            _write_verbatim(source, json.dumps(doc).encode("utf-8"))
            before = hashlib.sha256(_read_verbatim(source)).hexdigest()
            args = [mode, "entry.pxl", "--asset-root", str(folder),
                    "-o" if mode == "compile" else "--deps", str(target)]
            for attempt in (1, 2):
                completed = self._run_java(args)
                self.assertEqual(0, completed.returncode,
                                 "%s #%d: %s" % (mode, attempt,
                                                 completed.stderr.decode("utf-8", "replace")))
                self.assertEqual(before, hashlib.sha256(_read_verbatim(source)).hexdigest())
            data = target.read_bytes()
            if mode == "compile":
                self.assertTrue(data.startswith(b"\x89PNG\r\n\x1a\n"))
            else:
                self.assertIn(b"entry\tpxl\tentry.pxl", data)

    def test_verbatim_output_to_missing_dotted_entry_is_rejected(self):
        # F52-01: \\?\...\entry.pxl. 在 Java 实际发布时会折回无点的 entry.pxl，
        # 不能因为逐字键保留了尾点就放行、覆盖入口源文件。
        doc = json.loads(ENTRY)
        for mode, opt in (("compile", "-o"), ("check", "--deps")):
            folder = self.base / ("vdot-" + mode)
            folder.mkdir()
            entry = folder / "entry.pxl"
            entry.write_bytes(json.dumps(doc).encode("utf-8"))
            target = VB + str(entry) + "."
            completed = self._run_java([mode, "entry.pxl", "--asset-root", str(folder),
                                        opt, target])
            self.assertEqual(2, completed.returncode,
                             completed.stderr.decode("utf-8", "replace"))
            self.assertIn(b"CLI002", completed.stderr)
            self.assertEqual(json.dumps(doc).encode("utf-8"), entry.read_bytes(),
                             "入口源文件必须保持原样")
            self.assertFalse(os.path.exists(VB + str(entry) + "."),
                             "逐字尾点文件不应被创建")

    def test_hardlink_to_dotted_asset_is_still_cli002(self):
        # F52-04: paint.pxl. 是真正读取的素材，普通拼写 paint.pxl 是它的硬链接；
        # 输出指定硬链接仍必须按真实文件身份拒绝（独立兄弟文件仍允许，见上一条用例）。
        doc = {'format': 'PXL', 'version': 1, 'width': 1, 'height': 1, 'encoding': 'char',
               'palette': ['FF0000FF'],
               'layers': [{'name': 'base', 'blend': 'normal', 'ops': [{'op': 'fill', 'slot': 1}]}]}
        entry = dict(doc, assets={'paint': {'kind': 'pxl', 'path': 'paint.pxl.'}},
                     layers=[{'name': 'base', 'blend': 'normal',
                              'ops': [{'op': 'stamp', 'asset': 'paint', 'x': 0, 'y': 0}]}])
        for mode, opt in (("compile", "-o"), ("check", "--deps")):
            folder = self.base / ("hardlink-" + mode)
            folder.mkdir()
            (folder / "entry.pxl").write_text(json.dumps(entry), encoding="utf-8")
            dotted = folder / "paint.pxl."
            _write_verbatim(dotted, json.dumps(doc).encode("utf-8"))
            alias = folder / "paint.pxl"
            try:
                os.link(VB + str(dotted), str(alias))
            except OSError as failure:
                self.skipTest("该文件系统不支持硬链接: " + str(failure))
            before = _read_verbatim(dotted)
            completed = self._run_java([mode, "entry.pxl", "--asset-root", str(folder),
                                        opt, str(alias)])
            self.assertEqual(2, completed.returncode,
                             completed.stderr.decode("utf-8", "replace"))
            self.assertIn(b"CLI002", completed.stderr)
            self.assertEqual(before, _read_verbatim(dotted), "带点源必须保持原样")

    def test_plain_trailing_dot_output_is_not_a_conflict_without_sibling(self):
        # R10-05：输出用普通 Win32 拼写 paint.pxl.（无点兄弟不存在）时，实际发布会写入
        # 无点的 paint.pxl（创建或替换兄弟）；它与逐字素材 paint.pxl. 不是同一目录项，
        # 不得因 missing 目标的 toRealPath 保留尾点而误报 CLI002。兄弟存在或缺失都成功。
        doc = {'format': 'PXL', 'version': 1, 'width': 1, 'height': 1, 'encoding': 'char',
               'palette': ['FF0000FF'],
               'layers': [{'name': 'base', 'blend': 'normal', 'ops': [{'op': 'fill', 'slot': 1}]}]}
        entry = dict(doc, assets={'paint': {'kind': 'pxl', 'path': 'paint.pxl.'}},
                     layers=[{'name': 'base', 'blend': 'normal',
                              'ops': [{'op': 'stamp', 'asset': 'paint', 'x': 0, 'y': 0}]}])
        for sibling_exists in (False, True):
            for mode, opt in (('compile', '-o'), ('check', '--deps')):
                with self.subTest(sibling=sibling_exists, mode=mode):
                    folder = self.base / ('plain-dot-%s-%s' % (sibling_exists, mode))
                    folder.mkdir()
                    (folder / 'entry.pxl').write_text(json.dumps(entry), encoding='utf-8')
                    literal = folder / 'paint.pxl.'
                    _write_verbatim(literal, json.dumps(doc).encode('utf-8'))
                    plain = folder / 'paint.pxl'
                    if sibling_exists:
                        plain.write_bytes(b'OLD')
                    target = str(literal)
                    completed = self._run_java([mode, 'entry.pxl', '--asset-root', str(folder),
                                                opt, target])
                    self.assertEqual(0, completed.returncode,
                                     completed.stderr.decode('utf-8', 'replace'))
                    self.assertEqual(json.dumps(doc).encode('utf-8'),
                                     _read_verbatim(literal), '逐字素材必须保持原样')
                    self.assertTrue(plain.is_file(), '普通拼写必须落到无点文件')
                    data = plain.read_bytes()
                    if mode == 'compile':
                        self.assertTrue(data.startswith(b'\x89PNG\r\n\x1a\n'))
                    else:
                        self.assertTrue(data.startswith(b'entry\tpxl\tentry.pxl'))


class MixedPrefixDualOutputTest(unittest.TestCase):
    """F55-01: -o and --deps naming the same not-yet-created target via different
    Win32 spellings (native NT prefix vs plain) must be refused as CLI002, not let the
    manifest overwrite the PNG and exit 0."""

    def setUp(self):
        if os.name != "nt":
            self.skipTest("混合 NT 前缀/普通拼写只在 Windows 上有意义")
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r55_alias_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        self.addCleanup(_remove_tree, self.base)

    def _case(self, name):
        folder = self.base / name
        folder.mkdir()
        (folder / "entry.pxl").write_text(ENTRY, encoding="utf-8")
        return folder

    def _run(self, folder, output, deps):
        environment = dict(os.environ)
        environment["PYTHONPATH"] = str(REPO / "compiler" / "python")
        environment["PYTHONIOENCODING"] = "utf-8"
        return subprocess.run(
            [sys.executable, "-m", "texel_compiler", "compile", "entry.pxl",
             "--asset-root", str(folder), "-o", output, "--deps", deps],
            cwd=str(folder), env=environment,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def _names(self, folder):
        return sorted(os.listdir(VB + str(folder)))

    def test_mixed_prefix_same_missing_target_is_cli002_both_directions(self):
        variants = (
            ("nt-plain", lambda out: (NT + str(out), str(out))),
            ("plain-nt", lambda out: (str(out), NT + str(out))),
            ("nt-extended", lambda out: (NT + str(out), VB + str(out))),
        )
        for tag, spelling in variants:
            with self.subTest(tag=tag):
                folder = self._case(tag)
                out = folder / "out.png"
                output, deps = spelling(out)
                completed = self._run(folder, output, deps)
                self.assertEqual(2, completed.returncode,
                                 completed.stderr.decode("utf-8", "replace"))
                self.assertIn(b"CLI002", completed.stderr)
                self.assertEqual(["entry.pxl"], self._names(folder),
                                 "冲突时不得留下任何产物或临时文件")
                self.assertEqual(ENTRY, (folder / "entry.pxl").read_text(encoding="utf-8"))

    def test_mixed_prefix_same_existing_target_is_rejected_unchanged(self):
        folder = self._case("existing")
        out = folder / "out.png"
        out.write_bytes(b"OLD")
        completed = self._run(folder, NT + str(out), str(out))
        self.assertEqual(2, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertIn(b"CLI002", completed.stderr)
        self.assertEqual(b"OLD", out.read_bytes())

    def test_mixed_prefix_same_missing_parent_is_cli002_without_creating_dir(self):
        folder = self._case("missing-parent")
        fresh = folder / "fresh"
        out = fresh / "out.png"
        completed = self._run(folder, NT + str(out), str(out))
        self.assertEqual(2, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertIn(b"CLI002", completed.stderr)
        self.assertFalse(fresh.exists(), "拒绝前不得创建缺失父目录")
        self.assertEqual(["entry.pxl"], self._names(folder))

    def test_plain_trailing_dot_folds_onto_extended_target(self):
        for tag, first in (("nt-then-plain-dot", True), ("plain-dot-then-nt", False)):
            with self.subTest(tag=tag):
                folder = self._case(tag)
                out = folder / "out.png"
                folded = str(out) + "."
                if first:
                    completed = self._run(folder, NT + str(out), folded)
                else:
                    completed = self._run(folder, folded, NT + str(out))
                self.assertEqual(2, completed.returncode,
                                 completed.stderr.decode("utf-8", "replace"))
                self.assertIn(b"CLI002", completed.stderr)
                self.assertEqual(["entry.pxl"], self._names(folder))

    def test_literal_dotted_targets_remain_distinct_and_publish(self):
        # NT 前缀保留尾点：\??\...\out.png. 是字面 out.png.，普通 out.png 是另一个名字。
        folder = self._case("distinct-dot")
        out = folder / "out.png"
        completed = self._run(folder, NT + str(out) + ".", str(out))
        self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertTrue(_read_verbatim(folder / "out.png.").startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertTrue(out.read_bytes().startswith(b"entry\tpxl\tentry.pxl"))

        folder = self._case("distinct-swapped")
        out = folder / "out.png"
        completed = self._run(folder, str(out), NT + str(out) + ".")
        self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertTrue(out.read_bytes().startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertTrue(_read_verbatim(folder / "out.png.").startswith(b"entry\tpxl\t"))

    def test_literal_dotted_parent_directory_remains_distinct(self):
        folder = self._case("distinct-parent")
        plain_dir = folder / "dir"
        dotted_dir = folder / "dir."
        plain_dir.mkdir()
        os.mkdir(VB + str(dotted_dir))
        output = NT + str(dotted_dir / "out.png")
        deps = str(plain_dir / "out.png")
        completed = self._run(folder, output, deps)
        self.assertEqual(0, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertTrue(_read_verbatim(dotted_dir / "out.png").startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertTrue((plain_dir / "out.png").read_bytes().startswith(b"entry\tpxl\t"))

    def test_drive_relative_dotdot_matches_absolute_sibling_target(self):
        # R10-01：在 E:\work\child 执行时 E:..\out.png 等于 E:\work\out.png；
        # 盘符相对锚点必须先展开到该盘当前目录，再处理前导 ..，两次冲突检查才会发现
        # 它与绝对路径 --deps 是同一目标。
        for tag, swap in (("drive-first", False), ("drive-swapped", True)):
            with self.subTest(tag=tag):
                base = self.base / tag
                work = base / "work"
                child = work / "child"
                child.mkdir(parents=True)
                assets = base / "assets"
                assets.mkdir()
                (assets / "entry.pxl").write_text(ENTRY, encoding="utf-8")
                drive = os.path.splitdrive(str(child))[0]
                relative = drive + "..\\out.png"
                absolute = str(work / "out.png")
                output, deps = (absolute, relative) if swap else (relative, absolute)
                environment = dict(os.environ)
                environment["PYTHONPATH"] = str(REPO / "compiler" / "python")
                environment["PYTHONIOENCODING"] = "utf-8"
                completed = subprocess.run(
                    [sys.executable, "-m", "texel_compiler", "compile", "entry.pxl",
                     "--asset-root", str(assets), "-o", output, "--deps", deps],
                    cwd=str(child), env=environment,
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                self.assertEqual(2, completed.returncode,
                                 completed.stderr.decode("utf-8", "replace"))
                self.assertIn(b"CLI002", completed.stderr)
                self.assertFalse((work / "out.png").exists(), "冲突场景不得写出产物")
                self.assertEqual(["entry.pxl"], sorted(os.listdir(VB + str(assets))))


class DirectoryLinkDotDotIdentityTest(unittest.TestCase):
    """F56-01: for plain Win32 outputs, structural `..` collapses lexically before
    directory links/junctions are followed (link\\..\\out.png -> R\\out.png), both
    for collision detection (same target) and for genuinely distinct sibling dirs."""

    def setUp(self):
        if os.name != "nt":
            self.skipTest("目录链接/接合点后接 .. 的 Win32 语义只在 Windows 上可测")
        WORK.mkdir(parents=True, exist_ok=True)
        self.base = WORK / ("r56_link_" + uuid.uuid4().hex[:8])
        self.base.mkdir()
        self.addCleanup(shutil.rmtree, str(self.base), True)

    def _drop_link(self, link):
        # 先摘掉 junction/符号链接本身，避免清理时穿过链接删到别处或循环。
        try:
            os.rmdir(str(link))
        except OSError:
            try:
                os.unlink(str(link))
            except OSError:
                pass

    def _case(self, kind):
        folder = self.base / (kind + "_" + uuid.uuid4().hex[:6])
        folder.mkdir()
        (folder / "entry.pxl").write_text(ENTRY, encoding="utf-8")
        (folder / "alt" / "nested").mkdir(parents=True)
        link = folder / "link"
        target = folder / "alt" / "nested"
        if kind == "junction":
            completed = subprocess.run(["cmd", "/c", "mklink", "/J", str(link), str(target)],
                                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if completed.returncode != 0:
                self.skipTest("无法创建 junction: " + completed.stderr.decode("utf-8", "replace"))
        else:
            try:
                os.symlink(str(target), str(link), target_is_directory=True)
            except (OSError, NotImplementedError) as failure:
                self.skipTest("无法创建目录符号链接: " + str(failure))
        self.addCleanup(self._drop_link, link)
        return folder

    def _run(self, folder, output, deps):
        environment = dict(os.environ)
        environment["PYTHONPATH"] = str(REPO / "compiler" / "python")
        environment["PYTHONIOENCODING"] = "utf-8"
        return subprocess.run(
            [sys.executable, "-m", "texel_compiler", "compile", "entry.pxl",
             "--asset-root", str(folder), "-o", output, "--deps", deps],
            cwd=str(folder), env=environment,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def _check_kind(self, kind):
        # 先在 subTest 之外创建全部用例目录：目录符号链接不可用（如无特权）时整条 skip。
        names = ("same", "same-swap", "distinct")
        folders = [(tag, self._case(kind)) for tag in names]
        for tag, folder in folders:
            with self.subTest(kind=kind, case=tag):
                plain_out = folder / "out.png"
                alt_out = folder / "alt" / "out.png"
                via_link = folder / "link" / ".." / "out.png"
                if tag == "same":
                    completed = self._run(folder, str(plain_out), str(via_link))
                elif tag == "same-swap":
                    completed = self._run(folder, str(via_link), str(plain_out))
                else:
                    completed = self._run(folder, str(alt_out), str(via_link))
                if tag == "distinct":
                    self.assertEqual(0, completed.returncode,
                                     completed.stderr.decode("utf-8", "replace"))
                    self.assertTrue(alt_out.read_bytes().startswith(b"\x89PNG\r\n\x1a\n"))
                    self.assertTrue(plain_out.read_bytes()
                                    .startswith(b"entry\tpxl\tentry.pxl"))
                else:
                    self.assertEqual(2, completed.returncode,
                                     completed.stderr.decode("utf-8", "replace"))
                    self.assertIn(b"CLI002", completed.stderr)
                    self.assertFalse(plain_out.exists(), "同一目标冲突不得写出产物")
                    self.assertEqual([], sorted(folder.glob(".texel-*")))

    def test_junction_dotdot_resolves_lexically_before_link(self):
        self._check_kind("junction")

    def test_directory_symlink_dotdot_resolves_lexically_before_link(self):
        self._check_kind("symlink")

    def test_directory_link_dotdot_existing_target_is_rejected_unchanged(self):
        folder = self._case("junction")
        out = folder / "out.png"
        out.write_bytes(b"OLD")
        completed = self._run(folder, str(out), str(folder / "link" / ".." / "out.png"))
        self.assertEqual(2, completed.returncode, completed.stderr.decode("utf-8", "replace"))
        self.assertIn(b"CLI002", completed.stderr)
        self.assertEqual(b"OLD", out.read_bytes())

if __name__ == "__main__":
    unittest.main()
