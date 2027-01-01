"""Resolver 合同与两种实现(v1 §8.2 / §8.3)。

core 只依赖抽象 resolver,不直接搜索文件系统。resolver 对逻辑路径返回四种结果之一:
OK / MISSING / CASE_MISMATCH / ESCAPE。

* MemoryResolver:conformance 用。以逻辑路径为键存字节,**同时保存每个路径段的原始拼写**;
  完全一致才 OK,仅 ASCII 大小写折叠后相等即 CASE_MISMATCH。它让大小写规则在平台无关的语料里
  可判定(§13.3.2),不依赖宿主文件系统是否大小写敏感。
* FileSystemResolver:CLI 用。逐段枚举真实目录并按 ASCII 精确比较拼写,用路径段关系判断
  是否落在 root 内(不做字符串前缀判断),拒绝经 symlink/junction 逃出 root 的目标。
"""

import os
from pathlib import Path

OK = "OK"
MISSING = "MISSING"
CASE_MISMATCH = "CASE_MISMATCH"
ESCAPE = "ESCAPE"


def _ascii_fold(text):
    """只折叠 ASCII A-Z -> a-z（Extension §8.2）：非 ASCII 字符原样保留。

    逻辑路径段只含 ASCII（Extension §7）；磁盘上非 ASCII 的名字（如 U+212A）
    与任何 ASCII 段都不构成折叠相等，不得使用 str.lower 等 Unicode 折叠原语。
    """
    out = []
    for ch in text:
        code = ord(ch)
        if 65 <= code <= 90:
            code += 32
        out.append(chr(code))
    return "".join(out)


class MemoryResolver(object):
    """以逻辑路径为键的内存 resolver。"""

    def __init__(self, files, spelling=None):
        #: logical_path -> bytes
        self.files = dict(files)
        #: logical_path -> 磁盘上的实际拼写(§13.3.2 的 spelling.tsv)
        self.spelling = dict(spelling or {})
        folded = {}
        for key in sorted(self.files):
            folded.setdefault(_ascii_fold(key), []).append(key)
        self._folded = folded

    def fetch(self, logical_path):
        actual = self.spelling.get(logical_path, logical_path)
        if actual in self.files:
            if actual == logical_path:
                return OK, self.files[actual]
            return CASE_MISMATCH, None
        if self._folded.get(_ascii_fold(logical_path)):
            return CASE_MISMATCH, None
        return MISSING, None


def _realpath(path):
    r"""路径的真实落点：跟随符号链接/junction，保留尾点分量。

    Windows 上不能用 ``Path.resolve()``：Python 3.8/3.9 的 resolve 经 Win32
    GetFinalPathName，会把分量末尾的点削掉（``\\?\...\safe.\entry.pxl`` -> ``...\safe\entry.pxl``，
    读到无点兄弟，F48-01）；``os.path.realpath`` 在 3.8–3.14 都保留尾点并展开
    junction/symlink。
    """
    if os.name == "nt" and needs_extended(path):
        # 只有需要扩展拼写的路径才绕开 Path.resolve：3.8/3.9 的 resolve 经
        # GetFinalPathName 会削掉尾点（F48-01）。普通路径继续走 resolve，
        # 保留既有 RuntimeError 处理（环）与测试替身行为。
        # 不吞 FileNotFoundError：终点处按「缺失」处理，_escapes 处按「不逃逸」处理。
        return Path(os.path.realpath(str(path)))
    return Path(path).resolve()


def _escapes(path, root):
    r"""该路径的真实落点是否已经离开 asset root。

    逐段与终点必须用同一套包含性规则（F48-02）：只做 ``relative_to`` 时，
    NT 普通 root 的 ``resolve()`` 给普通绝对路径，而尾点子项经 ``resolve()``
    可能保留 ``\\?\`` 前缀，两种锚点直接比较会抛 ValueError 并被误判成逃逸。
    ``_is_inside`` 先按 ``_plain`` 去掉前缀并做大小写归一，再按路径段边界比较
    （root-sibling 不会命中，发布态复核 F4）。
    """
    try:
        resolved = _realpath(path)
        base = _realpath(root)
    except RecursionError:
        raise
    except (FileNotFoundError, NotADirectoryError, RuntimeError):
        return False
    return not _is_inside(resolved, base)
def _file_type(path, follow_symlinks=True):
    """Read type bits without predicates that can suppress host I/O failures."""
    try:
        info = path.stat() if follow_symlinks else path.lstat()
    except RecursionError:
        raise
    except (FileNotFoundError, NotADirectoryError, RuntimeError):
        return 0
    # POSIX type bits are also used by Python on Windows; no extra module needed.
    return info.st_mode & 0o170000


class _SearchFrame(object):
    """显式 DFS 栈帧：对应迭代化之前一次 _fetch_from 递归调用。"""

    __slots__ = ("current", "index", "folded", "key", "entered",
                 "candidates", "pos", "escaped")

    def __init__(self, current, index, folded):
        self.current = current
        self.index = index
        self.folded = folded
        self.key = None
        self.entered = False
        self.candidates = None
        self.pos = 0
        self.escaped = False


class FileSystemResolver(object):
    r"""标准文件系统 resolver(平台测试用,不进语言语料)。

    权限、锁和其它宿主 I/O 故障按 §8.4 原样抛 OSError，由 CLI 分类。

    Windows 上从扩展长度（``\\?\``）绝对路径开始遍历：普通 Win32 路径规范化会把
    尾随点/空格吃掉，``C.PXL.`` 与 ``C.PXL`` 会被当成同一个名字（round-20 P2）。
    相对 root（``--asset-root .`` / ``--asset-root root``）同样先解析成**词法**绝对路径
    （``os.getcwd()`` + ``normpath``，不经过会剥掉尾随点的 ``abspath``/``GetFullPathName``）
    再扩展到 ``\\?\``，否则普通 Win32 路径会绕开扩展前缀（round-21 P2-1）。
    ``self.root`` 保持调用方传入的原样；``self._container`` 是实际遍历与包含性
    判断使用的根（Windows root 存在时为扩展路径，否则退回原路径）。
    """

    def __init__(self, root):
        raw = _to_extended_text(str(root)) if os.name == "nt" else str(root)
        self.root = Path(raw)
        self._container = self.root
        #: logical_path -> 实际读到的宿主文件路径（含 Windows 扩展前缀）。
        #: 输出冲突判定必须按这个身份比较：普通 Path(asset_root) / logical.resolve()
        #: 会把尾点文件名折成无点兄弟（release 复审 F45-02）。
        self._host_paths = {}
        if os.name == "nt":
            extended = _extended(raw)
            if needs_extended(raw):
                # 需要扩展拼写才能定位的根（尾点/尾空格分量或已经是 \\?\）：只能用
                # 扩展目录项访问；不存在时也不能退回普通拼写，否则 Win32 会落到
                # 无点兄弟目录上（F46-04）。
                self._container = Path(extended)
            elif os.path.isdir(extended):
                self._container = Path(extended)

    def fetch(self, logical_path):
        segments = [part for part in logical_path.split("/") if part]
        if not segments:
            return ESCAPE, None
        # 单次读取的宿主路径放在调用局部容器里传递，不用实例字段：同一个 resolver
        # 被多个线程/重入调用共享时，实例字段会让 A 的 host_path 被 B 覆盖（F46-05）。
        capture = [None]
        result = self._fetch_from(self._container, segments, 0, False, {}, capture)
        if result[0] == OK and capture[0] is not None:
            self._host_paths[logical_path] = capture[0]
        return result

    def host_path(self, logical_path):
        """该逻辑路径成功读取时实际打开的宿主文件路径；未读到时返回 None。"""
        return self._host_paths.get(logical_path)

    @staticmethod
    def _directory_identity(path):
        """目录身份（(st_dev, st_ino)）；不可得或退化值时返回 None，此时不记忆。"""
        try:
            info = os.stat(str(path))
        except RecursionError:
            raise
        except (FileNotFoundError, NotADirectoryError, RuntimeError):
            return None
        if info.st_ino == 0:
            return None
        return (info.st_dev, info.st_ino)

    def _fetch_from(self, current, segments, index, folded_any, memo, capture=None):
        """带记忆的入口：把失败（MISSING / ESCAPE）的子树搜索按「目录身份 + 剩余路径起点」
        记下，同一目录经不同大小写别名再次到达时直接复用，避免歧义分支沿别名指数级重复
        搜索（契约 2）。成功分支直接返回，不缓存；包含/逃逸检查每次进入前照常执行。

        歧义段（精确项 + 折叠兄弟项）用显式栈做深度优先搜索，不再消耗 Python 调用栈：
        每段两个候选的 600 段合法路径不会耗尽递归预算（P3-13）。每个栈帧对应旧实现的
        一次递归调用：栈顶帧沿无歧义段前进，遇到歧义段把候选逐个压栈；子帧返回
        MISSING/ESCAPE 时退回父帧试下一个候选，返回 OK/CASE_MISMATCH 时直接结束
        整次搜索——与递归版的短路顺序逐条一致。
        """
        stack = [_SearchFrame(current, index, folded_any)]
        while stack:
            frame = stack[-1]
            result = None
            if not frame.entered:
                frame.entered = True
                if frame.index < len(segments):
                    identity = self._directory_identity(frame.current)
                    if identity is not None:
                        frame.key = (identity, frame.index)
                        if frame.key in memo:
                            result = memo[frame.key]
            if result is None and frame.candidates is not None:
                # 歧义段：按候选顺序逐支深度优先（精确项在前，折叠兄弟项按名字排序在后）。
                if frame.pos < len(frame.candidates):
                    name, needs_fold = frame.candidates[frame.pos]
                    frame.pos += 1
                    nxt = frame.current / name
                    if _escapes(nxt, self._container):
                        frame.escaped = True
                        continue
                    stack.append(_SearchFrame(
                        nxt, frame.index + 1, frame.folded or needs_fold))
                    continue
                result = (ESCAPE, None) if frame.escaped else (MISSING, None)
            if result is None:
                # 无歧义段沿唯一候选一路前进；遇到歧义段收集候选后回到上面的分支循环。
                while frame.index < len(segments):
                    segment = segments[frame.index]
                    if _file_type(frame.current) != 0o040000:
                        result = (MISSING, None)
                        break
                    try:
                        names = sorted(entry.name for entry in frame.current.iterdir())
                    except RecursionError:
                        raise
                    except (FileNotFoundError, NotADirectoryError, RuntimeError):
                        result = (MISSING, None)
                        break
                    # 精确项（若有）排第一：整条路径逐字节一致优先于任何折叠分支。精确分支在后续段
                    # 走不通或终点不是常规文件时，仍要按排序顺序试本段的折叠兄弟项——否则区分大小写
                    # 的文件系统上存在一个无关的空目录项（root/parts/ 与 root/Parts/blade.pxl 并存）
                    # 就会把 CASE_MISMATCH 变成 MISSING（与 C++ resolver.cpp 的候选列表一致）。
                    folded_segment = _ascii_fold(segment)
                    candidates = []
                    if segment in names:
                        candidates.append((segment, False))
                    candidates.extend(
                        (name, True) for name in names
                        if name != segment and _ascii_fold(name) == folded_segment)
                    if not candidates:
                        result = (MISSING, None)
                        break
                    if len(candidates) == 1:
                        nxt = frame.current / candidates[0][0]
                        if _escapes(nxt, self._container):
                            result = (ESCAPE, None)
                            break
                        frame.current = nxt
                        frame.folded = frame.folded or candidates[0][1]
                        frame.index += 1
                        continue
                    frame.candidates = candidates
                    frame.pos = 0
                    frame.escaped = False
                    break
                if result is None and frame.candidates is None:
                    result = self._fetch_terminal(frame.current, frame.folded, capture)
                if result is None:
                    continue
            # 帧结束：失败记入 memo（成功不缓存）；成功或栈空立即返回，
            # 失败退回父帧（仍在分支循环里）继续下一个候选。
            stack.pop()
            if frame.key is not None and result[0] in (MISSING, ESCAPE):
                memo[frame.key] = result
            if result[0] in (OK, CASE_MISMATCH) or not stack:
                return result
            if result[0] == ESCAPE:
                stack[-1].escaped = True
        return MISSING, None

    def _fetch_terminal(self, current, folded, capture=None):
        """终点（段已走完）：校验落点在 root 内且是常规文件，再按折叠标志给结果。"""
        try:
            real_root = _realpath(self._container)
            real_target = _realpath(current)
            if _file_type(self._container) != 0o040000 or _file_type(real_target) != 0o100000:
                raise FileNotFoundError(str(current))
        except RecursionError:
            raise
        except (FileNotFoundError, NotADirectoryError, RuntimeError):
            try:
                if _file_type(current, follow_symlinks=False) == 0o120000:
                    link = Path(os.readlink(str(current)))
                    resolved = link if link.is_absolute() else (current.parent / link)
                    root_now = _realpath(self._container)
                    if not _is_inside(_realpath(resolved), root_now):
                        return ESCAPE, None
            except RecursionError:
                raise
            except (FileNotFoundError, NotADirectoryError, RuntimeError):
                pass
            return MISSING, None
        if not _is_inside(real_target, real_root):
            return ESCAPE, None
        if _file_type(real_target) != 0o100000:
            return MISSING, None
        if folded:
            return CASE_MISMATCH, None
        try:
            if capture is not None:
                capture[0] = str(real_target)
            return OK, real_target.read_bytes()
        except RecursionError:
            raise
        except (FileNotFoundError, NotADirectoryError, RuntimeError):
            if capture is not None:
                capture[0] = None
            return MISSING, None

#: Windows 扩展路径前缀：两个反斜杠 + 问号 + 反斜杠。
EXTENDED_PREFIX = chr(92) * 2 + chr(63) + chr(92)
#: Windows 原生 NT 前缀：一个反斜杠 + 两个问号 + 反斜杠。
NT_PREFIX = chr(92) + "??" + chr(92)


def _to_extended_text(text):
    r"""把原生 NT 前缀 ``\??\`` 改写成等价的 Win32 逐字前缀 ``\\?\``。

    ``\??\`` 是 NT 对象管理器里的 ``\??`` 目录，即 Win32 的 ``\\?\``。必须先把
    字符串改写成 ``\\?\`` 再交给 pathlib / os.path：不同 Python 版本对 ``\??\`` 的
    处理不一致（3.8/3.9 第二次 ``Path(Path(raw))`` 会把它变成盘符相对路径，3.14 的
    ``os.path.isabs`` 对它返回 False、``os.listdir`` 直接 WinError 123，F48-01）。
    两者是同一个对象路径，改写成 ``\\?\`` 不改变文件身份，只让后续 API 行为一致。
    """
    if text.startswith(NT_PREFIX):
        return EXTENDED_PREFIX + text[4:]
    return text


def publish_spelling(path):
    r"""CLI 输出/清单路径构造前的统一宿主拼写（F54-04）。

    Windows 原生 NT 前缀 ``\??\`` 与扩展前缀 ``\\?\`` 指向同一个对象，但 pathlib
    在各 Python 版本对前者的处理不一致（会拼到 cwd 下或报 WinError 123）。冲突判定、
    暂存与最终发布必须使用同一拼写，所以 CLI 在构造任何 Path 之前先统一。
    """
    text = str(path)
    if os.name == "nt":
        return _to_extended_text(text)
    return text


def _extended(path):
    r"""Windows 扩展长度路径：保留尾随点/空格，不做 Win32 名字规范化。

    绝对路径只做词法 ``normpath``：``os.path.abspath`` 走 Win32 ``GetFullPathNameW``，
    会把末段的尾随点/空格剥掉（``root.`` -> ``root``），root 自身含尾随点时同样会读到
    错误的目录项。

    已经是 ``\\?\`` 或 ``\??\`` 的路径原样返回（后者先改写成 ``\\?\``，
    两者都是扩展拼写，再拼一次前缀会指向不存在的名字，F47-01）。
    """
    text = _to_extended_text(str(path))
    if text.startswith(EXTENDED_PREFIX):
        return text
    drive, _ = os.path.splitdrive(text)
    if os.path.isabs(text) and (drive or text.startswith(chr(92) * 2)):
        absolute = os.path.normpath(text)
    else:
        # 相对路径与「只有根分隔符」的盘符相对路径（``\foo``）都拼上 cwd 再词法规范化。
        absolute = os.path.normpath(os.path.join(os.getcwd(), text))
    if absolute.startswith(EXTENDED_PREFIX) or absolute.startswith(NT_PREFIX):
        return absolute
    if absolute.startswith(chr(92) * 2):
        # UNC 路径必须写成 \\?\UNC\server\share\... 而不是 \\?\\\server\...
        return EXTENDED_PREFIX + "UNC" + chr(92) + absolute[2:]
    return EXTENDED_PREFIX + absolute


def _plain(path):
    """把路径规范化成可比较的字符串。

    Windows 上 resolve() 会给出带扩展前缀的形式（两个反斜杠 + 问号 + 反斜杠），
    普通路径则不带；两者直接 relative_to 会抛 ValueError，于是 root 内的路径被误判
    成 ESCAPE（发布态复核 P2：Windows 3.12/3.14 复现）。这里去掉 4 字符前缀并做
    大小写归一。扩展路径本身已经是绝对且规范化的，不能再交给 ntpath.abspath：
    它会剥掉末段的尾随点/空格（``C.PXL.`` -> ``C.PXL``），碰巧会把不同目录项
    混成同一个字符串，破坏 root 含尾随点时的包含性比较。
    """
    text = _to_extended_text(str(path))
    if text.startswith(EXTENDED_PREFIX + "UNC" + chr(92)):
        text = chr(92) * 2 + text[8:]
    elif text.startswith(EXTENDED_PREFIX):
        text = text[4:]
    elif not os.path.isabs(text):
        # 只有相对路径才需要拼 cwd；绝对路径一律 normpath，不能交给 abspath：
        # Win32 的 GetFullPathNameW 会削掉尾随点/空格（F48-02）。
        text = os.path.abspath(text)
    return os.path.normcase(os.path.normpath(text))

def _is_inside(target, root):
    """按路径段关系判断,而不是字符串前缀(§8.4)。"""
    target_text = _plain(target)
    root_text = _plain(root)
    if target_text == root_text:
        return True
    # 文件系统根（/ 或 E:\）本身已带分隔符，不能再拼一个，否则 startswith 恒为假，
    # 合法文件被误判成越界（发布态复核 P2）。
    prefix = root_text if root_text.endswith(os.sep) else root_text + os.sep
    return target_text.startswith(prefix)


def needs_extended(path):
    r"""Windows 上该路径是否必须按扩展拼写访问才能保持身份（不只是修饰）:

    任一分量以点/空格结尾，或已经是 ``\\?\`` 前缀路径。对这类路径不能先退回
    普通拼写：Win32 会把分量末尾的点/空格削掉，指向另一个目录项（F46-04）。
    """
    if os.name != "nt":
        return False
    text = str(path)
    if text.startswith(EXTENDED_PREFIX) or text.startswith(NT_PREFIX):
        return True
    for part in text.replace("/", chr(92)).split(chr(92)):
        if not part or part in (".", ".."):
            continue
        if part.endswith(".") or part.endswith(" "):
            return True
    return False


def is_directory(path):
    r"""该路径是否是已存在的目录；Windows 上还接受需要扩展拼写的尾点目录名。

    CLI 的 ``--asset-root roots.`` 在只有 ``roots.`` 存在时，普通 ``Path.is_dir()`` 会被
    Win32 去掉尾点而误报“不是目录”（F45-03 的 Python 侧）；按扩展拼写再探测一次。
    宿主 I/O 失败仍按 Path.is_dir 的语义向上抛出，由 CLI 归为 CLI001。
    """
    raw = _to_extended_text(str(path)) if os.name == "nt" else str(path)
    if os.name == "nt" and needs_extended(raw):
        # 尾点根目录只能按扩展拼写判断；普通 is_dir 会削点指向无点兄弟（F46-04）。
        # 原生 NT 前缀先改写成 \\?\ 再构造 Path：3.8/3.9 二次 Path() 与 3.14 的
        # os.path 会把它变成盘符相对路径或直接报错（F48-01）。
        return os.path.isdir(_extended(raw))
    return Path(raw).is_dir()


def _final_write_path(path):
    r"""staging 创建缺失父目录之后，这个输出路径实际命中的宿主路径（F51-03）。

    已经存在的分量跟随链接解析（与内核一致）；缺失的分量会被 ``mkdir(parents=True)``
    建成真实目录，所以 ``missing/../entry.pxl`` 里的 ``..`` 会回到父目录。
    这里只做词法推进，不创建任何目录；最终是否存在由调用方的 ``os.stat`` 判断。

    Windows 上中间分量的解析规则与末段不同：``dir..entry.pxl`` 里的 ``dir..`` 是
    字面目录名，而单独打开 ``dir..``（不带分隔符）会被 Win32 折成无点的 ``dir``
    （R9-1 的同类问题，F52-03）。因此推进现有目录时探测串必须带尾随分隔符，并用
    宿主实际解析结果（``_getfinalpathname``）而不是把该分量当末段交给
    ``Path.resolve``。
    """
    p = Path(str(path))
    # F53-01：输入本身是显式逐字拼写（\\?\...）时，中间目录解析后必须保留逐字语义，
    # 否则缺失的叶名（如 entry.pxl.）会被 Win32 剥点、误命中无点兄弟源。普通拼写
    # 仍走“去掉前缀后按末段普通规则解析”，保住 F50-04 与 F52-03。
    verbatim = os.name == "nt" and str(p).startswith(EXTENDED_PREFIX)
    anchor = p.anchor
    if anchor:
        anchor_path = Path(anchor)
        if os.name == "nt" and not getattr(p, "root", ""):
            # F57-01：盘符相对路径（E:foo、E:..\foo）以该盘当前目录为起点。
            # Path("E:").parent 仍是 "E:"，前导 .. 会被丢掉；先展开到真实的盘符当前目录。
            cur = Path(os.path.abspath(anchor))
        else:
            cur = anchor_path
        parts = p.parts[len(anchor_path.parts):]
    else:
        cur = Path(os.getcwd())
        parts = p.parts
    # F56-01：普通 Win32 拼写的结构性 `.`/`..` 在展开目录链接/卷点之前按词法消解
    # （Win32 对普通路径先做词法规范，所以 `link\..\out.png` 回到 link 的父目录，
    # 而不是链接目标 nested 的父目录）。扩展/原生 NT 逐字拼写保留现有的解析顺序
    # （F53-01），逐段的名字（含 `dir..`、`dir.`、尾空格）一律不动，避免重复 R9-1 的
    # 名字规范化错误。
    if os.name == "nt" and not verbatim:
        rooted = bool(getattr(p, "root", ""))
        collapsed = []
        for part in parts:
            if part in ("", ".", os.sep, "/"):
                continue
            if part == "..":
                if collapsed and collapsed[-1] != "..":
                    collapsed.pop()
                elif not rooted:
                    collapsed.append(part)
                continue
            collapsed.append(part)
        parts = collapsed
    final_part = len(parts) - 1
    for index, part in enumerate(parts):
        if part in ("", ".", os.sep, "/"):
            continue
        if part == "..":
            cur = cur.parent
            continue
        nxt = cur / part
        intermediate = index != final_part
        if os.name == "nt" and intermediate:
            probe = str(nxt) + chr(92)
        else:
            probe = str(nxt)
        try:
            os.lstat(probe)
        except (FileNotFoundError, NotADirectoryError):
            cur = nxt
            continue
        try:
            if os.name == "nt" and intermediate:
                resolver = getattr(os.path, "_getfinalpathname", None)
                if resolver is not None:
                    text = resolver(probe)
                    # _getfinalpathname 返回 \\?\ 扩展拼写。普通输出（verbatim=False）
                    # 去掉前缀，让最后一段重新按 Win32 普通语义解析（b.pxl. 作为末段
                    # 写成无点兄弟，而不是命中逐字尾点源，F50-04）；显式逐字输出
                    # （verbatim=True）保留前缀，缺失叶按字面身份判断（F53-01）。
                    if not verbatim:
                        if text[:8].upper() == "\\\\?\\UNC\\":
                            text = chr(92) * 2 + text[8:]
                        elif text[:4] == chr(92) * 2 + "?" + chr(92):
                            text = text[4:]
                    cur = Path(text)
                else:
                    cur = _realpath(probe)
            else:
                cur = _realpath(nxt)
        except (FileNotFoundError, NotADirectoryError, RuntimeError):
            cur = nxt
    return cur


def host_identity(path):
    r"""输出/源文件别名判定用的宿主身份：(规范比较键, (dev, ino) 或 None)。

    身份探测与发布阶段使用同一路径拼写：尾随 ``/``、``/.`` 与 ``//?/`` 前缀都按
    ``Path(candidate)`` 规范化（F50-02、F51-02）；已存在路径按宿主真实 (dev, ino)
    判定，明确缺失的路径再按 staging 会创建的父目录推算最终落点（F51-03）。
    非缺失类的宿主错误向上抛出，不能当作“不存在”（F51-01）。
    """
    raw = str(path)
    if os.name == "nt":
        text = _to_extended_text(raw) if raw.startswith(NT_PREFIX) else str(Path(raw))
    else:
        text = str(Path(raw))
    try:
        info = os.stat(text)
    except (FileNotFoundError, NotADirectoryError):
        info = None
    if info is not None:
        try:
            resolved = _realpath(text)
        except (FileNotFoundError, NotADirectoryError, RuntimeError):
            resolved = Path(text)
        return _plain(resolved), (info.st_dev, info.st_ino)
    final = _final_write_path(text)
    try:
        info = os.stat(str(final))
    except (FileNotFoundError, NotADirectoryError):
        return _plain(final), None
    try:
        resolved = _realpath(str(final))
    except (FileNotFoundError, NotADirectoryError, RuntimeError):
        resolved = final
    return _plain(resolved), (info.st_dev, info.st_ino)


def build_memory_resolver(root_directory, spelling=None):
    """把磁盘上的一个目录树读成内存 resolver(conformance 的 asset root 即用例目录)。"""
    root = Path(root_directory)
    files = {}
    for path in sorted(root.rglob("*")):
        if not path.is_file():
            continue
        relative = path.relative_to(root).as_posix()
        files[relative] = path.read_bytes()
    return MemoryResolver(files, spelling)
