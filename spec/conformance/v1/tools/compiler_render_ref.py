"""Independent reference oracle for the current component suite.

The oracle accepts only wire version 1. It reuses deterministic raster, blend,
JSON, and digest helpers from the base reference oracle, while implementing
assets, parameters, bindings, logical paths, dependency graphs, and session
budgets here. It never imports compiler production code.

Use ``--selftest`` for version/error dispatch checks, or pass an entry document.
"""
import json
import os
import re
import stat
import sys
from pathlib import Path

# 生产实现接受任意长度的规范十进制整数;Python 3.11+ 默认把 int<->str 限制在 4300 位,
# 关掉它才能让 4301 位的绑定值在 oracle 里与 C++/Java 一样通过(越界只在数值阶段报 PXL002)。
if hasattr(sys, "set_int_max_str_digits"):
    sys.set_int_max_str_digits(0)

_BASE_TOOLS = Path(__file__).resolve().parents[2] / "tools"
if str(_BASE_TOOLS) not in sys.path:
    sys.path.insert(0, str(_BASE_TOOLS))

import pxl_render_ref as base  # noqa: E402  (base reference oracle;复用表见文件头)

# --------------------------------------------------------------------------
# 版本分派(§2)
# --------------------------------------------------------------------------

#: §2:version 的通用分派域,十进制整数 0..65535。
VERSION_MIN = 0
VERSION_MAX = 65535

#: 本 oracle **声明支持**的版本。PXL v1 的能力是一次性发布的(PXL.md §1.1),所以这里
#: 没有“部分支持”的中间态:实现了 version 1 的哪一部分都不算支持它。
#: 注意:能力档案 -> 语料组的映射**不在**这里,那是 profiles.tsv 的事(§13.2)。
SUPPORTED_VERSIONS = (1,)


def _fail(code, message):
    """按码失败。错误类型直接复用 base oracle 的 PxlRefError,避免出现第二个异常层次。"""
    raise base.PxlRefError(code, message)


def _check_nesting(document):
    """§11.1:JSON 嵌套层数上限 128(根值深度 0,每进一层容器 +1);超出 PXL001。

    与三套生产解析器同判据:在阶段 D 就拒绝,先于版本分派与参数阶段。"""
    stack = [(document, 0)]
    while stack:
        value, depth = stack.pop()
        if depth > 128:
            _fail("PXL001", "JSON 嵌套层数超过 128")
        if isinstance(value, dict):
            for item in value.values():
                stack.append((item, depth + 1))
        elif isinstance(value, list):
            for item in value:
                stack.append((item, depth + 1))


def _check_unicode_scalars(document):
    """§11.2 阶段 D:JSON 字符串(含成员名)不得含孤立代理项。

    Python 的 json 接受 "\\uD800" 这类孤立代理项;三套生产解析器在 JSON 阶段就以
    PXL001 拒绝。合法的代理对在 Python 里已经合成一个码点,所以任何 D800..DFFF
    码点都是孤立的。"""
    stack = [document]
    while stack:
        value = stack.pop()
        if isinstance(value, dict):
            for key, item in value.items():
                if any(0xD800 <= ord(ch) <= 0xDFFF for ch in key):
                    _fail("PXL001", "JSON 字符串含孤立代理项")
                stack.append(item)
        elif isinstance(value, list):
            stack.extend(value)
        elif isinstance(value, str):
            if any(0xD800 <= ord(ch) <= 0xDFFF for ch in value):
                _fail("PXL001", "JSON 字符串含孤立代理项")


def _generic_object_check(data):
    """阶段 D 前半(PXL.md §11.2 第 2 行):与版本无关的通用 JSON 对象检查。

    复用 base oracle 的两个函数,而不是重写:
    * '_decode_utf8' —— UTF-8 可解码,允许并忽略 BOM;
    * '_load_json'   —— 合法 JSON,且同一对象内成员名不得重复。
    两者失败都报 PXL001(与 v0 其余 PXL001 同码,但阶段不同:这里是阶段 D)。
    """
    if not isinstance(data, bytes):
        _fail("PXL001", "入口必须是原始字节(不接收已解码的字符串)")
    text = base._decode_utf8(data)
    try:
        document = base._load_json(text)
    except RecursionError:
        _fail("PXL001", "JSON 嵌套层数超过 128")
    _check_nesting(document)
    _check_unicode_scalars(document)
    if not isinstance(document, dict):
        _fail("PXL001", "顶层必须是 JSON 对象")
    return document


def _read_format(document):
    """阶段 D 后半:读出 format。

    只读出、不判值;取值校验由 dispatch 在版本分派之前完成(与三套生产编译器一致:
    format 非字符串 PXL 一律先报 PXL001,即使 version 本身不受支持)。
    """
    value = document.get("format")
    return value if isinstance(value, str) else None


def _read_version(document):
    """阶段 D 后半:读 version 并校验它在通用分派域内(§2)。

    §2 的分派域表第一行:缺失、类型类别不符、非整数值、负数、超过 65535 一律 **PXL001**
    (不是 PXL002 —— PXL002 管的是“已分派之后”的数值域)。
    """
    if "version" not in document:
        _fail("PXL001", "缺少 version:无法分派")
    value = document["version"]
    if isinstance(value, bool) or not base._is_number(value):
        _fail("PXL001", "version 的类型不是数字")
    if isinstance(value, base._BigInt):
        # 超过 18 位的整数字面量:不构造 int,按量级直接判出通用分派域。
        digits = value.text[1:] if value.text.startswith("-") else value.text
        if len(digits) > 19 or (len(digits) == 19 and digits > "9223372036854775808"):
            _fail("PXL001", "version %s 越出通用分派域 %d..%d"
                  % (value.text, VERSION_MIN, VERSION_MAX))
        value = int(value.text)
    elif not isinstance(value, int):
        # Decimal(JSON 带小数的字面量):整数值才合法,按原始词法精确判定(§12 / base §3.8)
        if not value.is_finite() or value != value.to_integral_value():
            _fail("PXL001", "version 不是整数值: %s" % (value,))
        if not value.is_zero() and value.adjusted() > 6:
            # 零的 adjusted() 反映存储指数(0e7 → 7),数学上仍是 0,应落到 PXL007。
            _fail("PXL001", "version %s 越出通用分派域 %d..%d"
                  % (value, VERSION_MIN, VERSION_MAX))
        value = int(value)
    if value < VERSION_MIN or value > VERSION_MAX:
        _fail("PXL001", "version %s 越出通用分派域 %d..%d"
              % (base._int_text(value), VERSION_MIN, VERSION_MAX))
    return value


def dispatch(data):
    """阶段 D:通用 JSON 对象检查 -> 读 format 与 version -> 返回 (version, document)。

    本函数是 v1 oracle 唯一“新的判定逻辑”,也是**骨架的唯一实质内容**。
    """
    # §11.1 例外条款:文档字节上限在 JSON 解析之前判(超限文档不得先被解析)。
    if len(data) > (64 << 20):
        _fail("PXL002", "文档 UTF-8 字节数 %d 超过 64 MiB" % len(data))
    document = _generic_object_check(data)
    if _read_format(document) != "PXL":
        _fail("PXL001", "format 必须是字符串 PXL")
    return _read_version(document), document


# --------------------------------------------------------------------------
# 各版本的渲染入口(阶段 2/3/4 逐个补齐)
# --------------------------------------------------------------------------

#: 当前这次渲染的 resolver 与基准目录(单线程 oracle,调用 render_entry 时设置)。
_CURRENT = {"resolver": None, "base": None, "bindings": None, "raster": 0,
            "nodes": set(), "validated": {}, "rendered": {},
            "budget": {"nodes": False, "files": False, "bytes": False, "raster": False},
            "files": set(), "bytes": 0}


def _render_version_1(data, document):
    """version 1:参数替换 + asset 解析 + 渲染。

    复用边界(规范 §13.4):光栅仍只经 base oracle —— 图层混合直接调 base._blend_layer,
    本文件在 base raster semantics 上增加 current component semantics:
    参数白名单替换、逻辑路径、依赖遍历(含循环)、asset stamp 的位图写入。
    八条 op 的绘制委托给 base._apply_op; asset stamp 先经 PXL 子文档绘制再叠到位图。
    """
    resolver = _CURRENT["resolver"]
    if resolver is None:
        raise NotImplementedError(
            "version 1 需要 resolver: 请用 render_entry(base_dir, entry, bindings);"
            " direct render_text requires a resolver.")
    return _render_pxl(data, resolver, _CURRENT["base"], [], _CURRENT["bindings"] or {})


_ALLOWED = set("abcdefghijklmnopqrstuvwxyz0123456789-_./")


def _normalize_path(text, where="path"):
    if not isinstance(text, str) or not text:
        _fail("PXL008", "%s 为空" % where)
    for ch in text:
        if ch not in _ALLOWED:
            _fail("PXL008", "%s 出现非法字符 %r(只允许 a-z 0-9 - _ . /)" % (where, ch))
    if text.startswith("/") or text.endswith("/"):
        _fail("PXL008", "%s 不得以 / 开头或结尾: %s" % (where, text))
    stack = []
    for segment in text.split("/"):
        if not segment:
            _fail("PXL008", "%s 含空段: %s" % (where, text))
        if len(segment) > 255:
            _fail("PXL008", "%s 的某段超过 255 字节: %s" % (where, text))
        if segment == ".":
            _fail("PXL008", "%s 不得出现 . 段: %s" % (where, text))
        if segment == "..":
            if not stack:
                _fail("PXL008", "%s 规范化时弹出根(字符串层逃逸): %s" % (where, text))
            stack.pop()
            continue
        stack.append(segment)
    if not stack:
        _fail("PXL008", "%s 规范化后为空: %s" % (where, text))
    out = "/".join(stack)
    if len(out) > 4096:
        _fail("PXL008", "%s 超过 4096 字节" % where)
    return out


def _resolve_path(base_document, reference):
    head = base_document.rsplit("/", 1)[0] + "/" if "/" in base_document else ""
    return _normalize_path(head + reference, "asset path")


def _lexical_parts(text):
    """拆路径分量并消解结构性 . 与 ..；保留分量自身的尾点/尾空格。"""
    parts = []
    for part in text.split("\\"):
        if part in ("", "."):
            continue
        if part == "..":
            if parts:
                parts.pop()
            continue
        parts.append(part)
    return parts


def _windows_lexical_absolute(text):
    """词法绝对化：只消解结构性的 . 与 ..，保留分量自身的尾点/尾空格（F52-06）。"""
    text = text.replace("/", "\\")
    drive, rest = os.path.splitdrive(text)
    cwd = os.getcwd().replace("/", "\\")
    cwd_drive, cwd_rest = os.path.splitdrive(cwd)
    if not drive:
        if text.startswith("\\"):
            drive = cwd_drive
            rest = text.lstrip("\\")
        else:
            drive = cwd_drive
            rest = cwd_rest.strip("\\") + "\\" + text
    elif not rest.startswith("\\"):
        if drive.startswith("\\\\"):
            rest = "\\" + rest
        elif drive.lower() == cwd_drive.lower():
            rest = cwd_rest.strip("\\") + "\\" + rest
        else:
            rest = os.path.abspath(drive + ".")[len(drive):].strip("\\") + "\\" + rest
    return drive + "\\" + "\\".join(_lexical_parts(rest))


def _windows_host_text(text):
    r"""Windows 扩展长度拼写：绝对化 + \\?\ 前缀（UNC 用 \\?\UNC\）。"""
    raw = text.replace("/", "\\")
    low = raw.lower()
    if low.startswith("\\\\?\\") or low.startswith("\\??\\"):
        rest = raw[4:]
        low_rest = rest.lower()
        if low_rest.startswith("unc\\"):
            absolute = "\\\\" + rest[4:]
        elif low_rest.startswith("volume{") and "}" in rest:
            # F53-02：卷 GUID 根是合法绝对路径（\\?\Volume{GUID}\...）。去掉前缀后
            # 不能当相对路径拼到 cwd；保留卷根，只清理其后的路径分量。
            end = rest.index("}") + 1
            # F54-02：`} 后必须紧跟根分隔符；缺少它时原路径在宿主上不存在，
            # 不能再自动补反斜杠把它变成有效目录。
            if end >= len(rest) or rest[end] != "\\":
                return "\\\\?\\" + rest
            root = rest[:end]
            tail = "\\".join(_lexical_parts(rest[end:]))
            return "\\\\?\\" + root + "\\" + tail
        else:
            absolute = _windows_lexical_absolute(rest)
    else:
        absolute = _windows_lexical_absolute(raw)
    if absolute.startswith("\\\\"):
        return "\\\\?\\UNC\\" + absolute[2:]
    return "\\\\?\\" + absolute

class _DirResolver(object):
    """从目录读素材:逻辑路径 -> 文件字节。拼写不匹配与缺失分别报 PXL008 / PXL009。"""

    def __init__(self, base_dir):
        self.base = Path(base_dir)
        self.spelling = {}
        spelling_path = self.base / "spelling.tsv"
        if self._is_file(spelling_path):
            with open(self._host_text(spelling_path), "r", encoding="utf-8") as stream:
                for line in stream.read().splitlines():
                    if line and "\t" in line:
                        logical_name, actual_name = line.split("\t", 1)
                        self.spelling[logical_name] = actual_name

    # -- 宿主拼写（R9-5）----------------------------------------------------
    # Windows 上 Path.is_file()/read_bytes() 走普通 Win32 规范化，会把分量末尾的
    # 点/空格削掉：目录项明明叫 paint.pxl.，读到的是无点兄弟 paint.pxl。目录枚举、
    # 类型判断与读取必须用同一个逐字拼写（\\?\ 扩展前缀）。F52-05/06：相对基目录的
    # ".."、根相对 \src\... 与 UNC 根也要先变成真正的绝对逐字路径。
    @staticmethod
    def _host_text(path):
        text = str(path)
        if sys.platform != "win32":
            return text
        return _windows_host_text(text)

    @classmethod
    def _names(cls, path):
        try:
            return sorted(os.listdir(cls._host_text(path)))
        except OSError:
            return []

    @classmethod
    def _is_dir(cls, path):
        try:
            return stat.S_ISDIR(os.stat(cls._host_text(path)).st_mode)
        except OSError:
            return False

    @classmethod
    def _is_file(cls, path):
        try:
            return stat.S_ISREG(os.stat(cls._host_text(path)).st_mode)
        except OSError:
            return False

    @classmethod
    def _read_bytes(cls, path):
        with open(cls._host_text(path), "rb") as stream:
            return stream.read()

    def read(self, logical):
        actual = self.spelling.get(logical, logical)
        if actual != logical:
            target = self.base.joinpath(*actual.split("/"))
            if self._is_file(target):
                _fail("PXL008", "依赖的实际拼写与逻辑路径不符: %s" % logical)
            _fail("PXL009", "依赖不存在: %s" % logical)
        # 逐段按目录项的真实拼写匹配(与 C++/Java resolver 同判据):精确命中才 OK;
        # 只有 ASCII 折叠后相等、且整条折叠路径确实落到常规文件 -> PXL008,否则 PXL009。
        # 不依赖宿主文件系统是否大小写敏感,也不使用 Unicode 折叠(§8.2:仅 ASCII A-Z <-> a-z)。
        status, target = self._walk(logical.split("/"))
        if status == "missing":
            _fail("PXL009", "依赖不存在: %s" % logical)
        if status == "folded":
            _fail("PXL008", "依赖的实际拼写与逻辑路径不符: %s" % logical)
        return self._read_bytes(target)

    def _walk(self, segments):
        """显式栈深度优先:精确分支优先,折叠兄弟项按名字排序;返回 (status, path)。

        不用递归:合法逻辑路径最长 4096 字节,段数可以远超 Python 的递归预算。"""
        def candidates(current, segment):
            if not self._is_dir(current):
                return []
            names = self._names(current)
            out = []
            if segment in names:
                out.append((current / segment, False))
            folded = _ascii_fold(segment)
            for name in names:
                if name != segment and _ascii_fold(name) == folded:
                    out.append((current / name, True))
            return out

        # 帧:[current, index, folded_any, candidates, next_pos]
        stack = [[self.base, 0, False, candidates(self.base, segments[0]), 0]]
        while stack:
            frame = stack[-1]
            if frame[4] >= len(frame[3]):
                stack.pop()
                continue
            nxt, is_folded = frame[3][frame[4]]
            frame[4] += 1
            folded_any = frame[2] or is_folded
            index = frame[1]
            if index + 1 == len(segments):
                if self._is_file(nxt):
                    return ("folded" if folded_any else "ok", nxt)
                continue
            child = candidates(nxt, segments[index + 1])
            if child:
                stack.append([nxt, index + 1, folded_any, child, 0])
        return ("missing", None)


_TYPE_NAMES = ("color", "integer", "boolean", "asset", "sprite")
_TOP_LEVEL_MEMBERS = ("format", "version", "width", "height", "encoding",
                      "palette", "layers", "sprites", "assets", "params")
_LAYER_MEMBERS = ("name", "blend", "ops")
_BLEND_NAMES = ("normal", "multiply", "mask")
_OP_NAMES = ("fill", "rect", "pixel", "line", "grid", "mirror", "erase", "stamp")
_OP_INT_FIELDS = {
    "fill": ("slot",),
    "rect": ("x", "y", "w", "h", "slot"),
    "pixel": ("x", "y", "slot"),
    "line": ("x0", "y0", "x1", "y1", "slot"),
    "grid": ("x", "y"),
    "erase": ("x", "y", "w", "h"),
    "stamp": ("x", "y"),
}
_OP_REQUIRED = {
    "fill": ("op", "slot"),
    "rect": ("op", "x", "y", "w", "h", "slot"),
    "pixel": ("op", "x", "y", "slot"),
    "line": ("op", "x0", "y0", "x1", "y1", "slot"),
    "grid": ("op", "x", "y", "grid"),
    "erase": ("op", "x", "y", "w", "h"),
    "stamp": ("op", "x", "y"),
}
_OP_OPTIONAL = {
    "fill": (), "rect": (), "pixel": (), "line": (), "grid": (), "erase": (),
    "stamp": ("flipX", "flipY", "sprite", "asset"),
}
_MIRROR_FROM = ("x", "y", "w", "h")
_MIRROR_TO = ("x", "y")
_CHAR_TOKENS = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxy"
_HEX_DIGITS = "0123456789ABCDEF"
_PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"


def _is_int(value):
    return (isinstance(value, (int, base._BigInt))
            and not isinstance(value, bool))


def _canonical_text(value):
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (int, base._BigInt)):
        return base._int_text(value)
    return value


def _identity_key(bound):
    """规范 bindings 的稳定表示(渲染节点身份,§9.2)。"""
    parts = []
    for name in sorted(bound):
        parts.append(name + "=" + _canonical_text(bound[name]))
    return ";".join(parts)


class _Forwarded(object):
    """父文档参引转发进子文档参数映射时保留来源声明类型(§6.3 转发类型一致)。"""

    __slots__ = ("value", "type_name")

    def __init__(self, value, type_name):
        self.value = value
        self.type_name = type_name


def _ascii_fold(text):
    """仅 ASCII A-Z -> a-z 的折叠(§8.2);非 ASCII 字符原样保留。"""
    out = []
    for ch in text:
        if "A" <= ch <= "Z":
            out.append(chr(ord(ch) + 32))
        else:
            out.append(ch)
    return "".join(out)


def _is_name(text):
    if not isinstance(text, str) or not text or len(text) > 64:
        return False
    if not ("a" <= text[0] <= "z"):
        return False
    return all(("a" <= ch <= "z") or ("0" <= ch <= "9") or ch == "_" for ch in text[1:])


def _is_symbol_name(text):
    if not isinstance(text, str) or not text:
        return False
    if not ("a" <= text[0] <= "z"):
        return False
    return all(("a" <= ch <= "z") or ("0" <= ch <= "9") or ch in "_-" for ch in text[1:])


def _declared_names(document):
    if "params" not in document:
        return {}
    params = document["params"]
    # 顶层 params 存在时必须先是对象:先于任何参引扫描/替换报 PXL001(显式 null 不是缺字段)。
    if not isinstance(params, dict):
        _fail("PXL001", "params 必须是对象(显式 null 不是缺字段)")
    return params


def _declared_types(params):
    out = {}
    for name, decl in params.items():
        if isinstance(decl, dict) and decl.get("type") in _TYPE_NAMES:
            out[name] = decl["type"]
    return out


def _check_default(name, type_name, value, document):
    if type_name == "color":
        # fullmatch: Python 的 `$` 会匹配结尾换行之前的位置,"FFFFFFFF\n" 必须被拒。
        if not isinstance(value, str) or not re.fullmatch(r"[0-9A-F]{8}", value):
            _fail("PXL012", "参数 %r 的默认颜色必须是八位大写 RGBA 十六进制" % (name,))
        return
    if type_name == "integer":
        if not _is_int(value):
            _fail("PXL012", "参数 %r 的默认值不是整数" % (name,))
        return
    if type_name == "boolean":
        if not isinstance(value, bool):
            _fail("PXL012", "参数 %r 的默认值不是布尔" % (name,))
        return
    table = document.get("assets") if type_name == "asset" else document.get("sprites")
    # 生产实现(三套编译器)在阶段 P 只查「是不是本文档已声明的名字」,不套参数名规则:
    # sprite 名允许连字符;声明名本身的语法由阶段 4 结构检查按各自语法判(PXL001)。
    if not isinstance(value, str) or not isinstance(table, dict) or value not in table:
        _fail("PXL012", "参数 %r 的默认 %s 名字未在本文件声明: %r"
              % (name, type_name, value))


def _check_no_reference(value, where):
    if isinstance(value, str):
        if value.startswith("$"):
            _fail("PXL012", "参引出现在白名单之外的字段: %r" % (where,))
        return
    if isinstance(value, list):
        for item in value:
            _check_no_reference(item, where)
        return
    if isinstance(value, dict):
        for item in value.values():
            _check_no_reference(item, where)


def _sub_ref(values, params, declared_types, value, expected_type, where):
    if isinstance(value, str):
        if not value.startswith("$"):
            return value
        name = value[1:]
        if not _is_name(name):
            _fail("PXL012", "参引语法非法: %r(%s)" % (value, where))
        if name not in params:
            _fail("PXL012", "引用了未声明的参数: %r" % (name,))
        if name not in values:
            # 形状非法的声明(多余成员/非法 type)在阶段 P 被跳过;仍显式参引它时
            # 没有可替换的值,与三套生产编译器同为 PXL012。
            _fail("PXL012", "引用了未声明的参数: %r" % (name,))
        if declared_types[name] != expected_type:
            _fail("PXL012", "参数 %r 的类型与该位置不符(需要 %s): %s"
                  % (name, expected_type, where))
        return values[name]
    if isinstance(value, (list, dict)):
        _check_no_reference(value, where)
    return value


def _json_kind(value):
    if isinstance(value, bool):
        return "boolean"
    if isinstance(value, (int, base._BigInt)):
        return "integer"
    if isinstance(value, str):
        return "string"
    return "number"


def _sub_forward(values, params, declared_types, value, where):
    # 映射值 null/数组/对象是结构错 PXL001(§5.2),但属于阶段 4:这里原样保留,
    # 让阶段 P 的参引错误(PXL012)先报,再由 _validate_structure 拒绝。
    if value is None:
        return None
    if isinstance(value, str):
        if not value.startswith("$"):
            return _Forwarded(value, "string")
        name = value[1:]
        if not _is_name(name):
            _fail("PXL012", "参引语法非法: %r(%s)" % (value, where))
        if name not in params:
            _fail("PXL012", "引用了未声明的参数: %r" % (name,))
        if name not in values:
            _fail("PXL012", "引用了未声明的参数: %r" % (name,))
        return _Forwarded(values[name], declared_types[name])
    if isinstance(value, (list, dict)):
        _check_no_reference(value, where)
        return value
    return _Forwarded(value, _json_kind(value))


def _sub_assets(values, params, declared_types, assets):
    out = {}
    for name, decl in assets.items():
        if not isinstance(decl, dict):
            _check_no_reference(decl, name)
            out[name] = decl
            continue
        new_decl = {}
        for member, member_value in decl.items():
            if member == "params" and isinstance(member_value, dict):
                new_params = {}
                for key, item in member_value.items():
                    new_params[key] = _sub_forward(
                        values, params, declared_types, item,
                        "assets.%s.params.%s" % (name, key))
                new_decl[member] = new_params
            else:
                _check_no_reference(member_value, "assets.%s.%s" % (name, member))
                new_decl[member] = member_value
        out[name] = new_decl
    return out


def _sub_op(values, params, declared_types, op):
    if not isinstance(op, dict):
        _check_no_reference(op, "op")
        return op
    kind = op.get("op")
    if not isinstance(kind, str):
        kind = None
    integers = _OP_INT_FIELDS.get(kind, ())
    out = {}
    for member, member_value in op.items():
        where = "%s.%s" % (kind, member)
        if member == "op":
            _check_no_reference(member_value, where)
            out[member] = member_value
        elif member in integers:
            out[member] = _sub_ref(values, params, declared_types, member_value,
                                   "integer", where)
        elif kind == "stamp" and member in ("flipX", "flipY"):
            out[member] = _sub_ref(values, params, declared_types, member_value,
                                   "boolean", where)
        elif kind == "stamp" and member == "asset":
            out[member] = _sub_ref(values, params, declared_types, member_value,
                                   "asset", where)
        elif kind == "stamp" and member == "sprite":
            out[member] = _sub_ref(values, params, declared_types, member_value,
                                   "sprite", where)
        elif (kind == "mirror" and member in ("from", "to")
              and isinstance(member_value, dict)):
            allowed = _MIRROR_FROM if member == "from" else _MIRROR_TO
            point = {}
            for point_member, point_value in member_value.items():
                point_where = "mirror.%s.%s" % (member, point_member)
                if point_member in allowed:
                    point[point_member] = _sub_ref(
                        values, params, declared_types, point_value,
                        "integer", point_where)
                else:
                    _check_no_reference(point_value, point_where)
                    point[point_member] = point_value
            out[member] = point
        else:
            _check_no_reference(member_value, where)
            out[member] = member_value
    return out


def _sub_layer(values, params, declared_types, layer):
    if not isinstance(layer, dict):
        _check_no_reference(layer, "layer")
        return layer
    out = {}
    for member, member_value in layer.items():
        if member == "ops" and isinstance(member_value, list):
            out[member] = [_sub_op(values, params, declared_types, op)
                           for op in member_value]
        else:
            _check_no_reference(member_value, "layer.%s" % (member,))
            out[member] = member_value
    return out


def _params_and_substitute(document, bindings):
    """阶段 P(§11.2 第 3 行):默认值、bindings、参引语法/白名单/类型,并完成替换。"""
    params = _declared_names(document)
    declared_types = _declared_types(params)
    values = {}
    for name in bindings:
        # 只认「已识别类型」的声明:type 非法的条目在阶段 P 被跳过,绑定它同样是 PXL012
        # (与三套生产编译器一致),不能因为它在原始 params 对象里就放行。
        if name not in declared_types:
            _fail("PXL012", "绑定了未声明的参数: %r" % (name,))
    for name in sorted(params):
        decl = params[name]
        if not isinstance(decl, dict) or decl.get("type") not in _TYPE_NAMES:
            continue  # 声明语法错 -> 阶段 4 PXL001
        type_name = decl["type"]
        # 只有名字合法、成员集合恰好是 {type, default?} 的声明才在阶段 P 按必需参数处理;
        # 形状非法的条目(非法名字/多余成员)留给阶段 4 的 PXL001。
        strict_shape = _is_name(name) and all(
            member in ("type", "default") for member in decl)
        if "default" in decl:
            _check_default(name, type_name, decl["default"], document)
            values[name] = decl["default"]
        if name in bindings:
            raw_value = bindings[name]
            if isinstance(raw_value, _Forwarded):
                kind = raw_value.type_name
                if kind != type_name and not (kind == "string" and type_name in
                                              ("color", "asset", "sprite")):
                    _fail("PXL012", "参数 %r 的转发值类型 %s 与声明类型 %s 不符"
                          % (name, kind, type_name))
                raw_value = raw_value.value
            if isinstance(raw_value, bool):
                if type_name != "boolean":
                    _fail("PXL012", "参数 %r 的绑定值类型不是 %s" % (name, type_name))
                raw = "true" if raw_value else "false"
            elif isinstance(raw_value, (int, base._BigInt)):
                if type_name != "integer":
                    _fail("PXL012", "参数 %r 的绑定值类型不是 %s" % (name, type_name))
                raw = base._int_text(raw_value)
            elif isinstance(raw_value, str):
                raw = raw_value
            else:
                _fail("PXL012", "参数 %r 的绑定值类型非法" % (name,))
            values[name] = _literal(name, type_name, raw, document)
        elif "default" not in decl:
            if not strict_shape:
                continue  # 形状非法且无 default -> 阶段 4 PXL001
            _fail("PXL012", "缺少必需参数: %r" % name)
    out = {}
    for name, value in document.items():
        if name == "params":
            # 参引白名单不覆盖参数声明:default 与未知成员里的 '$' 字符串一律阶段 P 报 PXL012。
            _check_no_reference(value, "params")
            out[name] = value
        elif name == "palette" and isinstance(value, list):
            out[name] = [_sub_ref(values, params, declared_types, item,
                                  "color", "palette[%d]" % index)
                         for index, item in enumerate(value)]
        elif name == "layers" and isinstance(value, list):
            out[name] = [_sub_layer(values, params, declared_types, layer)
                         for layer in value]
        elif name == "assets" and isinstance(value, dict):
            out[name] = _sub_assets(values, params, declared_types, value)
        else:
            _check_no_reference(value, name)
            out[name] = value
    return out, values


def _literal(name, type_name, text, document):
    if type_name == "color":
        if not re.fullmatch(r"[0-9A-F]{8}", text):
            _fail("PXL012", "参数 %r 的颜色必须是八位大写 RGBA 十六进制: %s" % (name, text))
        return text
    if type_name == "integer":
        # fullmatch: `$` 会放过结尾换行("1\n")。手工十进制解析避开 Python 3.11+ 的
        # int() 4300 位上限:生产实现接受任意长度的规范十进制整数,越界只在数值阶段报 PXL002。
        if not re.fullmatch(r"-?(0|[1-9][0-9]*)", text):
            _fail("PXL012", "参数 %r 的整数形式非法: %s" % (name, text))
        negative = text.startswith("-")
        digits = text[1:] if negative else text
        if len(digits) > base._INT_FAST_DIGITS:
            return base._BigInt(text)
        value = 0
        for ch in digits:
            value = value * 10 + (ord(ch) - 48)
        return -value if negative else value
    if type_name == "boolean":
        if text not in ("true", "false"):
            _fail("PXL012", "参数 %r 的布尔值只能是 true/false: %s" % (name, text))
        return text == "true"
    # asset / sprite 的绑定值只查「是不是本文档已声明的名字」:生产实现不套参数名规则,
    # sprite 名允许连字符;声明名本身的语法由阶段 4 的结构检查判(PXL001)。
    table = document.get("assets" if type_name == "asset" else "sprites")
    if not isinstance(table, dict) or text not in table:
        _fail("PXL012", "参数 %r 引用了未声明的 %s: %s" % (name, type_name, text))
    return text


def _row_array_shape(value, where):
    if not isinstance(value, list) or not value:
        _fail("PXL001", "%s 行数组必须非空" % (where,))
    length = None
    for row in value:
        if not isinstance(row, str) or not row:
            _fail("PXL001", "%s 的每一行必须是非空字符串" % (where,))
        if length is None:
            length = len(row)
        elif len(row) != length:
            _fail("PXL001", "%s 的各行长度必须相等" % (where,))


def _is_number(value):
    return base._is_number(value)


def _validate_structure(document):
    """阶段 4(core 阶段 3):成员集合、类型类别、format/version、params 名字/成员/type 域。"""
    for member in document:
        if member not in _TOP_LEVEL_MEMBERS:
            _fail("PXL001", "未定义的顶层成员: %r" % (member,))
    if document.get("format") != "PXL":
        _fail("PXL001", "format 必须等于 PXL")
    if document.get("version") != 1:
        _fail("PXL001", "version 必须等于 1")
    for side in ("width", "height"):
        if not _is_number(document.get(side)):
            _fail("PXL001", "%s 的类型必须是数字" % (side,))
    if not isinstance(document.get("encoding"), str):
        _fail("PXL001", "encoding 必须是字符串")
    layers = document.get("layers")
    if not isinstance(layers, list) or not layers:
        _fail("PXL001", "layers 必须是非空数组")
    if "palette" in document:
        palette = document["palette"]
        if not isinstance(palette, list):
            _fail("PXL001", "palette 必须是数组")
        for item in palette:
            if not isinstance(item, str):
                _fail("PXL001", "palette 项必须是字符串")
    if "params" in document:
        params = document["params"]
        if not isinstance(params, dict):
            _fail("PXL001", "params 必须是对象(显式 null 不是缺字段)")
        for name, decl in params.items():
            if not _is_name(name):
                _fail("PXL001", "参数名不匹配 [a-z][a-z0-9_]{0,63}: %r" % (name,))
            if not isinstance(decl, dict):
                _fail("PXL001", "参数 %r 的声明必须是对象" % (name,))
            for member in decl:
                if member not in ("type", "default"):
                    _fail("PXL001", "参数 %r 出现未定义字段: %r" % (name, member))
            if "type" not in decl or decl["type"] not in _TYPE_NAMES:
                _fail("PXL001", "参数 %r 的 type 取值非法或缺失" % (name,))
    if "assets" in document:
        assets = document["assets"]
        if not isinstance(assets, dict):
            _fail("PXL001", "assets 必须是对象(显式 null 不是缺字段)")
        for name, decl in assets.items():
            if not _is_name(name):
                _fail("PXL001", "asset 名不匹配 [a-z][a-z0-9_]{0,63}: %r" % (name,))
            if not isinstance(decl, dict):
                _fail("PXL001", "asset %r 的声明必须是对象" % (name,))
            for member in decl:
                if member not in ("kind", "path", "params"):
                    _fail("PXL001", "asset %r 出现未定义字段: %r" % (name, member))
            if decl.get("kind") not in ("pxl", "png"):
                _fail("PXL001", "asset %r 的 kind 缺失或非法: %r"
                      % (name, decl.get("kind")))
            if not isinstance(decl.get("path"), str):
                _fail("PXL001", "asset %r 缺少字符串 path" % (name,))
            if "params" in decl:
                if decl["kind"] == "png":
                    _fail("PXL001", "kind: png 的 asset 不得出现 params")
                if not isinstance(decl["params"], dict):
                    _fail("PXL001", "asset %r 的 params 必须是对象" % (name,))
                for key, value in decl["params"].items():
                    if value is None or isinstance(value, (list, dict)):
                        _fail("PXL001", "asset %r 的参数 %r 映射值必须是标量"
                              % (name, key))
    if "sprites" in document:
        sprites = document["sprites"]
        if not isinstance(sprites, dict):
            _fail("PXL001", "sprites 必须是对象")
        for name, rows in sprites.items():
            if not _is_symbol_name(name):
                _fail("PXL001", "sprite 名非法: %r" % (name,))
            _row_array_shape(rows, "sprites.%s" % (name,))
    seen_names = set()
    for layer in layers:
        if not isinstance(layer, dict):
            _fail("PXL001", "图层必须是对象")
        for member in layer:
            if member not in _LAYER_MEMBERS:
                _fail("PXL001", "图层出现未定义字段: %r" % (member,))
        name = layer.get("name")
        if not _is_symbol_name(name):
            _fail("PXL001", "图层 name 缺失或非法: %r" % (name,))
        if name in seen_names:
            _fail("PXL001", "图层名重复: %r" % (name,))
        seen_names.add(name)
        if layer.get("blend") not in _BLEND_NAMES:
            _fail("PXL001", "blend 缺失或非法: %r" % (layer.get("blend"),))
        ops = layer.get("ops")
        if not isinstance(ops, list):
            _fail("PXL001", "layers[].ops 必须是数组")
        for op in ops:
            if not isinstance(op, dict):
                _fail("PXL001", "op 必须是对象")
            kind = op.get("op")
            if not isinstance(kind, str):
                _fail("PXL001", "op 缺失或不是字符串: %r" % (kind,))
            if kind not in _OP_NAMES:
                continue  # 未知 op 的专属检查留到阶段 9 PXL004
            keys = set(op.keys())
            if kind == "stamp":
                has_sprite = "sprite" in keys
                has_asset = "asset" in keys
                if has_sprite == has_asset:
                    _fail("PXL001", "stamp 必须恰好出现 sprite/asset 之一")
            if kind == "mirror":
                required = set(("op", "from", "to"))
                allowed = required | set(("flipX", "flipY"))
                if not required <= keys or not keys <= allowed:
                    _fail("PXL001", "mirror 的成员集合不符合参数集合")
                for point_name, point_keys in (("from", _MIRROR_FROM), ("to", _MIRROR_TO)):
                    point = op[point_name]
                    if not isinstance(point, dict) or set(point.keys()) != set(point_keys):
                        _fail("PXL001", "mirror.%s 的成员集合不符合定义" % (point_name,))
                    for point_member in point_keys:
                        if not _is_number(point[point_member]):
                            _fail("PXL001", "mirror.%s.%s 的类型必须是数字"
                                  % (point_name, point_member))
                for flip in ("flipX", "flipY"):
                    if flip in op and not isinstance(op[flip], bool):
                        _fail("PXL001", "mirror.%s 必须是布尔" % (flip,))
                continue
            required = set(_OP_REQUIRED[kind])
            allowed = required | set(_OP_OPTIONAL.get(kind, ()))
            if not required <= keys or not keys <= allowed:
                _fail("PXL001", "%s 的成员集合不符合参数集合: %r" % (kind, sorted(keys)))
            for member in _OP_INT_FIELDS.get(kind, ()):
                if not _is_number(op[member]):
                    _fail("PXL001", "%s.%s 的类型必须是数字" % (kind, member))
            if kind == "grid":
                _row_array_shape(op["grid"], "grid.grid")
            if kind == "stamp":
                for flip in ("flipX", "flipY"):
                    if flip in op and not isinstance(op[flip], bool):
                        _fail("PXL001", "stamp.%s 必须是布尔" % (flip,))
                source = "asset" if "asset" in op else "sprite"
                if not isinstance(op[source], str):
                    _fail("PXL001", "stamp.%s 必须是字符串" % (source,))


def _validate_encoding(document):
    """阶段 5:encoding 取值。"""
    if document["encoding"] not in ("char", "index", "index4"):
        _fail("PXL003", "encoding 取值非法: %r" % (document["encoding"],))


def _check_token_rows(rows, encoding):
    if encoding == "char":
        allowed = set(_CHAR_TOKENS) | set(".")
        for row in rows:
            for ch in row:
                if ch not in allowed:
                    _fail("PXL001", "char 档 token 字符非法: %r" % (ch,))
        return
    width = 2 if encoding == "index" else 4
    allowed = set(_HEX_DIGITS)
    for row in rows:
        if len(row) % width != 0:
            _fail("PXL001", "行字符数不是 token 宽度的正整数倍: %r" % (row,))
        for ch in row:
            if ch not in allowed:
                _fail("PXL001", "%s 档 token 含非法字符: %r" % (encoding, ch))


def _validate_tokens(document):
    """阶段 6:依赖 token 宽度的行字符数与字符集检查。"""
    encoding = document["encoding"]
    for layer in document["layers"]:
        for op in layer["ops"]:
            if op.get("op") == "grid":
                _check_token_rows(op["grid"], encoding)
    sprites = document.get("sprites")
    if isinstance(sprites, dict):
        for rows in sprites.values():
            _check_token_rows(rows, encoding)


def _validate_numeric(document):
    """阶段 7:数值域(文档级声明数上限 + 已知 op 整数域)。"""
    for side in ("width", "height"):
        value = base._as_int(document.get(side), side)
        if value < 1 or value > 65536:
            _fail("PXL002", "%s 越出 1..65536: %s" % (side, base._int_text(value)))
        document[side] = value
    params = document.get("params")
    if isinstance(params, dict) and len(params) > 256:
        _fail("PXL002", "params 声明数 %d 超过上限 256" % len(params))
    assets = document.get("assets")
    if isinstance(assets, dict) and len(assets) > 4096:
        _fail("PXL002", "assets 声明数 %d 超过上限 4096" % len(assets))
    # 文档级资源上限(§10.1,与 validator.cpp phase_numbers 同序同值):面积先于派生档位,
    # 所以 2049x2048 + encoding=index 必须报 PXL002 而不是 PXL003。
    area = document["width"] * document["height"]
    if area > (1 << 22):
        _fail("PXL002", "width × height = %d 超过 2^22" % area)
    layer_count = len(document["layers"])
    if layer_count > 256:
        _fail("PXL002", "图层数 %d 超过 256" % layer_count)
    if layer_count * area > (1 << 24):
        _fail("PXL002", "图层数 × 面积 = %d 超过 2^24" % (layer_count * area))
    sprites = document.get("sprites")
    if isinstance(sprites, dict):
        if len(sprites) > 4096:
            _fail("PXL002", "sprites 项数 %d 超过 4096" % len(sprites))
        token_width = _token_width(document["encoding"])
        for sprite_name, rows in sprites.items():
            if len(rows) > 65536:
                _fail("PXL002", "sprite %r 有 %d 行,超过 65536" % (sprite_name, len(rows)))
            for row_index, row in enumerate(rows):
                tokens = len(row) // token_width
                if tokens > 65536:
                    _fail("PXL002", "sprite %r 第 %d 行有 %d 个 token,超过 65536"
                          % (sprite_name, row_index, tokens))
    for layer in document["layers"]:
        if len(layer["ops"]) > 32768:
            _fail("PXL002", "图层 %r 有 %d 条 op,超过 32768"
                  % (layer.get("name"), len(layer["ops"])))
        for op in layer["ops"]:
            kind = op["op"]
            if kind not in _OP_NAMES:
                continue  # 未知 op 的数值域不检查 -> 阶段 9 PXL004
            if kind == "grid":
                token_width = _token_width(document["encoding"])
                for row_index, row in enumerate(op["grid"]):
                    tokens = len(row) // token_width
                    if tokens > 65536:
                        _fail("PXL002", "grid op 第 %d 行有 %d 个 token,超过 65536"
                              % (row_index, tokens))
            if kind == "mirror":
                for point_name, point_keys in (("from", _MIRROR_FROM), ("to", _MIRROR_TO)):
                    point = op[point_name]
                    for point_member in point_keys:
                        where = "mirror.%s.%s" % (point_name, point_member)
                        value = base._as_int(point[point_member], where)
                        if point_member in ("w", "h"):
                            if value < 0 or value > 65536:
                                _fail("PXL002", "%s 越出 0..65536: %s"
                                      % (where, base._int_text(value)))
                        elif value < -65536 or value > 65536:
                            _fail("PXL002", "%s 越出 -65536..65536: %s"
                                  % (where, base._int_text(value)))
                        point[point_member] = value
                continue
            for member in _OP_INT_FIELDS.get(kind, ()):
                where = "%s.%s" % (kind, member)
                value = base._as_int(op[member], where)
                if member in ("x", "y", "x0", "y0", "x1", "y1"):
                    if value < -65536 or value > 65536:
                        _fail("PXL002", "%s 越出 -65536..65536: %s"
                              % (where, base._int_text(value)))
                elif member in ("w", "h"):
                    if value < 0 or value > 65536:
                        _fail("PXL002", "%s 越出 0..65536: %s"
                              % (where, base._int_text(value)))
                elif member == "slot":
                    if value < 0 or value > 65535:
                        _fail("PXL002", "%s 越出 0..65535: %s"
                              % (where, base._int_text(value)))
                op[member] = value
    work = _internal_work(document, document["width"], document["height"])
    if work > (1 << 22):
        _fail("PXL002", "光栅工作 %d 超过 2^22" % work)


def _validate_encoding_consistency(document):
    """阶段 7:声明的 encoding 必须等于 palette 长度派生出的最小档位(§3 档位表)。"""
    count = len(document.get("palette") or [])
    if count >= 65536:
        return  # 无档位可派生,留给容量阶段
    if count <= 61:
        derived = "char"
    elif count <= 255:
        derived = "index"
    else:
        derived = "index4"
    if document["encoding"] != derived:
        _fail("PXL003", "palette 长度 %d 应派生 %s,文档声明 %s"
              % (count, derived, document["encoding"]))


def _validate_op_names(document):
    """阶段 9:op 名是否在八条之内。"""
    for layer in document["layers"]:
        for op in layer["ops"]:
            if op["op"] not in _OP_NAMES:
                _fail("PXL004", "未知 op: %r" % (op["op"],))


def _decode_slot(row, offset, token_width):
    if token_width == 1:
        ch = row[offset]
        if ch == ".":
            return 0
        return _CHAR_TOKENS.index(ch) + 1
    value = 0
    for index in range(token_width):
        value = value * 16 + int(row[offset + index], 16)
    return value


def _check_row_slots(rows, encoding, palette_size, where):
    """阶段 10:行内每个 token 解码出的 slot 不得超过 palette 长度(未引用的 sprite 同样校验)。"""
    token_width = _token_width(encoding)
    for row_index, row in enumerate(rows):
        for offset in range(0, len(row) - token_width + 1, token_width):
            slot = _decode_slot(row, offset, token_width)
            if slot > palette_size:
                _fail("PXL005", "%s 第 %d 行的 token 指向 slot %d,超过 palette 长度 %d"
                      % (where, row_index, slot, palette_size))


def _validate_capacity(document):
    """阶段 10:palette 格式、数值 slot 容量、stamp 名字存在性。"""
    palette = document.get("palette") or []
    if len(palette) > 65535:
        _fail("PXL005", "palette 长度 %d 超过 65535" % len(palette))
    for index, item in enumerate(palette):
        if not re.fullmatch(r"[0-9A-F]{8}", item):
            _fail("PXL005", "palette 项格式非法: %r" % (item,))
        if item == "00000000":
            _fail("PXL005", "palette 第 %d 项是 00000000,与透明 slot 冲突" % (index + 1))
    sprites = document.get("sprites")
    assets = document.get("assets") or {}
    if isinstance(sprites, dict):
        for sprite_name, rows in sprites.items():
            _check_row_slots(rows, document["encoding"], len(palette),
                             "sprite %r" % (sprite_name,))
    for layer in document["layers"]:
        for op in layer["ops"]:
            kind = op["op"]
            if kind == "grid":
                _check_row_slots(op["grid"], document["encoding"], len(palette), "grid op")
            elif kind in ("fill", "rect", "pixel", "line"):
                if op["slot"] > len(palette):
                    _fail("PXL005", "slot = %d 越过 palette 长度 %d"
                          % (op["slot"], len(palette)))
            elif kind == "stamp":
                if "asset" in op:
                    if not isinstance(assets, dict) or op["asset"] not in assets:
                        _fail("PXL005", "stamp 引用了未声明的 asset: %r" % (op["asset"],))
                else:
                    if not isinstance(sprites, dict) or op["sprite"] not in sprites:
                        _fail("PXL005", "stamp 引用了不存在的 sprite: %r" % (op["sprite"],))


def _validate_asset_paths(document, logical):
    """阶段 R1:每个 asset 声明的逻辑路径语法与规范化(即使未被选中)。"""
    assets = document.get("assets")
    if not isinstance(assets, dict):
        return
    for name, decl in assets.items():
        if isinstance(decl, dict) and isinstance(decl.get("path"), str):
            _resolve_path(logical, decl["path"])


def _clip_area(width, height, x, y, w, h):
    x0 = max(0, x)
    y0 = max(0, y)
    x1 = min(width, x + w)
    y1 = min(height, y + h)
    if x1 <= x0 or y1 <= y0:
        return 0
    return (x1 - x0) * (y1 - y0)


def _token_width(encoding):
    if encoding == "char":
        return 1
    if encoding == "index":
        return 2
    return 4


def _internal_work(document, width, height):
    """单个渲染节点的内部 op 光栅工作(§10.3):只按该节点自己的文档计一次。"""
    token = _token_width(document["encoding"])
    sprites = document.get("sprites")
    if not isinstance(sprites, dict):
        sprites = {}
    total = 0
    for layer in document["layers"]:
        for op in layer["ops"]:
            kind = op["op"]
            if kind == "fill":
                total += width * height
            elif kind in ("rect", "erase"):
                total += _clip_area(width, height, op["x"], op["y"], op["w"], op["h"])
            elif kind == "pixel":
                if 0 <= op["x"] < width and 0 <= op["y"] < height:
                    total += 1
            elif kind == "line":
                total += max(abs(op["x0"] - op["x1"]),
                             abs(op["y0"] - op["y1"])) + 1
            elif kind == "grid":
                rows = op["grid"]
                columns = len(rows[0]) // token
                total += _clip_area(width, height, op["x"], op["y"],
                                    columns, len(rows))
            elif kind == "mirror":
                point = op["from"]
                to = op["to"]
                total += _clip_area(width, height, to["x"], to["y"],
                                    point["w"], point["h"])
            elif kind == "stamp" and "asset" not in op:
                rows = sprites.get(op["sprite"])
                if rows:
                    columns = len(rows[0]) // token
                    total += _clip_area(width, height, op["x"], op["y"],
                                        columns, len(rows))
    return total


def _child_inputs(decl, resolver, logical, asset_name):
    """解析一个被选中 asset 的子文档输入:路径、原始字节、子 bindings。"""
    child_path = _resolve_path(logical, decl["path"])
    child_raw = resolver.read(child_path)
    if decl.get("kind") == "png":
        if not child_raw.startswith(_PNG_SIGNATURE):
            _fail("PXL009", "声明 kind=png 但实际字节不是 PNG: %r" % asset_name)
        raise NotImplementedError(
            "PNG asset 的解码在 importer 侧的 decoder 上;本 oracle 目前只判 PXL asset")
    if child_raw.startswith(_PNG_SIGNATURE):
        _fail("PXL009", "声明 kind=pxl 但实际字节是 PNG: %r" % asset_name)
    child_bindings = {}
    for key, value in (decl.get("params") or {}).items():
        if isinstance(value, _Forwarded):
            child_bindings[key] = value
        else:
            child_bindings[key] = _canonical_text(value)
    return child_path, child_raw, child_bindings


def _validate_pxl(raw, resolver, logical, stack, bindings, out_meta=None):
    """阶段 R2/R3:校验文档、按 ASCII 序遍历依赖、记账(节点/文件/字节/光栅),不绘制像素。

    返回 (width, height)。像素只在 render_entry 判完会话预算(R4)之后由 _draw_pxl 绘制,
    这样依赖缺失/类型不符(PXL009)与预算超限(PXL011)的先后与生产编译器一致。"""
    # §10.4 第 3 条:深度守卫在进入更深一层之前判定,先于循环判定。
    if len(stack) >= 64:
        _fail("PXL011", "PXL 引用深度超过 64: %s" % " -> ".join(stack + [logical]))
    if logical in stack:
        _fail("PXL010", "循环引用: %s" % " -> ".join(stack + [logical]))
    version, document = dispatch(raw)
    if version != 1:
        _fail("PXL007", "不支持的文档版本 %d: %s" % (version, logical))
    concrete, values = _params_and_substitute(document, bindings)   # 阶段 P
    _validate_structure(concrete)                           # 阶段 4
    _validate_encoding(concrete)                            # 阶段 5
    _validate_tokens(concrete)                              # 阶段 6
    _validate_numeric(concrete)                             # 阶段 7
    _validate_encoding_consistency(concrete)                # 阶段 7:派生档位
    _validate_op_names(concrete)                            # 阶段 9
    _validate_capacity(concrete)                            # 阶段 10
    _validate_asset_paths(concrete, logical)                # 阶段 R1
    assets = concrete.pop("assets", {}) or {}
    node_key = (logical, _identity_key(values))
    validated = _CURRENT.get("validated")
    if validated is None:
        validated = {}
        _CURRENT["validated"] = validated
    if node_key in validated:
        # 与生产 session.cpp 的 reusable() 同判据:缓存子树不得把引用链推过深度上限,
        # 也不得包含当前链上的任一祖先(否则环会被缓存吞掉)。不可复用就按冷路径重算。
        cached_subtree, cached_height, cached_w, cached_h = validated[node_key][:4]
        if len(stack) + cached_height - 1 < 64 and not any(p in cached_subtree for p in stack):
            if out_meta is not None:
                out_meta["subtree"] = cached_subtree
                out_meta["height"] = cached_height
            return cached_w, cached_h
    # §9.1:选中资产按 asset 名 ASCII 升序先建依赖图(深度优先),再渲染。
    # 这样「a 的子文档坏」先于「z 的子文档缺失」报出,与三套生产编译器一致。
    selected = set()
    for layer in concrete["layers"]:
        for op in layer["ops"]:
            if op.get("op") == "stamp" and "asset" in op:
                selected.add(op["asset"])
    subtree = set([logical])
    height = 1
    child_dims = {}
    for asset_name in sorted(selected):
        decl = assets.get(asset_name)
        if decl is None:
            _fail("PXL005", "stamp 引用了未声明的 asset: %r" % asset_name)
        if decl.get("kind") == "png":
            # PNG 叶子不进 PXL 递归栈(§10.4 只约束 PXL 子文档):不做深度/循环判定,
            # 只读字节并校验签名(缺失/类型不符 PXL009;合法 PNG 走既有 NotImplementedError)。
            _child_inputs(decl, resolver, logical, asset_name)
            continue
        child_path = _resolve_path(logical, decl["path"])
        # §10.4 第 3 条:深度/循环在读取子文档之前判(与 session.cpp 同序),
        # 否则第 65 篇缺失时会先报 PXL009 而不是 PXL011。
        if len(stack) + 1 >= 64:
            _fail("PXL011", "PXL 引用深度超过 64: %s" % " -> ".join(stack + [logical, child_path]))
        if child_path in stack or child_path == logical:
            _fail("PXL010", "循环引用: %s" % " -> ".join(stack + [logical, child_path]))
        child_path, child_raw, child_bindings = _child_inputs(decl, resolver, logical, asset_name)
        child_meta = {}
        cw, ch = _validate_pxl(child_raw, resolver, child_path, stack + [logical],
                               child_bindings, child_meta)
        child_dims[asset_name] = (cw, ch)
        subtree |= child_meta.get("subtree", set([child_path]))
        height = max(height, 1 + child_meta.get("height", 1))
    width = concrete["width"]
    height_px = concrete["height"]
    # §10.3:同一渲染节点(逻辑路径 + 规范 bindings)的内部工作只计一次;
    # 每次 stamp 的裁剪目标写入面积仍由父节点按其出现次数计入。
    nodes = _CURRENT["nodes"]
    if nodes is None:
        nodes = set()
        _CURRENT["nodes"] = nodes
    if node_key not in nodes:
        nodes.add(node_key)
        if len(nodes) > 4096:
            _CURRENT["budget"]["nodes"] = True
    # 累计 PXL 字节与唯一源文件数(§10.2):按唯一逻辑路径计一次。
    files = _CURRENT["files"]
    if logical not in files:
        files.add(logical)
        _CURRENT["bytes"] += len(raw)
        if len(files) > 8192:
            _CURRENT["budget"]["files"] = True
        if _CURRENT["bytes"] > (64 << 20):
            _CURRENT["budget"]["bytes"] = True
    # 冷路径(含缓存不可复用时的重算)都计一次内部工作,与生产 session.cpp 一致。
    _charge_raster(_internal_work(concrete, width, height_px))
    # 父节点自己的 asset stamp 目标写入(几何量,不绘制):每次出现都计。
    for layer in concrete["layers"]:
        for op in layer["ops"]:
            if op.get("op") == "stamp" and "asset" in op:
                decl = assets.get(op["asset"])
                if decl is None:
                    _fail("PXL005", "stamp 引用了未声明的 asset: %r" % op["asset"])
                if decl.get("kind") == "png":
                    continue
                cw, ch = child_dims[op["asset"]]
                x0 = max(0, op["x"])
                y0 = max(0, op["y"])
                x1 = min(width, op["x"] + cw)
                y1 = min(height_px, op["y"] + ch)
                if x1 > x0 and y1 > y0:
                    _charge_raster((x1 - x0) * (y1 - y0))
    # 保存校验阶段规范化过的具体文档(整数值 Decimal 已转成 int)与 assets,
    # 绘制阶段直接复用,不再重新解析原始字节(否则 1.0 这类合法写法会在绘制期报错)。
    validated[node_key] = (subtree, height, width, height_px, concrete, assets)
    if out_meta is not None:
        out_meta["subtree"] = subtree
        out_meta["height"] = height
    return width, height_px


def _draw_pxl(raw, resolver, logical, stack, bindings):
    """阶段 R5:会话预算通过后绘制像素。校验与记账已在 _validate_pxl 完成。"""
    version, document = dispatch(raw)
    concrete, values = _params_and_substitute(document, bindings)
    node_key = (logical, _identity_key(values))
    validated = _CURRENT.get("validated") or {}
    stored = validated.get(node_key)
    if stored is not None:
        # 复用校验阶段规范化过的具体文档(整数值 Decimal 已转成 int),不再重新解析。
        concrete = stored[4]
        assets = stored[5]
    else:
        assets = concrete.pop("assets", {}) or {}
    rendered = _CURRENT.get("rendered")
    if rendered is None:
        rendered = {}
        _CURRENT["rendered"] = rendered
    if node_key in rendered:
        return rendered[node_key]
    width = concrete["width"]
    height_px = concrete["height"]
    palette = concrete.get("palette") or []
    values = [base.TRANSPARENT] + [bytes.fromhex(item) for item in palette]
    encoding = concrete["encoding"]
    sprites = concrete.get("sprites") or {}
    accumulator = bytearray(4 * width * height_px)
    for layer in concrete["layers"]:
        buffer = bytearray(4 * width * height_px)
        for op in layer["ops"]:
            _apply_v1_op(buffer, width, height_px, op, values, sprites, encoding,
                         assets, resolver, logical, stack + [logical])
        base._blend_layer(accumulator, buffer, layer.get("blend", "normal"))
    result = (width, height_px, bytes(accumulator))
    rendered[node_key] = result
    return result


def _check_budgets():
    """相位 B(§11.2 R4):依赖图固定之后才判会话预算,顺序与 session.cpp check_budgets 一致。"""
    budget = _CURRENT["budget"]
    if budget["nodes"]:
        _fail("PXL011", "唯一渲染节点数超过 4096")
    if budget["files"]:
        _fail("PXL011", "唯一实际源文件数超过 8192")
    if budget["bytes"]:
        _fail("PXL011", "累计 PXL UTF-8 字节数 %d 超过 64 MiB" % _CURRENT["bytes"])
    if budget["raster"]:
        _fail("PXL011", "全局光栅工作超过 2^24")


def _render_pxl(raw, resolver, logical, stack, bindings, out_meta=None):
    """完整渲染一个节点(校验 → 依赖遍历 → 预算 → 绘制)。供 render_text 的 v1 入口使用。"""
    _validate_pxl(raw, resolver, logical, stack, bindings, out_meta)
    _check_budgets()
    return _draw_pxl(raw, resolver, logical, stack, bindings)


def _charge_raster(units):
    """§10.3 全局光栅工作:每个渲染节点的内部 op 工作与每次 asset stamp 写入面积。

    超限只记账不立刻抛:会话预算属 R4,必须等依赖图(R2)全部解析完再判(§11.2)。"""
    _CURRENT["raster"] = (_CURRENT["raster"] or 0) + units
    if _CURRENT["raster"] > (1 << 24):
        _CURRENT["budget"]["raster"] = True


def _apply_v1_op(buffer, width, height, op, values, sprites, encoding,
                 assets, resolver, logical, stack):
    kind = op["op"]
    if kind == "stamp" and "asset" in op:
        decl = assets.get(op["asset"])
        if decl is None:
            _fail("PXL005", "stamp 引用了未声明的 asset: %r" % op["asset"])
        child_path, child_raw, child_bindings = _child_inputs(
            decl, resolver, logical, op["asset"])
        cw, ch, crgba = _draw_pxl(child_raw, resolver, child_path, stack, child_bindings)
        _draw_bitmap(buffer, width, height, op, cw, ch, crgba)
        return
    # §3.7: flipX/flipY 为可选成员(缺省 false);base._apply_mirror/_apply_stamp
    # 直接读这两个键,所以这里只在副本上补默认值,不改动已校验的具体文档。
    op_copy = dict(op)
    if kind in ("mirror", "stamp"):
        op_copy.setdefault("flipX", False)
        op_copy.setdefault("flipY", False)
    base._apply_op(buffer, width, height, op_copy, values, sprites, encoding)


def _draw_bitmap(buffer, width, height, op, cw, ch, rgba):
    for row in range(ch):
        destination_row = (ch - 1 - row) if op.get("flipY") else row
        y = op["y"] + destination_row
        if y < 0 or y >= height:
            continue
        for column in range(cw):
            destination_column = (cw - 1 - column) if op.get("flipX") else column
            x = op["x"] + destination_column
            if x < 0 or x >= width:
                continue
            source = (row * cw + column) * 4
            offset = (y * width + x) * 4
            buffer[offset:offset + 4] = rgba[source:source + 4]


def render_entry(base_dir, entry="entry.pxl", bindings=None):
    """按用例目录渲染一个入口(目录即 asset root,规范 §13.3.1)。"""
    resolver = _DirResolver(base_dir)
    _CURRENT["resolver"] = resolver
    _CURRENT["bindings"] = bindings or {}
    _CURRENT["raster"] = 0
    _CURRENT["nodes"] = set()
    _CURRENT["validated"] = {}
    _CURRENT["rendered"] = {}
    _CURRENT["budget"] = {"nodes": False, "files": False, "bytes": False, "raster": False}
    _CURRENT["files"] = set()
    _CURRENT["bytes"] = 0
    try:
        # 入口逻辑路径先规范化(与生产 CLI 同判据):`sub/../entry.pxl` 折叠后再读。
        normalized_entry = _normalize_path(entry, "entry")
        _CURRENT["base"] = normalized_entry
        raw = resolver.read(normalized_entry)
        # §11.1:声明为 pxl 的入口实际是 PNG 时是资源类型不符(PXL009),不是 JSON 语法错。
        # 与 _child_inputs 对子文档的判定同口径;生产编译器在解析之前就分类。
        if raw.startswith(_PNG_SIGNATURE):
            _fail("PXL009", "声明为 pxl 的文档实际是 PNG: %s" % normalized_entry)
        # 相位 A(§11.2 R2/R3):校验 + 依赖遍历 + 记账,不绘制像素。
        _validate_pxl(raw, resolver, normalized_entry, [], bindings or {})
        # 相位 B(§11.2 R4):依赖图固定之后才判会话预算,顺序与 session.cpp check_budgets 一致。
        _check_budgets()
        # 相位 C:预算通过,才允许写像素。
        return _draw_pxl(raw, resolver, normalized_entry, [], bindings or {})
    finally:
        _CURRENT["resolver"] = None
        _CURRENT["base"] = None
        _CURRENT["bindings"] = {}
        _CURRENT["raster"] = 0
        _CURRENT["nodes"] = set()
        _CURRENT["validated"] = {}
        _CURRENT["rendered"] = {}
        _CURRENT["budget"] = {"nodes": False, "files": False, "bytes": False, "raster": False}
        _CURRENT["files"] = set()
        _CURRENT["bytes"] = 0


#: 版本 -> 渲染入口。**加一个版本就在这里加一行**,不要写 if/elif 链:
#: 分派表是 §2 那张表的可执行形式,一眼能看出“支持哪些版本”。
_RENDERERS = {
    1: _render_version_1,
}


def render_text(data):
    """把 PXL 文本(原始字节)渲染成 (width, height, RGBA8 bytes)。

    边界:version 在通用域内但本 oracle 不支持 -> PXL007(§2 / §11.1)。
    """
    if not isinstance(data, bytes):
        _fail("PXL001", "入口必须是原始字节")
    version, document = dispatch(data)
    renderer = _RENDERERS.get(version)
    if renderer is None:
        _fail("PXL007", "version %d 在通用分派域内,但本 oracle 不支持该版本" % (version,))
    return renderer(data, document)


def _json_reencode(value):
    """把已解析的文档对象重新编码成 JSON;_BigInt 必须仍是 JSON 数字,不能变成字符串。

    json.dumps 不认识 _BigInt;原生 int 也不能直接 str(调用方恢复了全局位数上限时会失败)。"""
    if isinstance(value, base._BigInt):
        return value.text
    if isinstance(value, bool) or value is None:
        return json.dumps(value)
    if isinstance(value, int):
        return base._int_text(value)
    if isinstance(value, dict):
        return "{" + ", ".join(json.dumps(k) + ": " + _json_reencode(v)
                               for k, v in value.items()) + "}"
    if isinstance(value, (list, tuple)):
        return "[" + ", ".join(_json_reencode(item) for item in value) + "]"
    return json.dumps(value)


def render_document(document):
    """渲染一个已解析的**规范文档**(dict)。

    v1 的 resolver / 依赖图需要“已通过阶段 D 的文档对象”而不是原始字节,故留此入口。
    当前实现:把它重新序列化成 JSON 再走 'render_text' —— 这只供内部调试,不是 runner 用的
    接口:重新序列化会丢掉 base §3.8 接受集里的非规范写法(CRLF、成员乱序、2.0 之类)。
    """
    return render_text(_json_reencode(document).encode("utf-8"))


# --------------------------------------------------------------------------
# 自检
# --------------------------------------------------------------------------

def _document(version_line, extra=""):
    """构造一份最小文档(规范形式)。version 行由调用方给,便于构造各种非法版本。"""
    return (
        '{\n'
        '  "format": "PXL",\n'
        '%s'
        '  "encoding": "char",\n'
        '  "width": 4,\n'
        '  "height": 4,\n'
        '  "palette": [\n'
        '    "FF0000FF"\n'
        '  ],\n'
        '%s'
        '  "layers": [\n'
        '    {\n'
        '      "name": "base",\n'
        '      "blend": "normal",\n'
        '      "ops": []\n'
        '    }\n'
        '  ]\n'
        '}\n'
    ) % (version_line, extra)


def _expect_code(label, expected_code, callable_):
    """跑一次并比对错误码;返回 (标签, 是否通过, 实际值)。"""
    try:
        actual = callable_()
    except base.PxlRefError as exc:
        return label, exc.code == expected_code, exc.code
    return label, False, "未失败(实际返回 %r)" % (actual,)


def selftest():
    """验证版本分派骨架;返回进程退出码。"""
    cases = []

    # 1. version 0 is a valid version-domain integer but unsupported.
    cases.append(_expect_code(
        "version 0 -> PXL007", "PXL007",
        lambda: render_text(_document('  "version": %d,\n' % 0).encode("utf-8"))))

    # 2. version 1 在骨架阶段必须是 NotImplementedError,且消息里带阶段范围
    try:
        render_text(_document('  "version": 1,\n').encode("utf-8"))
        cases.append(("version 1 抛 NotImplementedError", False, "未抛出"))
    except NotImplementedError as exc:
        text = str(exc)
        # 阶段 2/3/4 已实现：version 1 走本文件的 v1 语义，缺 resolver 时显式报错（不返回近似结果）。
        ok = "resolver" in text
        cases.append(("version 1 缺 resolver 时显式 NotImplementedError", ok,
                      text.splitlines()[0]))

    # 3. 通用域内但不支持的版本 -> PXL007
    cases.append(_expect_code(
        "version 2 -> PXL007", "PXL007",
        lambda: render_text(_document('  "version": 2,\n').encode("utf-8"))))

    # 4. 缺失 version -> PXL001
    cases.append(_expect_code(
        "version 缺失 -> PXL001", "PXL001",
        lambda: render_text(_document("").encode("utf-8"))))

    # 5. 越出通用域 -> PXL001(含“整数但超 64 位”的写法)
    for literal in ("65536", "9223372036854775808", "-1", "1.5", '"1"', "null"):
        cases.append(_expect_code(
            "version %s -> PXL001" % (literal,), "PXL001",
            (lambda literal=literal: render_text(
                _document('  "version": %s,\n' % (literal,)).encode("utf-8")))))

    # 6. 等值小数字面量是整数(base §3.8 的接受集)-> 仍按该版本分派
    cases.append(_expect_code(
        "version 2.0 -> PXL007(等值小数是整数)", "PXL007",
        lambda: render_text(_document('  "version": 2.0,\n').encode("utf-8"))))

    # 7. 同对象内重复成员 -> PXL001(阶段 D 的通用检查,复用 v0 的 _load_json)
    duplicated = _document('  "version": 1,\n', '  "version": 1,\n').encode("utf-8")
    cases.append(_expect_code("重复成员 version -> PXL001", "PXL001",
                              lambda: render_text(duplicated)))

    # 8. 非法 JSON / 顶层不是对象 -> PXL001
    cases.append(_expect_code("非法 JSON -> PXL001", "PXL001",
                              lambda: render_text(b"{")))
    cases.append(_expect_code("顶层是数组 -> PXL001", "PXL001",
                              lambda: render_text(b"[]")))

    failures = 0
    for label, ok, actual in cases:
        if ok:
            print("[ OK ] %s" % label)
        else:
            failures += 1
            print("[FAIL] %s\n       实际: %r" % (label, actual))
    if failures:
        print("selftest 失败 %d 条" % failures)
        return 1
    print("selftest 全部通过(%d 条)" % len(cases))
    return 0


def main(argv):
    args = argv[1:]
    if args == ["--selftest"]:
        return selftest()
    if len(args) == 1 and not args[0].startswith("-"):
        path = Path(args[0])
        try:
            width, height, rgba = render_entry(str(path.parent), path.name)
        except NotImplementedError as exc:
            sys.stderr.write("%s: NotImplementedError: %s\n" % (path.as_posix(), exc))
            return 3
        except base.PxlRefError as exc:
            sys.stderr.write("%s: %s: %s\n" % (path.as_posix(), exc.code, exc.message))
            return 3
        print("%s: %dx%d  sha256=%s"
              % (path.as_posix(), width, height, base.pixels_sha256(width, height, rgba)))
        return 0
    sys.stderr.write("用法:\n  %s --selftest\n  %s <entry.pxl>\n" % (argv[0], argv[0]))
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
