#!/usr/bin/env python3
"""Corpus gate for the C++ compiler, independent of the Java and Python runners.

Walks spec/conformance/{cases,v1/cases} by artifact rather than by TSV row, so a
missing column cannot silently drop a case out of the gate. Modes:

  negative  entry.pxl + expected.error          -> check must exit 3 with that code
  compile   entry.pxl + expected.pixels.sha256  -> compile, digest of row-major RGBA8
  single    expected.pxl + expected.pixels.sha256 -> same, entry is expected.pxl
  decode    accepted input.png                  -> C++ decoder vs. Importer reference

With expected.dependencies.tsv present the --deps output must match byte for byte.
PNG decoding uses the reference decoder so the gate never trusts the code under test.
"""
import argparse
import csv
import hashlib
import zlib
import concurrent.futures
import json
import os
import shutil
import subprocess
import sys
import tempfile
from decimal import Decimal, InvalidOperation
from pathlib import Path
import re as _re

# 生产实现接受任意长度的规范十进制整数;Python 3.11+ 默认把 int<->str 限制在 4300 位,
# 关掉它才能让含 4301 位整数的合法文档在 runner 里照常读出 width/height(与 oracle 同处理)。
if hasattr(sys, "set_int_max_str_digits"):
    sys.set_int_max_str_digits(0)

ROOT = Path(__file__).resolve().parents[3]
CONF = ROOT / "spec" / "conformance"
sys.path.insert(0, str(CONF / "tools"))
import png_ref  # noqa: E402


PIXEL_DIGEST_PATTERN = _re.compile(r"[0-9a-f]{64}")


def read_digest(path):
    """Read one pixel oracle strictly: exactly 64 lowercase hex plus one terminal LF.

    Core §13.3.4 / Extension §13.3.4: the file is exactly one line, 64 lowercase hex
    characters plus LF. A missing terminal LF, CRLF, extra whitespace, BOM or a second
    line is a malformed oracle, not a valid one: `^[0-9a-f]{64}\n$` and nothing else.
    """
    path = Path(path)
    data = path.read_bytes()
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        raise ValueError("expected pixel digest must be 64 lowercase hex + single LF: "
                         + str(path))
    if (len(text) != 65 or not text.endswith("\n")
            or PIXEL_DIGEST_PATTERN.fullmatch(text[:-1]) is None):
        raise ValueError("expected pixel digest must be 64 lowercase hex + single LF: "
                         + str(path))
    return text[:-1]


def expected_code(path):
    # Extension §13.3.4: expected.error is exactly one PXLnnn code line, with no
    # explanatory text. At most ONE terminal newline is tolerated; anything else (an
    # extra line, a longer message, a non-code word, a second newline) is a broken
    # oracle, not a code to search for.
    path = Path(path)
    text = path.read_bytes().decode("utf-8-sig")
    if text.endswith("\r\n"):
        text = text[:-2]
    elif text.endswith("\n"):
        text = text[:-1]
    if not text:
        raise ValueError("empty expected.error: " + str(path))
    if "\n" in text or "\r" in text:
        raise ValueError("expected.error must be a single line: " + str(path))
    if CODE_PATTERN.fullmatch(text) is None:
        raise ValueError("expected.error must be a PXLnnn code: " + text + " in " + str(path))
    return text


def expected_detail(path):
    """规范 §13.2c：expected.error_detail 是**独立**的可选文件，一行一个子串。

    它钉的是「拒绝原因」而不是码：一排队 PNG 缺陷都期望 PXL006，只判码时签名错被 CRC
    分支拒掉也算通过。命中其中**任意一行**即可——规范只约束码、不约束措辞，多行是为了
    让不同实现的用词都能命中，而不是让实现挑一行敷衍。文件不存在则不判原因，只判码。
    存在却没有任何非空行是损坏的 oracle：静默返回空表会关闭原因校验。
    """
    detail = Path(path).parent / "expected.error_detail"
    if not detail.exists():
        return []
    lines = [line.strip() for line in detail.read_text(encoding="utf-8-sig").splitlines()]
    wanted = [line for line in lines if line]
    if not wanted:
        raise ValueError("expected.error_detail is empty: " + str(detail))
    return wanted


def check_detail(report, label, err, path):
    """要求 stderr 至少包含 expected.error_detail 里给出的一条原因片段。"""
    wanted = expected_detail(path)
    if not wanted:
        return True
    if any(fragment in err for fragment in wanted):
        return True
    report.fail(label, "stderr lacks the expected reason (" + wanted[0][:60]
                + "): " + err.strip()[:120])
    return False


def binding_text(value):
    """Binding values reach --bind as their declared-type text, never as JSON."""
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, str):
        return value
    if isinstance(value, int):
        return str(value)
    raise ValueError("unsupported binding value: " + repr(value))


def bind_args(bindings):
    out = []
    for name in sorted(bindings):
        # 绑定名或值里嵌 NUL 时，subprocess.run 会在真正启动前抛 ValueError('embedded null
        # character')；那是在用例自己的异常处理之外发生的，会把整个门禁打断。在这里按绑定名
        # 明确拒绝，使 conformance/determinism/differential 的 (OSError, ValueError) 处理器
        # 能把它记成该用例/该 target 的失败。
        if "\x00" in name:
            raise ValueError("binding contains NUL: " + repr(name))
        text = binding_text(bindings[name])
        if "\x00" in text:
            raise ValueError("binding contains NUL: " + repr(name))
        out.extend(["--bind", name + "=" + text])
    return out


def _writer_layout_problem(data, width, height):
    """Check the shape contract 6 puts on the compiler's **output**, not on its input.

    png_ref.decode_rgba8 is a general input decoder: it accepts filters 1-4, several colour types
    and ancillary chunks. A writer that switched to filter 1 or to truecolour would still produce
    the right pixels, so the digest, the dimensions and the byte-for-byte rerun would all pass.
    Spec lines 1070/1078 fix colour type 6, bit depth 8, filter 0 on every row, and the chunk
    order IHDR -> IDAT+ -> IEND (several consecutive IDATs allowed).
    """
    if data[:8] != bytes([137, 80, 78, 71, 13, 10, 26, 10]):
        return "png: missing signature"
    offset = 8
    chunks = []
    idat = []
    width_at = height_at = depth = color = interlace = None
    while offset + 8 <= len(data):
        length = int.from_bytes(data[offset:offset + 4], "big")
        name = data[offset + 4:offset + 8]
        payload = data[offset + 8:offset + 8 + length]
        offset += 12 + length
        text = name.decode("latin-1")
        chunks.append(text)
        if text == "IHDR":
            width_at = int.from_bytes(payload[0:4], "big")
            height_at = int.from_bytes(payload[4:8], "big")
            depth = payload[8]
            color = payload[9]
            interlace = payload[12]
        elif text == "IDAT":
            idat.append(payload)
        elif text == "IEND":
            if length != 0:
                return "png: IEND must be empty"
            break
    if (depth, color) != (8, 6):
        return "png: bit depth/colour type " + str(depth) + "/" + str(color) + " != 8/6"
    if interlace != 0:
        return "png: interlaced output"
    if (width_at, height_at) != (width, height):
        return "png: IHDR size disagrees with decoded pixels"
    # IHDR 必须第一、IEND 必须最后，两者之间只能是若干连续 IDAT（规范允许拆分）。
    if not chunks or chunks[0] != "IHDR" or chunks[-1] != "IEND":
        return "png: chunk order " + ",".join(chunks)
    if offset != len(data):
        return "png: IEND does not end at the file boundary"
    if any(name != "IDAT" for name in chunks[1:-1]):
        return "png: unexpected chunk " + ",".join(chunks)
    stride = 1 + width * 4
    try:
        inflater = zlib.decompressobj()
        rows = inflater.decompress(b"".join(idat))
    except zlib.error as failure:
        return "png: idat does not inflate: " + str(failure)
    if not inflater.eof or inflater.unused_data or inflater.unconsumed_tail:
        return "png: IDAT must contain exactly one complete zlib stream"
    if len(rows) != stride * height:
        return "png: inflated " + str(len(rows)) + " bytes, expected " + str(stride * height)
    filters = {rows[index * stride] for index in range(height)}
    if filters - {0}:
        return "png: non-zero row filter " + repr(sorted(filters - {0}))
    return None


def expected_size_of(case_dir):
    """(width, height) for one case directory, from its own suite's index row or its document.

    Contract 1 says equivalence is **dimensions and** row-major RGBA8. The pixel digest alone
    cannot see a transposed image: 4x2 and 2x4 have the same byte count, so a wrong shape with
    the right bytes would still match the digest.

    The index is consulted by the case's path relative to its own suite's cases root, never by
    bare basename: a v1 case named like a base case must not borrow the base row. The v1 index
    carries no size column at all (the size lives in the entry document there), so those cases
    fall back to `_size_from_document`.
    """
    case_dir = Path(case_dir)
    # Spec Extension §13.3.5: the v1 index's authoritative columns are only
    # case/form/defect/expected/notes. Any extra column there (including a descriptive
    # `size`) is not binding and must never override the entry document's dimensions.
    suite, _relative = _lexical_suite_relative(case_dir)
    in_v1 = suite == "v1"
    if not in_v1:
        row = _case_index_row(case_dir)
        if row is not None:
            match = _re.fullmatch(r"(\d+)x(\d+)", row.get("size") or "")
            if match:
                return (int(match.group(1)), int(match.group(2)))
    return _size_from_document(case_dir)


def _size_from_document(case_dir):
    """宽高从入口文档里读（v1/CASES.tsv 没有 size 列，尺寸就写在文档自身）。

    索引行里没有 size 列时，形状断言对**每一个** v1 正例都会被静默跳过：像素摘要看不见
    转置，4x2 与 2x4 字节数相同，RGBA 字节序列一致时摘要仍然匹配。"""
    document = document_of(case_dir)
    if document is None:
        return None
    try:
        text = (case_dir / document).read_text(encoding="utf-8-sig")
        parsed = json.loads(text, parse_float=_parse_decimal_lenient)
    except (OSError, ValueError, ArithmeticError, RecursionError):
        return None
    if not isinstance(parsed, dict):
        return None
    width = parsed.get("width")
    height = parsed.get("height")
    width_value = _integral_dimension(width)
    height_value = _integral_dimension(height)
    if width_value is None or height_value is None:
        return None
    return (width_value, height_value)


def _parse_decimal_lenient(text):
    """JSON 小数字面量 → Decimal;指数超出 Decimal 可表示范围时不炸掉整份文档。

    零尾数(如 0e9999999999999999999)数学上就是 0;其余不可表示的幅度按 ±Infinity
    处理,_integral_dimension 对非有限值返回 None。这样无关字段里的极端指数不会让
    宽高读不出来。"""
    try:
        return Decimal(text)
    except InvalidOperation:
        mantissa = text.split("e")[0].split("E")[0]
        if all(ch in "0.+-" for ch in mantissa):
            return Decimal(0)
        return Decimal("-Infinity") if text.startswith("-") else Decimal("Infinity")


def _integral_dimension(value):
    """JSON 数字 → 整数维度；只接受真正的整数值，布尔、非整数与超范围值返回 None。

    parse_float=Decimal 让 4.0 保持精确十进制：不经 float 就不会有 4.000000000000001
    这类舍入把非法尺寸洗成整数，也避免大整数被 float 截断。"""
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, Decimal):
        if not value.is_finite():
            return None
        if value != value.to_integral_value():
            return None
        if value.adjusted() > 9:
            return None
        return int(value)
    return None


def _lexical_suite_relative(case_dir):
    """(suite, lexical POSIX relative path) below a suite's cases root, or (None, None).

    Both sides stay lexical: Path.resolve() restores on-disk casing on Windows, so an
    index cell like SINGLE-FILL-4X4 would compare equal to the discovered
    single-fill-4x4 directory and bypass indexed validation.
    """
    case_dir = Path(case_dir)
    candidates = [case_dir]
    if not case_dir.is_absolute():
        candidates.append(Path(os.path.abspath(str(case_dir))))
    for candidate in candidates:
        for suite, root in (("base", CONF / "cases"), ("v1", CONF / "v1" / "cases")):
            try:
                relative = candidate.relative_to(root)
            except ValueError:
                continue
            return suite, relative.as_posix()
    return None, None


def _lexical_directory_exists(base, relative):
    """True when every segment of `relative` names a real directory under `base`.

    Entry names are compared literally, so on a case-insensitive filesystem a row cell
    with different casing does not match the on-disk directory.
    """
    current = Path(base)
    for segment in relative.split("/"):
        try:
            entries = list(current.iterdir())
        except OSError:
            return False
        found = None
        for entry in entries:
            if entry.name == segment and entry.is_dir() and not entry.is_symlink():
                found = entry
                break
        if found is None:
            return False
        current = found
    return True


def _canonical_index_case_cell(cell):
    """True for a canonical suite-relative POSIX index path such as a/b."""
    if not cell or cell != cell.strip():
        return False
    if "\\" in cell or cell.startswith("/") or cell.endswith("/") or "//" in cell:
        return False
    return all(segment not in (".", "..") for segment in cell.split("/"))


def _case_index_row(case_dir):
    """The corpus index row for this case directory as header -> cell, or None when unindexed.

    The base suite index is CONF/CASES.tsv (case paths relative to CONF/cases); the v1 index
    is CONF/v1/CASES.tsv (relative to CONF/v1/cases). A missing index, missing row, or
    missing `case` column is not an enforcement error; it just means no row is known.
    """
    case_dir = Path(case_dir)
    suite, relative = _lexical_suite_relative(case_dir)
    if suite is None:
        return None
    index = CONF / "v1" / "CASES.tsv" if suite == "v1" else CONF / "CASES.tsv"
    try:
        rows = index.read_text(encoding="utf-8-sig").splitlines()
    except (OSError, UnicodeDecodeError):
        return None
    if not rows:
        return None
    header = rows[0].split("	")
    if "case" not in header:
        return None
    case_at = header.index("case")
    for row in rows[1:]:
        cells = row.split("	")
        if len(cells) <= case_at:
            continue
        if cells[case_at] == relative:
            # Keep every header column: a short row yields None for each missing cell
            # so indexed_shape_problems can report the truncation instead of silently
            # dropping a required column (expected/notes/defect/form) from the row.
            return {name: (cells[at] if at < len(cells) else None)
                    for at, name in enumerate(header)}
    return None


def _index_rows(suite):
    """(case cell, cells) for every non-empty data row of a suite index, in row order."""
    index = CONF / "CASES.tsv" if suite == "base" else CONF / "v1" / "CASES.tsv"
    try:
        rows = index.read_text(encoding="utf-8-sig").splitlines()
    except (OSError, UnicodeDecodeError):
        return []
    if not rows:
        return []
    header = rows[0].split("\t")
    if "case" not in header:
        return []
    at = header.index("case")
    out = []
    for row in rows[1:]:
        if not row.strip():
            continue
        cells = row.split("\t")
        if at < len(cells):
            out.append((cells[at], cells))
    return out


def _index_case_paths(suite):
    """The suite index's case column values in row order ([] when unavailable)."""
    return [case for case, _cells in _index_rows(suite)]


def _duplicate_index_cases(suite, relative):
    """How many data rows of a suite index declare `relative` as their case cell.

    A truncated duplicate row still carries its `case` cell, so it is counted here even
    though `_case_index_row` returns only the first matching row.
    """
    return sum(1 for case, _cells in _index_rows(suite) if case == relative)


def targets_of(case_dir):
    """(target name or None, bindings) pairs for one case directory.

    A batch target carries its own oracle file (expected.<name>.pixels.sha256), so the
    name is part of the expectation and must not be flattened away.
    """
    path = case_dir / "bindings.json"
    # §13.3.3 的 >=2 target 是「按索引声明了 form=bindings」的强制契约：必须在两个
    # early return 之前取到 form，否则缺少 bindings.json 或扁平对象都会绕过检查。
    form = _case_index_form(case_dir)
    if not path.exists():
        if form == "bindings":
            raise ValueError("form=bindings requires bindings.json with a targets array"
                             " of at least 2 targets: " + str(path))
        return [(None, {})]
    try:
        loaded = json.loads(path.read_text(encoding="utf-8"))
    except RecursionError:
        # A deeply nested bindings.json raises RecursionError, which is not a ValueError:
        # callers catch ValueError per case, so translate it into a corpus failure instead
        # of letting the whole gate abort with a traceback.
        raise ValueError("bindings.json nesting too deep: " + str(path))
    if not isinstance(loaded, dict):
        raise ValueError("bindings.json is not an object: " + str(path))
    if "targets" in loaded:
        targets = loaded["targets"]
        if not isinstance(targets, list) or not targets:
            raise ValueError("bindings.json targets must be a nonempty list: " + str(path))
        names = set()
        out = []
        for item in targets:
            if not isinstance(item, dict):
                raise ValueError("bindings.json target must be an object: " + str(path))
            name = item.get("name")
            if not isinstance(name, str) or TARGET_NAME_PATTERN.fullmatch(name) is None:
                raise ValueError("bindings.json target name " + repr(name)
                                 + " does not match " + TARGET_NAME_PATTERN.pattern
                                 + ": " + str(path))
            if name in names:
                raise ValueError("bindings.json target name is duplicated: " + name
                                 + " in " + str(path))
            names.add(name)
            if "bindings" in item:
                bindings = item["bindings"]
                if not isinstance(bindings, dict):
                    raise ValueError("bindings.json bindings for target " + name
                                     + " must be an object: " + str(path))
            else:
                bindings = {}
            # Extension §13.3.3: bindings are the carrier of typed CLI values. A value
            # that cannot become --bind text (list/object/null/float, or an embedded NUL)
            # makes the carrier invalid even when the case is pending and never compiled.
            bind_args(bindings)
            out.append((name, bindings))
        # 规范 Extension §13.3.3：form=bindings 额外要求至少两个 target；索引里声明了
        # form 却只给一个 target 时，不能把它当成普通多 target 用例静默放行。
        if form == "bindings" and len(out) < 2:
            raise ValueError("form=bindings requires at least 2 targets: " + str(path))
        return out
    if form == "bindings":
        raise ValueError("form=bindings requires an explicit targets array, not a flat"
                         " bindings object: " + str(path))
    bind_args(loaded)
    return [(None, loaded)]


TARGET_NAME_PATTERN = _re.compile(r"^[a-z][a-z0-9_-]*$")


def _case_index_form(case_dir):
    """The corpus index `form` column for this case directory, or None when not indexed."""
    row = _case_index_row(case_dir)
    return row.get("form") if row is not None else None

CODE_PATTERN = _re.compile(r"PXL\d{3}")

DOCUMENT_NAMES = ("entry.pxl", "expected.pxl", "input.pxl")


def _v1_indexed_form(case_dir):
    """The v1 index `form` cell for a v1 row, or None when no row exists.

    An existing row with a missing/empty form cell returns "" so callers can tell
    'a v1 row exists' from 'no row'; unindexed fixtures keep the artifact fallback.
    """
    case_dir = Path(case_dir)
    try:
        case_dir.resolve().relative_to((CONF / "v1" / "cases").resolve())
    except ValueError:
        return None
    row = _case_index_row(case_dir)
    if row is None:
        return None
    return row.get("form") or ""


def _normalized_logical_path(base_dir, candidate):
    """Resolve `candidate` against logical directory `base_dir`; None when escaping root."""
    parts = []
    combined = base_dir + "/" + candidate if base_dir else candidate
    for segment in combined.split("/"):
        if segment == ".":
            continue
        if segment == "..":
            if not parts:
                return None
            parts.pop()
        else:
            parts.append(segment)
    return "/".join(parts)


def _case_asset_file(case_dir, logical):
    """The regular file at normalized logical path `logical` inside `case_dir`, or None.

    The resolved target must stay inside the case directory (a junction, symlink, drive
    letter or backslash segment must not redirect the walk outside it).
    """
    if not logical:
        return None
    segments = logical.split("/")
    if any(segment in ("", ".", "..") for segment in segments):
        return None
    if any("\\" in segment or ":" in segment or "\x00" in segment for segment in segments):
        return None
    try:
        root = case_dir.resolve()
        resolved = root.joinpath(*segments).resolve()
        resolved.relative_to(root)
        if not resolved.is_file():
            return None
    except (OSError, ValueError):
        # Path.is_file() re-raises errors outside ENOENT/ENOTDIR/EBADF/ELOOP (on POSIX
        # Python 3.12 that includes ENAMETOOLONG), so a declared asset path that cannot
        # even be stat'ed is "not a file": discovery must not abort the whole gate.
        return None
    return resolved


def _declared_asset_paths(case_dir):
    """Every asset path declared by the case document graph, normalized relative to the case.

    Extension §13.3.1/§7: only declarations in a document's `assets` map count, and each is
    resolved relative to the document that declares it (`parts/blade.pxl` declaring
    `../members/bad.png` records `members/bad.png`). The walk starts at document_of(case_dir)
    and follows every `kind: "pxl"` asset transitively (regardless of extension), with a
    visited set breaking cycles. Arbitrary nested `path` strings (params.path, palette, …)
    are not asset declarations. A document that cannot be read or parsed (invalid UTF-8,
    deeply nested JSON, malformed JSON) is skipped: the compiler reports its negative PXL
    error, discovery must not crash.
    """
    case_dir = Path(case_dir)
    start = document_of(case_dir)
    if start is None:
        return []
    declared = []
    visited = set()
    pending = [_normalized_logical_path("", start)]
    while pending:
        logical = pending.pop(0)
        if logical is None or logical in visited:
            continue
        visited.add(logical)
        document = _case_asset_file(case_dir, logical)
        if document is None:
            continue
        try:
            data = document.read_bytes()
            text = data.decode("utf-8-sig")
            parsed = json.loads(text)
        except (OSError, UnicodeDecodeError, ValueError, RecursionError):
            continue
        if not isinstance(parsed, dict):
            continue
        assets = parsed.get("assets")
        if not isinstance(assets, dict):
            continue
        logical_dir = logical.rsplit("/", 1)[0] if "/" in logical else ""
        for value in assets.values():
            if not isinstance(value, dict):
                continue
            candidate = value.get("path")
            if not isinstance(candidate, str):
                continue
            target = _normalized_logical_path(logical_dir, candidate)
            if target is None:
                continue
            declared.append(target)
            if value.get("kind") == "pxl" and _case_asset_file(case_dir, target) is not None:
                pending.append(target)
    return declared


def _declares_members_asset(case_dir):
    """True when a PXL document under the case declares a normalized members/ asset path."""
    return any(path == "members" or path.startswith("members/")
               for path in _declared_asset_paths(case_dir))


DEPENDENCY_ROLES = ("entry", "dependency")
DEPENDENCY_KINDS = ("pxl", "png")
LOWER_SHA256_PATTERN = _re.compile(r"[0-9a-f]{64}")
LOGICAL_PATH_PATTERN = _re.compile(r"^[a-z0-9._/-]+$")


def _logical_path_problem(text):
    """Why `text` is not an already-normalized legal logical path, or None."""
    if not text:
        return "logical path is empty"
    if LOGICAL_PATH_PATTERN.fullmatch(text) is None:
        return "logical path must contain only [a-z0-9._/-]: " + repr(text)
    if text.startswith("/") or text.endswith("/"):
        return "logical path must not start or end with '/': " + repr(text)
    if "//" in text:
        return "logical path must not contain '//': " + repr(text)
    segments = text.split("/")
    if any(segment in (".", "..") for segment in segments):
        return "logical path must be normalized (no '.' or '..' segments): " + repr(text)
    if any(len(segment.encode("utf-8")) > 255 for segment in segments):
        return "logical path segment exceeds 255 bytes: " + repr(text)
    if len(text.encode("utf-8")) > 4096:
        return "logical path exceeds 4096 bytes: " + repr(text)
    return None


def _dependency_manifest_problem(path, entry_name):
    """Validate expected.dependencies.tsv against Extension §9.4, or return None.

    No header row: line 1 is the unique entry, the rest are dependencies in ascending
    ASCII logical-path order; each line has 4 tab-separated cells role/kind/path/sha256.
    """
    path = Path(path)
    text = path.read_text(encoding="utf-8-sig")
    if not text:
        return "expected.dependencies.tsv is empty: " + str(path)
    lines = text.splitlines()
    previous = None
    seen = set()
    for number, line in enumerate(lines, 1):
        where = "expected.dependencies.tsv line " + str(number)
        cells = line.split("\t")
        if len(cells) != 4:
            return where + " must have exactly 4 tab-separated cells: " + str(path)
        role, kind, logical, digest = cells
        want_role = "entry" if number == 1 else "dependency"
        if role != want_role:
            return where + " role must be " + want_role + ", got " + repr(role) + ": " + str(path)
        if kind not in DEPENDENCY_KINDS:
            return where + " kind must be pxl or png, got " + repr(kind) + ": " + str(path)
        if number == 1:
            if kind != "pxl":
                return (where + " entry kind must be pxl, got " + repr(kind)
                        + ": " + str(path))
            if logical != entry_name:
                return (where + " logical path must be the entry " + repr(entry_name)
                        + ", got " + repr(logical) + ": " + str(path))
        else:
            if logical in seen or logical == entry_name:
                return where + " repeats source " + repr(logical) + ": " + str(path)
            if previous is not None and logical < previous:
                return (where + " dependencies are not in ASCII ascending order: "
                        + repr(logical) + " follows " + repr(previous) + ": " + str(path))
            seen.add(logical)
            previous = logical
        logical_problem = _logical_path_problem(logical)
        if logical_problem is not None:
            return where + " " + logical_problem + ": " + str(path)
        if LOWER_SHA256_PATTERN.fullmatch(digest) is None:
            return where + " sha256 must be 64 lowercase hex characters: " + str(path)
    return None


CURRENT_SUITE_FORMS = ("single", "graph", "bindings", "negative")
EXPECTED_COLUMN_TOKENS = ("entry.pxl", "pixels", "dependencies", "error")
DEFECT_CATEGORIES = ("structure", "params", "version", "path", "dependency",
                     "cycle", "budget", "png", "render", "priority")
V1_INDEX_COLUMNS = ("case", "form", "defect", "expected", "notes")
# Core §13.1: input.png only -> extraction side (PXL005 palette overflow / PXL006 bitmap);
# input.pxl only -> render side (PXL001-PXL005 plus extension document codes PXL007-PXL012).
EXTRACTION_SIDE_CODES = ("PXL005", "PXL006")
RENDER_SIDE_CODES = tuple("PXL%03d" % number for number in (1, 2, 3, 4, 5, 7, 8, 9, 10, 11, 12))


def _v1_header_missing_columns():
    """Mandatory v1 index columns absent from an existing CONF/v1/CASES.tsv header.

    Without a `case` column _case_index_row finds no row at all, so the row-level
    required-column check would never run; the header is validated on its own. A corpus
    with no v1 CASES.tsv at all is intentionally unindexed and yields [].
    """
    try:
        rows = (CONF / "v1" / "CASES.tsv").read_text(encoding="utf-8-sig").splitlines()
    except (OSError, UnicodeDecodeError):
        return []
    if not rows:
        return list(V1_INDEX_COLUMNS)
    header = rows[0].split("\t")
    return [column for column in V1_INDEX_COLUMNS if column not in header]


def index_global_problems(suite):
    """Suite-level index problems, independent of discovered case directories.

    A missing CASES.tsv is intentionally allowed (unindexed corpus). An existing index
    is validated even when its cases directory is empty or --only selects nothing: a
    dropped v1 mandatory header column, an empty/header-only v1 index, a data row with
    no case cell, or a non-canonical case path must not pass silently. Both suites'
    rows must use canonical lexical POSIX paths: discovery reconciles rows by exact
    lexical relative path, so ./x, x/, a//b, a\\b, x/../y or a Windows case variant
    can never reach the directory it names.
    """
    index = CONF / "CASES.tsv" if suite == "base" else CONF / "v1" / "CASES.tsv"
    if not index.exists():
        return []
    label = suite + " CASES.tsv"
    try:
        text = index.read_text(encoding="utf-8-sig")
    except UnicodeDecodeError:
        return [label + " is not valid UTF-8"]
    except OSError as error:
        return [label + " unreadable: " + str(error)]
    if suite == "v1" and not text.strip():
        return ["v1 CASES.tsv is empty"]
    rows = text.splitlines()
    if not rows:
        return []
    header = rows[0].split("\t")
    problems = []
    if suite == "v1":
        for column in V1_INDEX_COLUMNS:
            if column not in header:
                problems.append(label + " is missing required column: " + column)
    data_rows = [(number, row) for number, row in enumerate(rows[1:], 2) if row.strip()]
    if "case" in header:
        case_at = header.index("case")
        for number, row in data_rows:
            cells = row.split("\t")
            cell = cells[case_at] if len(cells) > case_at else ""
            if cell.strip() == "":
                problems.append(label + " line " + str(number) + " has no case cell")
            elif not _canonical_index_case_cell(cell):
                problems.append(label + " line " + str(number)
                                + " case path is not canonical: " + cell)
    if suite == "v1" and not data_rows:
        problems.append("v1 CASES.tsv has no data rows")
    return problems


def indexed_shape_problems(suite, case_dir):
    """Shape problems for one indexed corpus row, or [] when the shape is valid.

    Contract/Extension §13.3: `form` is the sole criterion for batch shape; indexed base
    rows must carry notes.md and either a valid batch shape or the artifacts of a negative
    (covers + expected.error + exactly one input) or a positive compilation. Current-suite
    rows must carry `entry.pxl` and, when the index has an `expected` column, the declared
    expected files must match what the directory actually holds (§13.3.5).
    """
    case_dir = Path(case_dir)
    row = _case_index_row(case_dir)
    v1_missing = _v1_header_missing_columns() if suite == "v1" else []
    if row is None:
        # A v1 header that dropped `case` makes every row unlookupable; report the
        # mandatory columns it is missing instead of silently treating the corpus as
        # unindexed. An absent v1 CASES.tsv (v1_missing == []) stays intentional.
        return ["v1 CASES.tsv is missing required column: " + column
                for column in v1_missing]
    form = row.get("form") or ""
    problems = []
    if suite == "v1":
        # Extension §13.3.5: the v1 index mandatory columns are case/form/defect/expected/
        # notes. A header that drops one must fail every v1 indexed case, not silently skip
        # the validation that column carries. The base index has its own schema and is
        # unaffected. Header-level gaps are checked independently of row lookup above;
        # a column absent only from this row mapping is reported here as well.
        for column in V1_INDEX_COLUMNS:
            if column not in row and column not in v1_missing:
                v1_missing.append(column)
        for column in v1_missing:
            problems.append("v1 CASES.tsv is missing required column: " + column)
    base_batch = suite == "base" and form == "batch"
    declared_assets = _declared_asset_paths(case_dir) if suite != "base" else []
    if not base_batch:
        if (case_dir / "manifest.tsv").exists():
            # Extension §13.3.1: a current-suite asset may live at the logical path
            # manifest.tsv; only a manifest that no PXL document declares is batch metadata.
            if suite == "base" or "manifest.tsv" not in declared_assets:
                problems.append("form=" + form + " case must not carry batch manifest.tsv")
        if (case_dir / "members").is_dir():
            if suite == "base" or not any(path == "members" or path.startswith("members/")
                                          for path in declared_assets):
                problems.append("form=" + form + " case must not carry batch members/")
    if suite == "base":
        if not (case_dir / "notes.md").is_file():
            problems.append("base case is missing notes.md")
        if form not in ("single", "batch"):
            problems.append("unsupported base form: " + form)
            return problems
        if form == "batch":
            if not (case_dir / "manifest.tsv").is_file():
                problems.append("form=batch case has no manifest.tsv")
            if not (case_dir / "members").is_dir():
                problems.append("form=batch case has no members/ directory")
            return problems
        try:
            relative = case_dir.resolve().relative_to((CONF / "cases").resolve()).as_posix()
        except ValueError:
            relative = ""
        if relative.startswith("negative/"):
            has_pxl = (case_dir / "input.pxl").is_file()
            has_png = (case_dir / "input.png").is_file()
            error_path = case_dir / "expected.error"
            # Initialize before the branch: a base negative with no expected.error must not
            # raise UnboundLocalError at the covers-code comparison below.
            code = None
            if not error_path.is_file():
                problems.append("base negative case has no expected.error")
            else:
                try:
                    code = expected_code(error_path)
                except (OSError, ValueError) as error:
                    problems.append(str(error))
                    code = None
            if has_pxl == has_png:
                problems.append("base negative case must have exactly one of input.pxl"
                                " or input.png")
            covers = row.get("covers") or ""
            match = _re.match(r"^(PXL\d{3})\((渲染侧|抽取侧)\):", covers)
            if match is None:
                problems.append("base negative covers must match"
                                " PXLnnn(渲染侧|抽取侧): " + repr(covers[:60]))
            else:
                if code is not None and match.group(1) != code:
                    problems.append("base negative covers code " + match.group(1)
                                    + " != expected.error " + code)
                if match.group(2) == "抽取侧" and not has_png:
                    problems.append("base negative covers 抽取侧 requires input.png")
                if match.group(2) == "渲染侧" and not has_pxl:
                    problems.append("base negative covers 渲染侧 requires input.pxl")
            if code is not None and has_png and not has_pxl and code not in EXTRACTION_SIDE_CODES:
                # Core §13.1: a case with input.png only is an extraction-side negative; it
                # can only expect PXL006 (bitmap rejected before any PXL document exists) or
                # PXL005 (palette overflows the chosen tier's capacity). PXL001 here used to
                # be classified importer-only and skipped, silently losing the coverage.
                problems.append("base negative 抽取侧 expects only PXL005 or PXL006, not "
                                + code)
            if code is not None and has_pxl and not has_png and code not in RENDER_SIDE_CODES:
                # Core §13.1: a case with input.pxl only is render-side. PXL001-PXL005 and
                # the extension document codes PXL007-PXL012 belong here; PXL006 is emitted
                # before PXL parsing, and PXL013+ are reserved and never expected.
                problems.append("base negative 渲染侧 expects only a render-side code"
                                " (PXL001-PXL005, PXL007-PXL012), not " + code)
        else:
            if not (case_dir / "expected.pixels.sha256").is_file():
                problems.append("base positive case has no expected.pixels.sha256")
            if (case_dir / "expected.error").exists():
                problems.append("base positive case must not carry expected.error")
            has_expected = (case_dir / "expected.pxl").is_file()
            has_input = (case_dir / "input.pxl").is_file()
            if has_expected == has_input:
                problems.append("base positive case must have exactly one of expected.pxl"
                                " or input.pxl")
            if has_expected and not (case_dir / "input.png").is_file():
                problems.append("base positive expected.pxl case requires input.png")
            if has_input and (case_dir / "input.png").exists():
                problems.append("base positive input.pxl case must not carry input.png")
        return problems
    for column in ("form", "expected", "notes", "defect"):
        if column in row and row[column] is None:
            problems.append("index row is truncated: missing cell for column " + column)
    if suite == "v1":
        try:
            relative = case_dir.resolve().relative_to(
                (CONF / "v1" / "cases").resolve()).as_posix()
        except ValueError:
            relative = None
        if relative is not None and _duplicate_index_cases("v1", relative) > 1:
            problems.append("index has duplicate rows for case " + relative)
    if suite == "v1" and "defect" in row:
        # Extension §13.3.5: defect is a closed category required for form=negative and
        # exactly '-' for every other form.
        defect_cell = (row.get("defect") or "").strip()
        if form == "negative":
            if defect_cell not in DEFECT_CATEGORIES:
                problems.append("form=negative index defect must be one of "
                                + "|".join(DEFECT_CATEGORIES) + ", got "
                                + repr(row.get("defect")))
        elif defect_cell != "-":
            problems.append("form=" + form + " index defect must be '-', got "
                            + repr(row.get("defect")))
    if form not in CURRENT_SUITE_FORMS:
        problems.append("unsupported current-suite form: " + form)
    if form == "bindings" and (case_dir / "expected.error").exists():
        problems.append("form=bindings case must not carry expected.error; every target"
                        " needs expected.<name>.pixels.sha256")
    if not (case_dir / "entry.pxl").is_file():
        problems.append("form=" + form + " case has no entry.pxl"
                        " (current-suite entry logical path is always entry.pxl)")
    names = ({path.name for path in case_dir.iterdir() if path.is_file()}
             if case_dir.is_dir() else set())
    deps_path = case_dir / "expected.dependencies.tsv"
    if deps_path.is_file():
        try:
            problem = _dependency_manifest_problem(deps_path, "entry.pxl")
        except OSError as error:
            problem = "expected.dependencies.tsv unreadable: " + str(error)
        if problem is not None:
            problems.append(problem)
    if (case_dir / "expected.error").is_file():
        try:
            expected_code(case_dir / "expected.error")
        except (OSError, ValueError) as error:
            problems.append(str(error))
    if (case_dir / "expected.error_detail").is_file():
        try:
            expected_detail(case_dir / "expected.error")
        except (OSError, ValueError) as error:
            problems.append(str(error))
    for oracle in pixel_oracle_names(names):
        # Extension §13.3.4 / Core §13.3.4: every pixel oracle is exactly 64 lowercase hex
        # plus at most one terminal LF; a malformed digest fails shape validation.
        try:
            read_digest(case_dir / oracle)
        except (OSError, ValueError) as error:
            problems.append(str(error))
    if form == "bindings" or (case_dir / "bindings.json").exists():
        # Extension §13.3.3: bindings.json is a typed carrier in any form, pending or ready;
        # form=bindings additionally requires the carrier to exist with >= 2 targets.
        # targets_of + bind_args validate every target's bindings; a pending row must fail
        # shape validation rather than be skipped when its carrier is invalid.
        try:
            targets_of(case_dir)
        except (OSError, ValueError) as error:
            pending_row = ((row.get("expected") is not None)
                           and (row.get("expected") or "").strip() == "-")
            prefix = ("pending bindings case is invalid: " if pending_row
                      else "bindings.json is invalid: ")
            problems.append(prefix + str(error))
    if row.get("expected") is not None:
        cell = (row.get("expected") or "").strip()
        if cell == "-":
            notes = (row.get("notes") or "").strip()
            if not notes.startswith("pending:"):
                problems.append("pending case (expected '-') must have notes starting 'pending:'")
            stale = sorted(name for name in names if name.startswith("expected."))
            if stale:
                problems.append("pending case must not carry expected.* files: "
                                + ", ".join(stale))
            notes_path = case_dir / "notes.md"
            if not notes_path.is_file():
                problems.append("pending case notes.md must explain the blocker")
            else:
                try:
                    notes_text = notes_path.read_text(encoding="utf-8-sig", errors="replace")
                except OSError as error:
                    problems.append("pending case notes.md unreadable: " + str(error))
                else:
                    first = _re.split(r"\r?\n[ \t]*\r?\n", notes_text, maxsplit=1)[0].strip()
                    if not first:
                        problems.append("pending case notes.md must explain the blocker")
            return problems
        tokens = [token.strip() for token in cell.split(",")]
        declared = set(tokens)
        for token in sorted(declared):
            if token not in EXPECTED_COLUMN_TOKENS:
                problems.append("index expected column has unknown token '" + token + "'")
        repeats = sorted({token for token in tokens if tokens.count(token) > 1})
        if repeats:
            problems.append("index expected column repeats token(s): " + ",".join(repeats))
        actual = set()
        if (case_dir / "entry.pxl").is_file():
            actual.add("entry.pxl")
        if form != "bindings" and any(pixel_oracle_names(names)):
            actual.add("pixels")
        if (case_dir / "expected.dependencies.tsv").is_file():
            actual.add("dependencies")
        if (case_dir / "expected.error").is_file():
            actual.add("error")
        if declared != actual:
            problems.append("index expected column declares [" + ",".join(sorted(declared))
                            + "] but directory has [" + ",".join(sorted(actual)) + "]")
        if form == "negative":
            if "error" not in declared:
                problems.append("form=negative requires expected column token 'error'")
            if "pixels" in declared:
                problems.append("form=negative must not declare 'pixels'")
        elif form == "single":
            if "pixels" not in declared:
                problems.append("form=single requires expected column token 'pixels'")
            for forbidden in ("error", "dependencies"):
                if forbidden in declared:
                    problems.append("form=single must not declare '" + forbidden + "'")
        elif form == "graph":
            for required in ("pixels", "dependencies"):
                if required not in declared:
                    problems.append("form=graph requires expected column token '"
                                    + required + "'")
            if "error" in declared:
                problems.append("form=graph must not declare 'error'")
        elif form == "bindings":
            if declared != {"entry.pxl"}:
                problems.append("form=bindings must declare exactly entry.pxl")
    if form == "bindings" and (case_dir / "expected.pixels.sha256").exists():
        problems.append("form=bindings case must not carry expected.pixels.sha256"
                        " (targets use expected.<name>.pixels.sha256)")
    if ((case_dir / "expected.error_detail").exists()
            and not (case_dir / "expected.error").exists()):
        problems.append("expected.error_detail present without expected.error")
    if not (case_dir / "notes.md").is_file():
        # Extension §13.3.6: every current-suite case directory carries notes.md.
        problems.append("case is missing notes.md")
    return problems


def _suite_of(case_dir):
    """'base' under CONF/cases, 'v1' under CONF/v1/cases, else None (resolved paths)."""
    resolved = Path(case_dir).resolve()
    for suite, root in (("v1", CONF / "v1" / "cases"), ("base", CONF / "cases")):
        try:
            resolved.relative_to(root.resolve())
        except ValueError:
            continue
        return suite
    return None


def document_of(case_dir):
    """The .pxl file this directory asks a compiler to read, if any.

    Core §13.3: a base render-only case compiles `input.pxl`, and a base round-trip case
    compiles `expected.pxl` (its input.png is the extraction side). `entry.pxl` is not a base
    artifact, so a stray copy must never stand in while the shape check and the pixel oracle
    keep validating input.pxl/expected.pxl — that mismatch made the gate compile a different
    document than it validated. Extension §13.3.1: every indexed current-suite case reads
    `entry.pxl`. Unindexed v1 directories and directories outside both suite roots keep the
    historical DOCUMENT_NAMES precedence.
    """
    case_dir = Path(case_dir)
    suite = _suite_of(case_dir)
    if suite == "v1" and _v1_indexed_form(case_dir) is not None:
        return "entry.pxl"
    if suite == "base":
        # Core §13.2a: a round-trip case (input.png + expected.pxl) compiles expected.pxl,
        # even when a stray input.pxl sits beside it. A render-only case (input.pxl with no
        # input.png/expected.pxl) keeps compiling input.pxl.
        if ((case_dir / "input.png").is_file()
                and (case_dir / "expected.pxl").is_file()):
            return "expected.pxl"
        for name in ("input.pxl", "expected.pxl"):
            if (case_dir / name).exists():
                return name
        return None
    # Unindexed fallback keeps the historical priority: entry.pxl > expected.pxl > input.pxl
    # (so a directory containing input.png + expected.pxl already prefers expected.pxl).
    for name in DOCUMENT_NAMES:
        if (case_dir / name).exists():
            return name
    return None


def pixel_oracle_names(names):
    """Pixel-oracle file names in a directory: the default one plus named targets."""
    return [n for n in names
            if n == "expected.pixels.sha256"
            or (n.startswith("expected.") and n.endswith(".pixels.sha256"))]


def classify(case_dir):
    form = _case_index_form(case_dir)
    v1_form = _v1_indexed_form(case_dir)
    if v1_form is not None:
        # §13.3.3/§13.3.5/§13.3.7: the index `form` column, not artifact presence, decides what
        # an indexed current-suite row means. A pending marker wins over form=bindings, so a
        # pending bindings row is skipped (after shape validation) rather than compiled.
        row = _case_index_row(case_dir) or {}
        if ((row.get("expected") or "").strip() == "-"
                and (row.get("notes") or "").strip().startswith("pending:")):
            return "pending"
        if v1_form == "negative":
            return "negative"
        return "compile"
    if form == "bindings":
        # §13.3.3: an indexed form=bindings case is a positive multi-target case. expected.error
        # inside one is invalid (check_case rejects it), never a negative-test oracle: letting
        # expected.error win here bypassed every per-target pixel oracle.
        return "compile"
    document = document_of(case_dir)
    names = {path.name for path in case_dir.iterdir() if path.is_file()}
    has_error = "expected.error" in names
    has_pixels = bool(pixel_oracle_names(names))
    if document is not None and has_error:
        return "negative"
    if document is not None:
        return "compile"
    if has_pixels:
        return "single"
    # importer 侧的 PNG 负例（只有 input.png + expected.error）此前被整个跳过——那意味着
    # 规范要求的 PNG 拒绝路径在 C++ 侧没有任何门禁。这类用例可以用一份**合成文档**喂给
    # 编译器：声明一个 kind=png 的资产并引用它，PNG 解码失败就会以 PXL006 报出来。
    if (case_dir / "input.png").exists() and has_error:
        # 只把**解码类**负例（期望 PXL006）当成可映射的资产用例。palette-overflow 这类
        # 期望 PXL005 的用例说的是 importer 的调色板派生规则，与"作为资产解码"无关，
        # 强行映射会得到 exit 0 的假失败。
        # 空的 expected.error 不能在语料发现阶段抛 ValueError：那会在 per-case 处理器和
        # --only 过滤之前终止 conformance/determinism/differential 的全部运行。归为 png，
        # 让 check_png_case 在 main 的 per-case try 里报出空 oracle 的失败。
        try:
            code = expected_code(case_dir / "expected.error")
        except ValueError:
            return "png"
        if code == "PXL006":
            return "png"
        return "importer"
    if (case_dir / "input.png").is_file() and not has_error:
        return "decode"
    # 没有 input.png 却有编译器侧的产物（expected.error / bindings.json / 像素基准 /
    # 依赖清单）：这是源文档被删掉的编译器用例，不能当成 importer 用例静默跳过。
    if has_error or has_pixels or "bindings.json" in names or "expected.dependencies.tsv" in names:
        return "missing-source"
    return "importer"


def _escape_identity(rel):
    """Injective filename escaping for a suite-relative POSIX path: % -> %25, / -> %2F.

    Replacing '/' with '__' was ambiguous: nested 'a/b' and a top-level directory literally
    named 'a__b' mapped to the same stem and collided under --jobs. Escaping '%' first makes the
    mapping reversible, so distinct relative paths always give distinct stems on every platform
    (the escapes use only characters that are valid in Windows and POSIX filenames).
    """
    return rel.replace("%", "%25").replace("/", "%2F")


def case_identity(suite, case_dir):
    """A corpus-wide unique stem for one case directory, safe as a worker output filename.

    Work paths used the bare basename, so two batches with members/<same-name> (or a base and a
    v1 case sharing a name) wrote the same output files under --jobs and clobbered each other.
    The path relative to the suite's cases root distinguishes them, escaped injectively so a
    nested 'a/b' and a top-level 'a__b' cannot collide.
    """
    base = CONF / "cases" if suite == "base" else CONF / "v1" / "cases"
    resolved = Path(case_dir).resolve()
    try:
        rel = resolved.relative_to(base.resolve()).as_posix()
    except ValueError:
        # Outside any corpus root: hash the full resolved path so two same-named scratch dirs
        # in different parents stay distinct. The '%2F' prefix can never begin the relative
        # branch, because an escaped relative path never starts with a bare '%2F'.
        digest = hashlib.sha256(resolved.as_posix().encode("utf-8")).hexdigest()
        return suite + "-%2F" + digest
    return suite + "-" + _escape_identity(rel)


def worker_stem(suite, case_dir, target):
    """Bounded, collision-free worker filename stem for one (suite, case, target).

    The old ident + '-' + target concatenation collided when names contained hyphens
    (case foo target dark-iron vs case foo-dark target iron) and exceeded the 255-char
    component limit for long names. The hash covers the full identity tuple, so distinct
    tuples never share a stem; the readable prefix is capped so the whole stem is <= 97.
    """
    ident = case_identity(suite, case_dir)
    key = ident + "\x00" + ("" if target is None else str(target))
    digest = hashlib.sha256(key.encode("utf-8")).hexdigest()[:16]
    return ident[:80] + "-" + digest


def cases(suites):
    """Every directory carrying a compile target, nested batch members included.

    Batch cases keep one directory per member (members/<name>/expected.pxl), so
    walking the tree is the only way to gate them without trusting an index column.
    """
    out = []
    for suite in dict.fromkeys(suites):
        base = CONF / "cases" if suite == "base" else CONF / "v1" / "cases"
        if not base.is_dir():
            # os.walk 对不存在的目录直接产出空序列：不拦住的话，--conformance-dir 指错
            # 会打印 "passed 0, skipped 0, failed 0" 并以 exit 0 退出——门禁撒谎。
            raise SystemExit("conformance corpus directory not found: " + str(base))
        # 一个用例目录是叶子边界：图形/批成员的资产依赖（如 parts/entry.pxl）按其逻辑路径
        # 放在用例目录之下，递归下降会把它们误当成独立用例（§13.3.1 没有保留这些名字）。
        artifact_names = (set(DOCUMENT_NAMES) | {"input.png", "expected.error",
                                                "bindings.json", "expected.dependencies.tsv"})
        # Reconciliation below compares lexical suite-relative POSIX paths built from the
        # real directory entry names. Never resolve() here: Windows restores on-disk case,
        # which would make an index cell with a different case look like a match.
        seen_dirs = set()

        def relative_of(directory):
            return Path(directory).relative_to(base).as_posix()

        def visit_batch(case_dir):
            out.append((suite, case_dir, "batch"))
            members_root = case_dir / "members"
            if members_root.is_dir() and not members_root.is_symlink():
                for member in sorted(members_root.iterdir(), key=lambda p: p.name):
                    if member.is_dir() and not member.is_symlink():
                        # Every direct child of members/ is a member leaf: never rerun the
                        # manifest/batch branch on it and never recurse into its own
                        # subdirectories (they are assets, not cases). Nested batch metadata
                        # is rejected by _batch_member_problem.
                        seen_dirs.add(relative_of(member))
                        out.append((suite, member, classify(member)))

        def visit(case_dir):
            seen_dirs.add(relative_of(case_dir))
            names = {path.name for path in case_dir.iterdir() if path.is_file()}
            row = _case_index_row(case_dir)
            # §13.3.3: index row EXISTENCE, not the form cell's value, decides that the
            # directory is indexed. A truncated row with a missing form cell must not fall
            # through to manifest.tsv batch dispatch; only a base row literally declaring
            # form=batch is a batch parent. Every other indexed row is a leaf that
            # never recurses and never treats manifest.tsv as batch metadata.
            if row is not None:
                if suite == "base" and row.get("form") == "batch":
                    visit_batch(case_dir)
                else:
                    out.append((suite, case_dir, classify(case_dir)))
                return
            if "manifest.tsv" in names:
                # 批父目录只登记为 batch，不额外按自身产物分类，也不把父目录当普通容器。
                visit_batch(case_dir)
                return
            if names & (artifact_names | set(pixel_oracle_names(names))):
                out.append((suite, case_dir, classify(case_dir)))
                return
            for child in sorted(case_dir.iterdir(), key=lambda p: p.name):
                if child.is_dir() and not child.is_symlink():
                    visit(child)

        for child in sorted(base.iterdir(), key=lambda p: p.name):
            if child.is_dir() and not child.is_symlink():
                visit(child)
        # Index rows are reconciled against what the walk discovered: an indexed case whose
        # directory is entirely missing must still be reported (and fail), not vanish. A
        # row cell is matched only against an actual entry name walked under base; a
        # case-variant cell on Windows matches nothing and is reported missing.
        emitted = {relative_of(directory) for entry_suite, directory, _mode in out
                   if entry_suite == suite}
        for rel in _index_case_paths(suite):
            if rel in emitted:
                continue
            # A duplicated index row must not re-enumerate the same directory (or double a
            # missing entry); indexed_shape_problems reports the duplicate row itself.
            if rel in seen_dirs or _lexical_directory_exists(base, rel):
                out.append((suite, base / rel, classify(base / rel)))
            else:
                out.append((suite, base / rel, "missing"))
            emitted.add(rel)
    return out


class Report(object):
    def __init__(self):
        self.ok = 0
        self.skipped = 0
        self.metadata = 0
        self.failures = []

    def pass_(self):
        self.ok += 1

    def metadata_pass(self):
        # Batch manifest validation is not an executed compile target; counting it in ok
        # would let a corpus with zero runnable cases satisfy the zero-execution guard.
        self.metadata += 1

    def skip(self, name, reason):
        self.skipped += 1
        print("SKIP " + name + ": " + reason)

    def fail(self, name, message):
        self.failures.append(name + ": " + message)
        print("FAIL " + name + ": " + message)


BATCH_MANIFEST_COLUMNS = ("member", "input", "encoding", "colors")
BATCH_MEMBER_NAME_PATTERN = _re.compile(r"^[a-z0-9]+(-[a-z0-9]+)*$")
# Any 来源 label prefix with optional markdown emphasis/backticks around the word and
# whitespace before a full- or half-width colon. The declaration's value starts right
# after this prefix and stops at a delimiter (; / ； / , / ，), a following 来源 label, or
# the end of the line: several declarations may share a line, and each one must be
# validated.
SOURCE_DECLARATION_PATTERN = _re.compile(r"[*_`]*\s*来源\s*[*_`]*\s*[:：]")
SOURCE_WRAP_CHARS = "*_`'\"“”‘’ \t"
SOURCE_QUOTE_CLOSERS = {'"': '"', "'": "'", "“": "”", "‘": "’"}
SOURCE_PLAIN_DELIMITERS = ";；,，`"


def _parse_source_declaration(rest):
    """The path token a 来源 declaration names, without markdown wrapping or sample:.

    Real member notes write e.g. - 来源:`block/x.png`(逐字节副本; see ...), so reading
    stops at the closing backtick/wrapper instead of swallowing the parenthetical; a
    quoted value stops at its closing quote. A plain value runs to the next declaration
    delimiter (; / ； / , / ，), a following 来源 label, or the end of the line: sample
    paths are relative paths and may contain hyphens, so `-` never ends the token.
    """
    value = rest.strip()
    while value and value[0] in "*_ \t":
        value = value[1:]
    if not value:
        return ""
    if value.startswith("`") and "`" in value[1:]:
        raw = value[1:value.index("`", 1)]
    elif value[0] in SOURCE_QUOTE_CLOSERS:
        closer = SOURCE_QUOTE_CLOSERS[value[0]]
        if closer in value[1:]:
            raw = value[1:value.index(closer, 1)]
        else:
            raw = value[1:]
    else:
        if value.startswith("`"):
            value = value[1:]
        end = len(value)
        for index, char in enumerate(value):
            if char in SOURCE_PLAIN_DELIMITERS:
                end = index
                break
        if end:
            label = SOURCE_DECLARATION_PATTERN.search(value[:end])
            if label is not None:
                end = label.start()
        raw = value[:end]
    token = raw.strip(SOURCE_WRAP_CHARS).rstrip(",，;；.。")
    token = token.strip(SOURCE_WRAP_CHARS)
    if token.startswith("sample:"):
        token = token[len("sample:"):]
    return token.strip(SOURCE_WRAP_CHARS).rstrip(",，;；.。")


AGGREGATE_HEADING_PATTERN = _re.compile(r"^##\s+aggregate\s*$")
BYTE_IDENTITY_PATTERN = _re.compile(
    r"逐字节相同|byte[-\s]?identical|identical"
    r"|(?:期望的?)?像素(?:摘要)?(?:必须|应|也要|也|均|都)?相同",
    _re.IGNORECASE)
MEMBER_PXL_PATTERN = _re.compile(r"members/([^/\s`]+)/expected\.pxl(?![A-Za-z0-9._-])")
MEMBER_DIGEST_PATTERN = _re.compile(
    r"members/([^/\s`]+)/expected\.pixels\.sha256(?![A-Za-z0-9._-])")
TOTAL_COUNT_KEYWORD_PATTERN = _re.compile(
    r"行数|成员目录数|(?<!正例)(?<!缺陷)(?:总成员|成员总数|成员数)")
ATTACHED_COUNT_PATTERN = _re.compile(
    r"(?:[=＝:：]|为|是)\s*\*{0,2}(\d+)\*{0,2}\s*个?")
TOTAL_CHAINED_COUNT_PATTERN = _re.compile(
    r"\s*(?:[=＝:：]|为|是)\s*(?:共|数量|数|合计)?\s*"
    r"\*{0,2}(\d+)\*{0,2}\s*个?")
TOTAL_LEFTOVER_CONNECTOR_PATTERN = _re.compile(r"\s*(?:[=＝:：]|为|是)\s*")
TRAILING_CONNECTOR_AGAIN_PATTERN = _re.compile(
    r"^(?:[=＝:：]|为|是)(?:\s|$|[=＝:：]|为|是)")
CLAUSE_SPLIT_PATTERN = _re.compile(r"[,，;；]")
LIST_ITEM_PATTERN = _re.compile(r"^\s*(?:[-*+]|\d+[.)])\s+")
SPLIT_LABEL_TEMPLATE = r"%s(?:成员)?(?:数量|数|成员数)?"
SPLIT_FIRST_COUNT_PATTERN = _re.compile(
    r"\s*(?:(?:[=＝:：]|为|是)\s*)?(?:共|数量|数|合计)?\s*"
    r"\*{0,2}(\d+)\*{0,2}\s*个?")
SPLIT_CHAINED_COUNT_PATTERN = _re.compile(
    r"\s*(?:[=＝:：]|为|是)\s*(?:共|数量|数|合计)?\s*"
    r"\*{0,2}(\d+)\*{0,2}\s*个?")
SPLIT_DECLARES_PATTERN = _re.compile(r"\s*(?:[=＝:：]|为|是|共|合计)")
SPLIT_LEFTOVER_CONNECTOR_PATTERN = _re.compile(r"\s*(?:[=＝:：]|为|是)")


def _fenced_lines(lines):
    """Per-line flag: True for a backtick/tilde fence delimiter or a line inside one."""
    mask = []
    fence = None
    for line in lines:
        body = line.lstrip(" ")
        indent = len(line) - len(body)
        if fence is None:
            match = _re.match(r"(`{3,}|~{3,})", body) if indent <= 3 else None
            if match is not None:
                fence = (match.group(1)[0], len(match.group(1)))
                mask.append(True)
            else:
                mask.append(False)
        else:
            closing = (_re.match(r"(" + _re.escape(fence[0]) + r"{3,})[ \t]*$", body)
                       if indent <= 3 else None)
            if closing is not None and len(closing.group(1)) >= fence[1]:
                fence = None
            mask.append(True)
    return mask


def _aggregate_section(text):
    """Return the `## aggregate` section of notes.md, up to the next `## ` heading.

    The heading must be a real Markdown level-2 heading on its own line outside any fenced
    code block; a prose line that merely quotes the string `## aggregate`, or a heading
    shown inside a ``` / ~~~ fence, does not open a section. The section ends at the next
    level-2 heading outside fences.
    """
    lines = text.splitlines()
    mask = _fenced_lines(lines)
    start = None
    for index, line in enumerate(lines):
        if not mask[index] and AGGREGATE_HEADING_PATTERN.match(line):
            start = index
            break
    if start is None:
        return ""
    section = [lines[start]]
    for index in range(start + 1, len(lines)):
        if not mask[index] and _re.match(r"^##\s", lines[index]):
            break
        section.append(lines[index])
    return "\n".join(section)


def _logical_lines(section):
    """Collapse soft-wrapped Markdown source lines into logical lines, skipping fences.

    Consecutive non-empty lines of one paragraph are joined with a single space, so a count
    declaration wrapped as `行数 = 成员目录数` / `  = **2**` is still one declaration. A
    line that starts a Markdown list item (`- `, `* `, `+ `, `1. `, `1) `) starts a new
    logical line instead: adjacent bullets are independent declarations, never a soft wrap
    of the previous bullet. Blank lines, headings and table rows keep their boundaries.
    Fenced code blocks are ignored entirely: example text inside a fence is not a count
    declaration.
    """
    raw_lines = section.split("\n")
    mask = _fenced_lines(raw_lines)
    out = []
    current = []

    def flush():
        if current:
            out.append(" ".join(current))
            del current[:]

    in_fence = False
    for index, raw in enumerate(raw_lines):
        if mask[index]:
            if not in_fence:
                flush()
                in_fence = True
            continue
        in_fence = False
        line = raw.strip()
        if not line:
            flush()
            continue
        if line.startswith("#") or line.startswith("|"):
            flush()
            out.append(line)
            continue
        if current and LIST_ITEM_PATTERN.match(raw):
            # A new list item is its own logical line; indented continuation lines that do
            # not start a list marker keep joining the previous logical line.
            flush()
        current.append(line)
    flush()
    return out


def _code_span_ranges(text):
    """(start, end) ranges of Markdown inline code spans (`...`) in text.

    A run of N backticks opens a span closed by the next run of exactly N backticks; an
    unmatched run is literal text. Backtick spans carry paths and code, where a word like
    `identical` is a member name and punctuation is not a claim separator.
    """
    spans = []
    index = 0
    length = len(text)
    while index < length:
        if text[index] != "`":
            index += 1
            continue
        open_end = index
        while open_end < length and text[open_end] == "`":
            open_end += 1
        ticks = open_end - index
        cursor = open_end
        closed = -1
        while cursor < length:
            if text[cursor] != "`":
                cursor += 1
                continue
            run_end = cursor
            while run_end < length and text[run_end] == "`":
                run_end += 1
            if run_end - cursor == ticks:
                closed = run_end
                break
            cursor = run_end
        if closed < 0:
            index = open_end
        else:
            spans.append((index, closed))
            index = closed
    return spans


def _mask_code_spans(text):
    """text with every inline code span blanked to spaces, preserving offsets."""
    chars = list(text)
    for start, end in _code_span_ranges(text):
        for index in range(start, end):
            chars[index] = " "
    return "".join(chars)


def _has_artifact_token(text):
    """True when text carries a backticked expected.pxl / expected.pixels.sha256 path."""
    for start, end in _code_span_ranges(text):
        body = text[start:end]
        ticks = 0
        while ticks < len(body) and body[ticks] == "`":
            ticks += 1
        content = body[ticks:len(body) - ticks] if ticks else body
        if "expected.pxl" in content or "expected.pixels.sha256" in content:
            return True
    return False


def _claim_units(line):
    """One declaration plus its predicate per unit, in source order.

    Clauses split at ; / ； / 。 only outside backticked code spans, so a member named
    `identical` or a path carrying punctuation never splits mid-token. Predicates are
    matched only outside backticks too. A clause with zero or one predicate is one unit:
    predicate-first claims (`byte-identical digests: A and B`) keep every artifact token,
    and predicate-last claims keep their group with their predicate. With two or more
    predicates, every predicate that has a complete artifact token since the previous
    cut splits the clause: a predicate-first unit starts before its own predicate (so
    the previous group keeps its members and this one keeps its predicate), while a
    predicate-last unit closes after its predicate. Multiple predicate-first claims on
    one comma-separated clause therefore stay independent groups instead of merging.
    """
    units = []
    spans = _code_span_ranges(line)
    protected = [False] * len(line)
    for start, end in spans:
        for index in range(start, end):
            protected[index] = True
    start = 0
    clauses = []
    for index, char in enumerate(line):
        if char in ";；。" and not protected[index]:
            clauses.append(line[start:index])
            start = index + 1
    clauses.append(line[start:])
    for clause in clauses:
        clause = clause.strip()
        if not clause:
            continue
        predicates = list(BYTE_IDENTITY_PATTERN.finditer(_mask_code_spans(clause)))
        if len(predicates) <= 1:
            units.append(clause)
            continue
        start = 0
        has_predicate = False
        for match in predicates:
            segment = clause[start:match.start()]
            if _has_artifact_token(segment):
                if has_predicate:
                    # Artifact tokens follow the predicate already in this unit, so
                    # this predicate opens the next independent claim.
                    unit = clause[start:match.start()].strip()
                    if unit:
                        units.append(unit)
                    start = match.start()
                    has_predicate = True
                else:
                    # Artifact tokens precede this predicate: it closes the claim.
                    unit = clause[start:match.end()].strip()
                    if unit:
                        units.append(unit)
                    start = match.end()
                    has_predicate = False
            else:
                has_predicate = True
        tail = clause[start:].strip()
        if tail:
            units.append(tail)
    return units


def _member_count_declarations(section):
    """Every total member-count number the aggregate declares, clause by clause.

    A clause mentioning 行数 / 成员目录数 / 总成员 / 成员总数 / 成员数 collects ALL numbers
    attached to it with = / : / 为 / 是 (optional ** and 个), so a contradictory
    `行数 = 成员目录数 = **3** = **4**` yields both 3 and 4 and fails validation.
    """
    values = []
    for line in _logical_lines(section):
        for clause in CLAUSE_SPLIT_PATTERN.split(line):
            if TOTAL_COUNT_KEYWORD_PATTERN.search(clause) is None:
                continue
            consumed = 0
            for match in ATTACHED_COUNT_PATTERN.finditer(clause):
                if match.start() < consumed:
                    continue
                values.append(int(match.group(1)))
                position = match.end()
                while True:
                    chained = TOTAL_CHAINED_COUNT_PATTERN.match(clause, position)
                    if chained is None:
                        break
                    values.append(int(chained.group(1)))
                    position = chained.end()
                consumed = position
                # Same trailing-connector rule as the split counts: a connector with no
                # following number is malformed. The one accepted shape is a connector
                # directly introducing a backticked descriptive target, which the real
                # corpus uses for its equality phrase naming the aggregate section.
                leftover = TOTAL_LEFTOVER_CONNECTOR_PATTERN.match(clause, position)
                if leftover is not None:
                    rest = clause[leftover.end():].strip()
                    if (not rest or not rest.startswith("`")
                            or TRAILING_CONNECTOR_AGAIN_PATTERN.match(rest) is not None):
                        values.append(None)
    return values


def _split_count_declarations(section, label):
    """Every 正例/缺陷 split-count number the aggregate declares, clause by clause.

    A clause mentioning the label collects ALL numbers attached to it: the first may
    follow the label directly (`正例成员 **2** 个`) or through `= / : / 为 / 是`, and
    every further number needs its own connector, so the contradictory
    `正例成员数 = **2** = **3**` yields [2, 3] and fails validation. A clause that opens a
    declaration with a connector but carries no number yields None (malformed), so the
    caller reports it as a disagreement; prose that merely mentions the label
    (`§13.2a(正例)`) declares nothing.
    """
    label_pattern = _re.compile(SPLIT_LABEL_TEMPLATE % label)
    values = []
    for line in _logical_lines(section):
        for clause in CLAUSE_SPLIT_PATTERN.split(line):
            for match in label_pattern.finditer(clause):
                position = match.end()
                found = SPLIT_FIRST_COUNT_PATTERN.match(clause, position)
                if found is None:
                    if SPLIT_DECLARES_PATTERN.match(clause, position) is not None:
                        values.append(None)
                    continue
                values.append(int(found.group(1)))
                position = found.end()
                while True:
                    chained = SPLIT_CHAINED_COUNT_PATTERN.match(clause, position)
                    if chained is None:
                        break
                    values.append(int(chained.group(1)))
                    position = chained.end()
                # A connector left over after the chain (a trailing `=`, or `= =` before
                # another number) is a malformed declaration, not a valid count.
                if SPLIT_LEFTOVER_CONNECTOR_PATTERN.match(clause, position) is not None:
                    values.append(None)
    return values


def _states_member_count(section, count):
    """True when at least one member count is declared and every declared one equals count."""
    declared = _member_count_declarations(section)
    return bool(declared) and all(value == count for value in declared)


def _states_split_count(section, label, count):
    """True when at least one split count is declared and every declared one equals count."""
    declared = _split_count_declarations(section, label)
    return bool(declared) and all(value == count for value in declared)


def _sample_registry_paths():
    """Registered sample paths from samples/MANIFEST.tsv, or None when that file is absent."""
    manifest = ROOT / "samples" / "MANIFEST.tsv"
    if not manifest.is_file():
        return None
    rows = manifest.read_text(encoding="utf-8-sig").splitlines()
    if not rows:
        return set()
    header = rows[0].split("\t")
    if "path" not in header:
        return set()
    at = header.index("path")
    paths = set()
    for row in rows[1:]:
        cells = row.split("\t")
        if at < len(cells) and cells[at].strip():
            paths.add(cells[at].strip())
    return paths


def _batch_input_problem(value):
    """Core §13.7: manifest input must be sample:<path relative to samples/>."""
    if not value.startswith("sample:"):
        return "input must be sample:<path relative to samples/>, got " + repr(value)
    rel = value[len("sample:"):]
    if not rel:
        return "input sample path is empty"
    if rel.startswith("members/"):
        return "input sample path must not point under members/: " + repr(value)
    if rel.startswith("/") or _re.match(r"^[A-Za-z]:", rel):
        return "input sample path must be relative to samples/: " + repr(value)
    if "\\" in rel:
        return "input sample path must not contain backslash: " + repr(value)
    if any(part in ("", ".", "..") for part in rel.split("/")):
        return "input sample path must not contain empty, '.' or '..' segments: " + repr(value)
    return None


def _batch_manifest_problems(case_dir, rows):
    """Validate every batch manifest row against Core §13.7 provenance rules."""
    problems = []
    registry = _sample_registry_paths()
    for number, row in enumerate(rows, 2):
        where = "manifest.tsv line " + str(number)
        if None in row or any(row.get(column) is None for column in BATCH_MANIFEST_COLUMNS):
            problems.append(where + " must have exactly 4 tab-separated cells")
            continue
        member = row.get("member") or ""
        value = row.get("input") or ""
        if not member:
            problems.append(where + " has an empty member name")
        elif BATCH_MEMBER_NAME_PATTERN.fullmatch(member) is None:
            problems.append(where + " has an invalid member name " + repr(member))
        problem = _batch_input_problem(value)
        if problem is not None:
            problems.append(where + " (" + member + "): " + problem)
        elif registry is not None:
            rel = value[len("sample:"):]
            if rel not in registry:
                problems.append(where + " (" + member + "): input sample path is not"
                                " registered in samples/MANIFEST.tsv: " + repr(value))
    return problems


def _batch_metadata_problems(case_dir, rows, listed):
    """Aggregate/member metadata checks for a batch whose manifest is otherwise valid."""
    case_dir = Path(case_dir)
    problems = []
    notes = case_dir / "notes.md"
    section = ""
    if not notes.is_file():
        problems.append("batch parent has no notes.md")
    else:
        try:
            notes_text = notes.read_text(encoding="utf-8-sig", errors="replace")
        except OSError as error:
            problems.append("batch parent notes.md unreadable: " + str(error))
        else:
            section = _aggregate_section(notes_text)
            if not section:
                problems.append("batch notes.md has no ## aggregate section")
            elif not _states_member_count(section, len(listed)):
                problems.append("## aggregate does not state member count " + str(len(listed)))
    defect = 0
    positive = 0
    positive_members = []
    pxl_payloads = {}
    digest_payloads = {}
    members_root = case_dir / "members"
    for row in rows:
        member = row.get("member") or ""
        value = row.get("input") or ""
        encoding = row.get("encoding")
        colors = row.get("colors")
        member_dir = members_root / member
        if not member or not member_dir.is_dir():
            continue
        member_notes = member_dir / "notes.md"
        if not member_notes.is_file():
            problems.append("member " + member + " is missing notes.md")
        else:
            try:
                member_notes_text = member_notes.read_text(encoding="utf-8-sig",
                                                            errors="replace")
            except OSError as error:
                problems.append("member " + member + " notes.md unreadable: " + str(error))
            else:
                rel = value[len("sample:"):] if value.startswith("sample:") else ""
                declared_sources = []
                for notes_line in member_notes_text.splitlines():
                    for match in SOURCE_DECLARATION_PATTERN.finditer(notes_line):
                        declared_sources.append(
                            _parse_source_declaration(notes_line[match.end():]))
                if declared_sources:
                    # An explicit declaration is authoritative: validate every one and
                    # never let a later unrelated mention of the expected path rescue a
                    # wrong, malformed or empty declared value.
                    for got in declared_sources:
                        if got != rel:
                            problems.append("member " + member + " notes.md declares source `"
                                            + got + "` but manifest.tsv input is `"
                                            + rel + "`")
                elif not rel or ("`" + rel + "`") not in member_notes_text:
                    problems.append("member " + member + " notes.md must declare source `"
                                    + rel + "`")
        if (member_dir / "expected.error").exists():
            defect += 1
            if not (member_dir / "input.png").is_file():
                problems.append("defect member " + member + " is missing input.png")
            for name in ("input.pxl", "entry.pxl"):
                if (member_dir / name).exists():
                    problems.append("defect member " + member + " must not carry " + name)
            if (member_dir / "expected.pxl").exists():
                problems.append("defect member " + member + " must not carry expected.pxl")
            if (member_dir / "expected.pixels.sha256").exists():
                problems.append("defect member " + member
                                + " must not carry expected.pixels.sha256")
            if encoding != "-" or colors != "-":
                problems.append("defect member " + member
                                + " manifest encoding/colors must be `-`")
            # Core §13.1: defect members carry input.png and no PXL document, so they are
            # extraction-side negatives; only PXL005 / PXL006 are possible there. A render-side
            # code such as PXL001 in expected.error must fail metadata, not SKIP the member.
            try:
                code = expected_code(member_dir / "expected.error")
            except (OSError, ValueError) as error:
                problems.append("defect member " + member + " expected.error invalid: "
                                + str(error))
            else:
                if code not in EXTRACTION_SIDE_CODES:
                    problems.append("defect member " + member
                                    + " expects only PXL005 or PXL006, not " + code)
        else:
            positive += 1
            positive_members.append(member)
            for name in ("input.png", "expected.pxl", "expected.pixels.sha256"):
                if not (member_dir / name).is_file():
                    problems.append("positive member " + member + " is missing " + name)
            for name in ("input.pxl", "entry.pxl"):
                if (member_dir / name).exists():
                    problems.append("positive member " + member + " must not carry " + name)
            if (member_dir / "bindings.json").exists():
                # Core §13.3.4: a base positive member's only oracle is its single
                # expected.pixels.sha256; named bindings targets would replace that
                # mandatory default digest with per-target oracles.
                try:
                    member_targets = targets_of(member_dir)
                except (OSError, ValueError) as error:
                    problems.append("positive member " + member
                                    + " bindings are invalid: " + str(error))
                else:
                    if any(target is not None for target, _values in member_targets):
                        problems.append("positive member " + member
                                        + " must not use named bindings targets")
            for oracle in pixel_oracle_names({path.name for path in member_dir.iterdir()
                                              if path.is_file()}):
                oracle_path = member_dir / oracle
                if not oracle_path.is_file():
                    continue
                try:
                    read_digest(oracle_path)
                except (OSError, ValueError) as error:
                    problems.append("positive member " + member + " oracle invalid: "
                                    + str(error))
                else:
                    if oracle == "expected.pixels.sha256":
                        digest_payloads[member] = oracle_path.read_bytes()
            pxl = member_dir / "expected.pxl"
            if pxl.is_file():
                try:
                    payload = pxl.read_bytes()
                except OSError as error:
                    problems.append("positive member " + member
                                    + " expected.pxl unreadable: " + str(error))
                else:
                    pxl_payloads[member] = payload
                    try:
                        parsed = json.loads(payload.decode("utf-8-sig"))
                    except (UnicodeDecodeError, ValueError) as error:
                        problems.append("positive member " + member
                                        + " expected.pxl is not valid JSON: " + str(error))
                    except RecursionError:
                        problems.append("positive member " + member
                                        + " expected.pxl is not valid JSON: nesting too deep")
                    else:
                        if not isinstance(parsed, dict):
                            problems.append("positive member " + member
                                            + " expected.pxl is not a JSON object")
                        else:
                            if parsed.get("encoding") != encoding:
                                problems.append("positive member " + member
                                                + " expected.pxl encoding "
                                                + repr(parsed.get("encoding"))
                                                + " != manifest " + repr(encoding))
                            try:
                                want_colors = int(colors)
                            except (TypeError, ValueError):
                                problems.append("positive member " + member
                                                + " manifest colors is not an integer: "
                                                + repr(colors))
                            else:
                                palette = parsed.get("palette")
                                if not isinstance(palette, list):
                                    problems.append("positive member " + member
                                                    + " expected.pxl palette is not a list")
                                elif len(palette) != want_colors:
                                    problems.append("positive member " + member
                                                    + " expected.pxl palette length "
                                                    + str(len(palette))
                                                    + " != manifest colors "
                                                    + str(want_colors))
    # Core §13.7 split counts: every declared 正例/缺陷 number must equal the actual count;
    # when defect members exist both declarations must be present. Contradictory notes such
    # as `行数 = 3，成员目录数 = **2**` fail here instead of passing on one matching number.
    positive_declared = _split_count_declarations(section, "正例")
    defect_declared = _split_count_declarations(section, "缺陷")
    if any(value != positive for value in positive_declared):
        problems.append("## aggregate states 正例 count that disagrees with " + str(positive))
    elif defect > 0 and not positive_declared:
        problems.append("## aggregate does not state 正例 count " + str(positive))
    if any(value != defect for value in defect_declared):
        problems.append("## aggregate states 缺陷 count that disagrees with " + str(defect))
    elif defect > 0 and not defect_declared:
        problems.append("## aggregate does not state 缺陷 count " + str(defect))
    # Core §13.7 dedupe group: only the LISTED member group has to be byte-identical, not
    # any two positive members. Claims are processed in order with a single `last_pxl_group`:
    # a digest claim that names no members inherits ONLY the PXL group declared on this line
    # or the most recent PXL claim, never the union of every PXL group in the section.
    lines = _logical_lines(section) if section else []
    units = [unit for line in lines for unit in _claim_units(line)]
    last_pxl_group = []
    validated_digest_groups = set()
    for unit in units:
        identity = BYTE_IDENTITY_PATTERN.search(_mask_code_spans(unit)) is not None
        if identity and "expected.pxl" in unit:
            names = []
            for match in MEMBER_PXL_PATTERN.finditer(unit):
                if match.group(1) not in names:
                    names.append(match.group(1))
            if len(names) < 2:
                problems.append("## aggregate claims expected.pxl files are byte-identical but"
                                " lists no group of at least 2 members")
            else:
                group_payloads = {}
                complete = True
                for member in names:
                    if member not in listed:
                        problems.append("## aggregate byte-identical expected.pxl group lists "
                                        + member + " which manifest.tsv does not list")
                        complete = False
                    elif member not in positive_members:
                        problems.append("## aggregate byte-identical expected.pxl group lists "
                                        + member + " which is not a positive member")
                        complete = False
                    elif member not in pxl_payloads:
                        problems.append("## aggregate byte-identical expected.pxl group member "
                                        + member + " has no readable expected.pxl")
                        complete = False
                    else:
                        group_payloads[member] = pxl_payloads[member]
                if complete and len(set(group_payloads.values())) != 1:
                    problems.append("## aggregate claims expected.pxl files are byte-identical but "
                                    + ", ".join(names) + " differ byte for byte")
            last_pxl_group = names
        if not (identity and "expected.pixels.sha256" in unit):
            continue
        explicit = []
        for match in MEMBER_DIGEST_PATTERN.finditer(unit):
            if match.group(1) not in explicit:
                explicit.append(match.group(1))
        group = explicit if explicit else list(last_pxl_group)
        if len(explicit) == 1:
            # A claim naming one digest has no pair to compare: validate that member's
            # existence/positivity only, never drop it in favor of an inherited group.
            member = explicit[0]
            if member not in listed:
                problems.append("## aggregate byte-identical expected.pixels.sha256 group"
                                " lists " + member + " which manifest.tsv does not list")
            elif member not in positive_members:
                problems.append("## aggregate byte-identical expected.pixels.sha256 group"
                                " lists " + member + " which is not a positive member")
            elif member not in digest_payloads:
                problems.append("## aggregate byte-identical expected.pixels.sha256 group"
                                " member " + member + " has no readable"
                                " expected.pixels.sha256")
            continue
        if len(group) < 2:
            problems.append("## aggregate claims expected.pixels.sha256 files are"
                            " byte-identical but lists no group of at least 2 members")
            continue
        key = tuple(group)
        if key in validated_digest_groups:
            continue
        validated_digest_groups.add(key)
        group_digests = {}
        complete = True
        for member in group:
            if member not in listed:
                problems.append("## aggregate byte-identical expected.pixels.sha256 group"
                                " lists " + member + " which manifest.tsv does not list")
                complete = False
            elif member not in positive_members:
                problems.append("## aggregate byte-identical expected.pixels.sha256 group"
                                " lists " + member + " which is not a positive member")
                complete = False
            elif member not in digest_payloads:
                problems.append("## aggregate byte-identical expected.pixels.sha256 group"
                                " member " + member + " has no readable"
                                " expected.pixels.sha256")
                complete = False
            else:
                group_digests[member] = digest_payloads[member]
        if complete and len(set(group_digests.values())) != 1:
            problems.append("## aggregate claims expected.pixels.sha256 files are"
                            " byte-identical but " + ", ".join(group) + " differ")
    return problems


def _batch_member_problem(member_dir, probe):
    """Why one batch member cannot be run, or None when it has a runnable target and oracle.

    A member holds either a PXL compile target (with its pixel oracle) or only an
    importer-side fixture (input.png + expected.error), such as the palette-overflow
    members of real-fluid-source-255. Both shapes are runnable; an empty directory or a
    missing oracle is not.
    """
    if not member_dir.is_dir():
        return "member directory does not exist"
    if ((member_dir / "manifest.tsv").exists()
            or (member_dir / "members").is_dir()):
        return "batch member must not contain batch metadata (manifest.tsv or members/)"
    if (member_dir / "expected.error").exists():
        # Defect member: input.png + expected.error (extraction-side PXL005/PXL006), no PXL
        # document. Batch metadata validates member SHAPE and oracle presence only: PXL005
        # palette overflow is a valid PNG and PXL006's unknown-critical case is accepted by
        # the permissive reference decoder, so the png_probe/reference assertions belong to
        # the member's own run when selected, never to the parent's metadata check. Extra
        # document artifacts (or render-side codes) make the member unrunnable here too.
        extras = [name for name in ("input.pxl", "entry.pxl", "expected.pxl")
                  if (member_dir / name).exists()]
        if extras:
            return "defect member must not carry " + ", ".join(extras)
        if (member_dir / "expected.pixels.sha256").exists():
            return "defect member must not carry expected.pixels.sha256"
        if not (member_dir / "input.png").is_file():
            return "defect member is missing input.png"
        try:
            code = expected_code(member_dir / "expected.error")
        except (OSError, ValueError) as error:
            return "member expected.error invalid: " + str(error)
        if code not in EXTRACTION_SIDE_CODES:
            return "member expected.error expects only PXL005 or PXL006, not " + code
        return None
    extras = [name for name in ("input.pxl", "entry.pxl")
              if (member_dir / name).exists()]
    if extras:
        # A positive batch member compiles expected.pxl; an extra input.pxl/entry.pxl would
        # let the member validate one document and compile another.
        return "batch member must not carry " + ", ".join(extras)
    if document_of(member_dir) is not None:
        try:
            targets = targets_of(member_dir)
        except (OSError, ValueError, SystemExit) as error:
            return "member bindings are invalid: " + str(error)
        if any(target is not None for target, _values in targets):
            return ("positive member " + member_dir.name
                    + " must not use named bindings targets")
        for target, _values in targets:
            if target is None:
                digest = member_dir / "expected.pixels.sha256"
            else:
                digest = member_dir / ("expected." + str(target) + ".pixels.sha256")
            if not digest.is_file():
                return ("member target " + ("<default>" if target is None else str(target))
                        + " has no oracle " + digest.name)
        return None
    if (pixel_oracle_names({path.name for path in member_dir.iterdir() if path.is_file()})
            or (member_dir / "bindings.json").exists()):
        # Positive member shape (pixel oracle present) whose source document was deleted:
        # a copied corpus that dropped a member's .pxl must fail, not be accepted as a
        # fixture of some other kind.
        return "member has no source document (entry.pxl/expected.pxl/input.pxl)"
    return "member has no compile target (entry.pxl/expected.pxl/input.pxl) or importer fixture (input.png + expected.error)"


def _matches_only(suite, case_dir, only):
    """True when --only names this case itself or one of its owning batch cases.

    A batch parent (real-chain-overlay-dedupe) owns members/<name> cases whose own directory
    names need not contain the parent name, so --only <batch-parent> must select them. Only
    ancestors that actually ARE batch cases (carry manifest.tsv) count: structural container
    directories such as members/ or negative/ are not case names, and matching them turned
    --only members into 658 unrelated cases.
    """
    base = (CONF / "cases" if suite == "base" else CONF / "v1" / "cases").resolve()
    current = case_dir.resolve()
    if only in current.name:
        return True
    for ancestor in current.parents:
        if ancestor == base or base not in ancestor.parents:
            break
        if only in ancestor.name and (ancestor / "manifest.tsv").is_file():
            return True
    return False


def run(binary, argv, workdir):
    # 显式 UTF-8：Windows 的 text=True 用**本地代码页**（zh-CN 是 GBK）解码子进程输出，
    # 而 CLI 的诊断行是 UTF-8 —— 不钉编码会在中文 Windows 上直接 UnicodeDecodeError。
    completed = subprocess.run([binary] + argv, capture_output=True, text=True, cwd=workdir,
                               encoding="utf-8", errors="replace")
    return completed.returncode, completed.stdout, completed.stderr


# 喂给编译器的合成文档：唯一的用途是让 PNG 解码路径被走到。图层里必须真的引用那个资产，
# 否则它不会被解析（会话只在引用时加载资产）。
PNG_PROBE_DOCUMENT = (
    '{"format":"PXL","version":1,"width":1,"height":1,"encoding":"char",'
    '"palette":["FF0000FF"],'
    '"assets":{"img":{"kind":"png","path":"input.png"}},'
    '"layers":[{"name":"a","blend":"normal","ops":[{"op":"stamp","asset":"img","x":0,"y":0}]}]}'
)


# importer 的期望码与"作为 PXL 资产引用"时的判定不总是同一个：字节不是 PNG 时，importer 报
# PXL006（它就是在解 PNG），而文档里声明 kind=png 却拿到非 PNG 字节按规范是 PXL009（类型不符
# 先于解码）。这类用例在资产语境下无法用同一个码表达，显式豁免并写明理由，而不是静默跳过。
PNG_ASSET_TYPE_MISMATCH = {"neg-png-bad-signature"}


def check_png_case(binary, suite, case_dir, report, tmpdir):
    """用合成文档跑 importer 侧的 PNG 负例，断言编译器报出与用例相同的码。"""
    name = suite + "/" + case_dir.name
    want = expected_code(case_dir / "expected.error")
    if want is None:
        report.skip(name, "no expected.error code")
        return
    if case_dir.name in PNG_ASSET_TYPE_MISMATCH:
        # 资产入口对坏签名先报 PXL009（声明 png、字节却不是 PNG 的**类型检查**），那不是
        # 解码器的门禁。规范要求同一个 neg-png-* 也必须在实现自己的 PNG 解码器上跑：用
        # png_probe 直接喂 input.png，断言解码器本身报 PXL006 且理由匹配 expected.error_detail。
        probe = str(Path(binary).with_name("png_probe.exe" if os.name == "nt" else "png_probe"))
        code, _, err = run(probe, ["decode", "input.png"], str(case_dir))
        if code != 1:
            report.fail(name, "png_probe decode exit " + str(code) + ", want 1: " + err.strip()[:120])
            return
        seen = CODE_PATTERN.search(err)
        if seen is None or seen.group(0) != want:
            report.fail(name, "png_probe decode code " + (seen.group(0) if seen else "none")
                         + ", want " + want + ": " + err.strip()[:120])
            return
        if not check_detail(report, name, err, case_dir / "expected.error"):
            return
        report.pass_()
        return
    # 必须绝对化：同一个相对路径既做 cwd 又做 --asset-root，子进程切到该目录后会把资产根
    # 解析成「目录/目录」，resolver 拒绝它，这类用例就被报成 CLI001 的假失败。
    base = "png-" + worker_stem(suite, case_dir, None)
    work = (Path(tmpdir) / base).resolve()
    if work.exists():
        shutil.rmtree(str(work), ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    shutil.copy(str(case_dir / "input.png"), str(work / "input.png"))
    (work / "entry.pxl").write_text(PNG_PROBE_DOCUMENT, encoding="utf-8")
    code, _, err = run(binary, ["check", "entry.pxl", "--asset-root", str(work)], str(work))
    if code != 3:
        report.fail(name, "check exit " + str(code) + ", want 3 (" + want + ")")
        return
    seen = CODE_PATTERN.search(err)
    if seen is None or seen.group(0) != want:
        report.fail(name, "stderr code " + (seen.group(0) if seen else "none") + ", want " + want
                     + ": " + err.strip()[:120])
        return
    if not check_detail(report, name, err, case_dir / "expected.error"):
        return
    # §13.2c 的第二个条件：失败时不得留下任何输出文件。用独立路径跑 compile 验证。
    out_png = (Path(tmpdir) / (base + "-neg.png")).resolve()
    out_deps = (Path(tmpdir) / (base + "-neg.tsv")).resolve()
    out_png.unlink(missing_ok=True)
    out_deps.unlink(missing_ok=True)
    ccode, _, cerr = run(binary, ["compile", "entry.pxl", "--asset-root", str(work),
                                  "-o", str(out_png), "--deps", str(out_deps)], str(work))
    if ccode != 3:
        report.fail(name, "compile exit " + str(ccode) + ", want 3: " + cerr.strip()[:120])
        return
    cseen = CODE_PATTERN.search(cerr)
    if cseen is None or cseen.group(0) != want:
        report.fail(name, "compile stderr code " + (cseen.group(0) if cseen else "none")
                     + ", want " + want + ": " + cerr.strip()[:120])
        return
    if not check_detail(report, name, cerr, case_dir / "expected.error"):
        return
    if out_png.exists() or out_deps.exists():
        report.fail(name, "negative case produced an output file")
        return
    report.pass_()


def check_png_decode(probe, case_dir, name, report):
    # Same independent oracle used by the Importer round-trip verification.
    try:
        width, height, rgba = png_ref.decode_rgba8((case_dir / "input.png").read_bytes())
    except png_ref.PngRefError as error:
        report.fail(name, "reference cannot decode input.png: " + str(error))
        return False
    want = [f"{width} {height}", hashlib.sha256(rgba).hexdigest()]
    code, out, err = run(probe, ["decode", "input.png"], str(case_dir))
    if code or out.splitlines() != want:
        report.fail(name, "input.png decode: expected " + " / ".join(want)
                    + ", got " + (err if code else out).strip().replace("\n", " / "))
        return False
    return True


def check_case(binary, suite, case_dir, mode, report, tmpdir):
    name = suite + "/" + case_dir.name
    root = str(case_dir)
    form = _case_index_form(case_dir)
    shape = indexed_shape_problems(suite, case_dir)
    if shape:
        # §13.3 / Extension §13.3.5: indexed non-batch shape and index/artifact agreement
        # are checked before any compile/negative/PNG work.
        report.fail(name, "; ".join(shape))
        return
    if mode == "pending":
        report.skip(name, "pending case (not counted as pass)")
        return
    if form == "bindings" or _v1_indexed_form(case_dir) is not None:
        # Extension §13.3.1: an indexed current-suite case's entry logical path is ALWAYS
        # entry.pxl; document_of's fallback to expected.pxl/input.pxl would compile a renamed
        # source and still pass while the real entry was gone.
        document = "entry.pxl"
    else:
        document = document_of(case_dir) or ("expected.pxl" if mode == "single" else "entry.pxl")
    if mode == "negative":
        if not (case_dir / "expected.error").is_file():
            # A declared negative whose error oracle is gone is a broken copy, not a skip.
            if mode == "negative" or _v1_indexed_form(case_dir) is not None:
                report.fail(name, "no expected.error")
            else:
                report.skip(name, "no expected.error code")
            return
        want = expected_code(case_dir / "expected.error")
        deps_manifest = case_dir / "expected.dependencies.tsv"
        if deps_manifest.is_file():
            try:
                problem = _dependency_manifest_problem(deps_manifest, document)
            except OSError as error:
                problem = "expected.dependencies.tsv unreadable: " + str(error)
            if problem is not None:
                report.fail(name, problem)
                return
        for target, values in targets_of(case_dir):
            label = name if target is None else name + "#" + target
            argv = ["check", document, "--asset-root", root] + bind_args(values)
            code, _, err = run(binary, argv, root)
            if code != 3:
                report.fail(label, "check exit " + str(code) + ", want 3 (" + want + ")")
                return
            # 等值比较首个码，而不是子串搜索：子串搜索会让「PXL002 恰好出现在一条 PXL012
            # 诊断的细节文本里」这种情形通过，而规范判的是**报出来的那个码**。
            seen = CODE_PATTERN.search(err)
            if seen is None or seen.group(0) != want:
                report.fail(label, "stderr code " + (seen.group(0) if seen else "none") + ", want "
                             + want + ": " + err.strip()[:120])
                return
            if not check_detail(report, label, err, case_dir / "expected.error"):
                return
            # 规范 §13.2c：负例通过还要求**未产出任何输出文件**。只跑 check 看不到这一点——
            # 编译器哪怕先写出 PNG 再返回预期错误码，check 也照样通过。用独立输出路径跑一次
            # compile，失败后确认 PNG 与清单都没有出现。
            stem = worker_stem(suite, case_dir, target)
            out_png = Path(tmpdir) / (stem + "-neg.png")
            out_deps = Path(tmpdir) / (stem + "-neg.tsv")
            out_png.unlink(missing_ok=True)
            out_deps.unlink(missing_ok=True)
            carb = ["compile", document, "--asset-root", root, "-o", str(out_png),
                    "--deps", str(out_deps)] + bind_args(values)
            ccode, _, cerr = run(binary, carb, root)
            if ccode != 3:
                report.fail(label, "compile exit " + str(ccode) + ", want 3: " + cerr.strip()[:120])
                return
            cseen = CODE_PATTERN.search(cerr)
            if cseen is None or cseen.group(0) != want:
                report.fail(label, "compile stderr code " + (cseen.group(0) if cseen else "none")
                             + ", want " + want + ": " + cerr.strip()[:120])
                return
            if not check_detail(report, label, cerr, case_dir / "expected.error"):
                return
            if out_png.exists() or out_deps.exists():
                report.fail(label, "negative case produced an output file")
                return
        report.pass_()
        return

    entry = document
    if not (case_dir / entry).exists():
        # compile/single are compiler positives recognised by their artifacts; a missing
        # source document means the corpus copy is incomplete, never an importer-only skip.
        report.fail(name, "no source document " + entry)
        return
    if form == "bindings" and (case_dir / "expected.error").exists():
        # §13.3.3: form=bindings is a positive multi-target case; expected.error is not an
        # oracle it may carry, and letting it pick the negative branch bypassed every digest.
        report.fail(name, "form=bindings case must not carry expected.error; every target"
                    " needs expected.<name>.pixels.sha256")
        return
    deps = case_dir / "expected.dependencies.tsv"
    for target, values in targets_of(case_dir):
        label = name if target is None else name + "#" + target
        if suite == "base" and target is not None:
            # Core §13.3.4: the base suite has no bindings.json at all; a base positive
            # must validate its single expected.pixels.sha256, never a named target oracle.
            report.fail(label, "base positive case must not use named bindings targets;"
                        " expected.pixels.sha256 is the only oracle")
            return
        digest = (case_dir / ("expected." + target + ".pixels.sha256") if target is not None
                  else case_dir / "expected.pixels.sha256")
        if not digest.exists():
            # 已识别为编译器正例（entry.pxl / expected.pxl）却缺少像素基准：这是语料副本
            # 不完整，不是「平台不支持的用例」。静默跳过会让不完整的副本悄悄丢失覆盖。
            report.fail(label, "no " + digest.name)
            return
        stem = worker_stem(suite, case_dir, target)
        out_png = Path(tmpdir) / (stem + ".png")
        argv = ["compile", entry, "--asset-root", root, "-o", str(out_png)] + bind_args(values)
        deps_out = Path(tmpdir) / (stem + ".deps.tsv")
        out_png.unlink(missing_ok=True)
        deps_out.unlink(missing_ok=True)
        if deps.exists():
            argv += ["--deps", str(deps_out)]
        code, _, err = run(binary, argv, root)
        if code != 0:
            report.fail(label, "compile exit " + str(code) + ": " + err.strip()[:140])
            return
        if not out_png.exists():
            report.fail(label, "no output png")
            return
        try:
            want = read_digest(digest)
        except (OSError, ValueError) as error:
            report.fail(label, str(error))
            return
        raw_png = out_png.read_bytes()
        try:
            width, height, rgba = png_ref.decode_rgba8(raw_png)
        except png_ref.PngRefError as error:
            # 非法 PNG 输出是「编译器写坏了产物」的失败，不是门禁自身的崩溃：
            # PngRefError 不是 OSError/ValueError，不接就会丢掉整份失败汇总。
            report.fail(label, "compiler output is not a valid PNG: " + str(error))
            return
        problem = _writer_layout_problem(raw_png, width, height)
        if problem is not None:
            report.fail(label, problem)
            return
        # 本套件自身的索引行（v1 无 size 列）或入口文档的 width/height；不按裸文件名跨套件借行。
        size = expected_size_of(case_dir)
        if size is None:
            report.fail(label, "cannot determine expected size for " + str(entry))
            return
        if (width, height) != size:
            report.fail(label, "size " + str(width) + "x" + str(height) + " != " +
                         str(size[0]) + "x" + str(size[1]))
            return
        got = hashlib.sha256(rgba).hexdigest()
        if (suite == "base"
                and (case_dir / "input.png").is_file()
                and not (case_dir / "expected.error").exists()):
            # Core §13.2a clauses 3 and 5: an accepted input.png is the round-trip reference,
            # so the rendered output must match the decoded input dimensions and RGBA bytes.
            # Only core (base) fixtures are PNG→PXL round trips: a current-suite graph may
            # legitimately store one of its assets at the logical path input.png, which is
            # not the rendered output's source image.
            try:
                in_w, in_h, in_rgba = png_ref.decode_rgba8((case_dir / "input.png").read_bytes())
            except (png_ref.PngRefError, OSError) as error:
                report.fail(label, "reference cannot decode input.png: " + str(error))
                return
            in_sha = hashlib.sha256(in_rgba).hexdigest()
            if (width, height) != (in_w, in_h) or got != in_sha:
                report.fail(label, "round-trip mismatch: rendered " + str(width) + "x"
                            + str(height) + " " + got[:16] + " vs input.png "
                            + str(in_w) + "x" + str(in_h) + " " + in_sha[:16])
                return
        if got != want:
            report.fail(label, "pixels " + got[:16] + " != " + want[:16])
            return
        if deps.exists():
            if not deps_out.exists():
                report.fail(label, "no --deps output")
                return
            if deps_out.read_bytes() != deps.read_bytes():
                report.fail(label, "--deps bytes differ")
                return
    report.pass_()


def default_work_dir(binary):
    return Path(binary).resolve().parent / "texel-gate-work"


def default_binary_path(root=None):
    """Default compiler path under <root>/build/cpp (single- and multi-config layouts)."""
    base = Path(root or ROOT) / "build" / "cpp"
    name = "texel-compiler-cpp" + (".exe" if os.name == "nt" else "")
    candidates = [base / name, base / "Release" / name]
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return candidates[0]


def read_profile(binary):
    """从被测编译器的 capabilities --json 读 conformance_profile(§13.2)。"""
    try:
        completed = subprocess.run([binary, "capabilities", "--json"], capture_output=True,
                                   text=True, encoding="utf-8", errors="replace")
    except OSError:
        return None
    if completed.returncode != 0:
        return None
    try:
        payload = json.loads(completed.stdout)
    except ValueError:
        return None
    profile = payload.get("conformance_profile") if isinstance(payload, dict) else None
    return profile if isinstance(profile, str) and profile else None


def select_profile(profile):
    """按 profiles.tsv 做集合代数:并集减精确排除(§13.2)。components 即本 runner 的 v1。"""
    path = CONF / "profiles.tsv"
    if not path.is_file():
        raise SystemExit("缺少 " + str(path))
    selection = {}
    seen_actions = {}
    # F54-01：与公共选择器 profile_select._read_rows 的 splitlines() 一致；
    # 只按 \n 拆分会把 \u2028/\x0c 等换行符留在行内，导致带缩进注释吞掉后续有效行。
    for line in path.read_text(encoding="utf-8").splitlines():
        # F53-03：与公共选择器 profile_select._read_rows 一致——空白行/带前导空白的
        # 注释都跳过，四列分别 strip 后再按档案名过滤与校验语义，避免 " pxl-v1" 这类
        # 属于当前档案的非法行被当成别的档案跳过。
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        cells = line.split("\t")
        if len(cells) != 4:
            raise SystemExit("profiles.tsv 不是四列: " + line)
        name, suite, action, case = (cell.strip() for cell in cells)
        # F52-08：与公共选择器（profile_select.py）一致，先按档案名过滤，再检查该档案
        # 自己的 suite/action 语义；别的档案里写什么都不影响本档案的选择。
        if name != profile:
            continue
        # 公共选择器只认 base 与 components；"v1" 只是本 runner 内部的目录名，
        # 不是合法 suite 名（R9-4）。
        if suite not in ("base", "components"):
            raise SystemExit("profiles.tsv 引用了不存在的 suite: " + suite)
        if suite == "components":
            suite = "v1"
        if action not in ("include_all", "include", "exclude"):
            raise SystemExit("profiles.tsv 的 action 非法: " + action)
        if action == "include_all" and case != "-":
            raise SystemExit("include_all 的 case 列必须写 -")
        if action != "include_all" and case == "-":
            raise SystemExit("include/exclude 必须给出精确 case")
        bucket = selection.setdefault(suite, {"include_all": False, "include": set(),
                                              "exclude": set()})
        key = (suite, case)
        if action in ("include_all", "include"):
            if seen_actions.get(key) == "exclude":
                raise SystemExit("同一档案下动作冲突: " + suite + "/" + case)
            seen_actions[key] = "include"
            if action == "include_all":
                bucket["include_all"] = True
            else:
                bucket["include"].add(case)
        else:
            if seen_actions.get(key) == "include":
                raise SystemExit("同一档案下动作冲突: " + suite + "/" + case)
            seen_actions[key] = "exclude"
            bucket["exclude"].add(case)
    # 精确 include/exclude 必须指向该 suite 索引里真实存在的 case:过期条目不能静默忽略,
    # 否则档案声明的集合与实际跑的集合不一致(与 spec/conformance/tools/profile_select.py 同判据)。
    for suite, bucket in selection.items():
        index = CONF / ("CASES.tsv" if suite == "base" else "v1/CASES.tsv")
        if not index.is_file():
            # 公共选择器要求每个被选中的套件都有索引（R9-4：缺失索引时此前静默
            # 当成空集合，include_all 反而放行所有发现的用例）。
            raise SystemExit("profiles.tsv 引用了缺少索引的 suite: " + suite
                             + " (" + str(index) + ")")
        known = set(case for case, _cells in _index_rows(suite))
        if bucket["include_all"] and not known:
            raise SystemExit("profiles.tsv 选中了空索引的 suite: " + suite)
        for case in sorted(bucket["include"] | bucket["exclude"]):
            if case not in known:
                raise SystemExit("profiles.tsv 引用了不存在的 case: " + suite + "/" + case)
        # 排除必须落在包含集合之内(include_all 或显式 include):排除一个从未选中的 case
        # 说明档案映射写错了,不能静默接受(与 spec/conformance/tools/profile_select.py 同判据)。
        if not bucket["include_all"]:
            for case in sorted(bucket["exclude"]):
                if case not in bucket["include"]:
                    raise SystemExit("profiles.tsv 排除了未被选中的 case: " + suite + "/" + case)
    if not any(bucket["include_all"] or bucket["include"] for bucket in selection.values()):
        raise SystemExit("档案 " + profile + " 的选择集为空")
    return selection


def _profile_selected(suite, case_dir, selection):
    """该用例是否被档案选中。批成员归属其批父目录(索引里的 case 名)。"""
    bucket = selection.get(suite)
    if bucket is None:
        return False
    base = CONF / "cases" if suite == "base" else CONF / "v1" / "cases"
    try:
        rel = Path(case_dir).relative_to(base).as_posix()
    except ValueError:
        rel = Path(case_dir).name
    known = set(case for case, _cells in _index_rows(suite))
    key = rel
    while key not in known and "/" in key:
        key = key.rsplit("/", 1)[0]
    if key in bucket["exclude"]:
        return False
    if key in bucket["include"]:
        return True
    if bucket["include_all"]:
        # 只包含索引登记过的用例（批成员已上溯到批父目录）；未登记的目录即使被发现
        # 也不属于档案声明的集合（R9-4：旧条件 rel not in known 恒真会多跑孤儿副本）。
        return key in known
    return False


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default=str(default_binary_path()))
    parser.add_argument("--profile", default=None,
                        help="能力档案名;默认从被测编译器的 capabilities --json 读取")
    parser.add_argument("--suite", action="append", choices=["base", "v1"], default=None)
    parser.add_argument("--list", action="store_true", help="enumerate only, run nothing")
    parser.add_argument("--only", default=None, help="substring filter on the case name")
    parser.add_argument("--jobs", type=int, default=8, help="parallel case workers")
    parser.add_argument("--conformance-dir", default=None,
                        help="override the corpus root (use a container-local copy on mounted volumes)")
    parser.add_argument("--work-dir", default=None,
                        help="where compiled outputs land (default: next to the binary)")
    args = parser.parse_args()
    suites = args.suite or ["base", "v1"]
    if args.conformance_dir:
        global CONF
        CONF = Path(args.conformance_dir).resolve()
    # 二进制必须绝对化：每个用例都以 cwd=case_dir 启动，相对路径会解析到用例目录里。
    # Linux 的 execve 按子进程 cwd 解析，Windows 的 CreateProcess 按父进程 cwd 解析——
    # 同一段代码在 Windows 上能过、在 Ubuntu 上 FileNotFoundError，就是这一处差别。
    args.binary = str(Path(args.binary).resolve())

    # §13.2:默认按被测编译器声明的能力档案 + profiles.tsv 选语料;显式 --suite 视为
    # 直接跑该 suite 全量(与 Python runner 的 --raw 同义)。没有 profiles.tsv 的临时语料
    # 不做档案过滤。
    profile = args.profile
    if profile is None and args.suite is None and (CONF / "profiles.tsv").is_file():
        profile = read_profile(args.binary)
        if profile is None:
            raise SystemExit("无法从 " + args.binary
                             + " 的 capabilities --json 读出 conformance_profile")
    selection = select_profile(profile) if profile is not None else None

    selected = [c for c in cases(suites)
                if (args.only is None or _matches_only(c[0], c[1], args.only))
                and (selection is None or _profile_selected(c[0], c[1], selection))]
    if args.list:
        counts = {}
        for suite, case_dir, mode in selected:
            counts[mode] = counts.get(mode, 0) + 1
        print("total " + str(len(selected)) + " " + json.dumps(counts, sort_keys=True))
        return 0

    probe = str(Path(args.binary).with_name("png_probe.exe" if os.name == "nt" else "png_probe"))
    report = Report()
    runnable = list(selected)
    for suite in suites:
        # Each suite index is validated suite-wide, independent of which case directories
        # were discovered and regardless of --only: a broken index must not pass because
        # the cases it would have indexed are missing or filtered out.
        label = "v1/CASES.tsv" if suite == "v1" else "CASES.tsv"
        for problem in index_global_problems(suite):
            report.fail(label, problem)

    # 输出目录不用 tempfile：Windows 上 mkdtemp 建出的目录带**受保护**的 DACL（不继承父目录），
    # 子进程写它就 EACCES——本仓库在 Windows 上实测过，CLI 会报 CLI003 而不是跑出结果。
    # os.makedirs 建出的目录正常继承权限，sandbox 与 ACL 两道都不拦。
    # 目录也必须绝对化：每个用例以 cwd=case_dir 启动，相对路径会被子进程解释成
    # 「用例目录下的同名目录」，父进程却在仓库根下建了它——两边不是同一个地方。
    tmpdir = Path(args.work_dir or default_work_dir(args.binary)).resolve()
    tmpdir.mkdir(parents=True, exist_ok=True)

    if True:
        def one(item):
            suite, case_dir, mode = item
            local = Report()
            name = suite + "/" + case_dir.name
            try:
                if mode == "missing":
                    _entry_suite, rel = _lexical_suite_relative(case_dir)
                    if rel is None:
                        rel = Path(case_dir).name
                    local.fail(name, "indexed case directory not found: " + suite + "/" + rel)
                    return local
                if mode == "batch":
                    row = _case_index_row(case_dir)
                    if row is not None and not (suite == "base"
                                                and row.get("form") == "batch"):
                        local.fail(name, "indexed case dispatched as batch with form "
                                   + repr(row.get("form")))
                        return local
                    if not (case_dir / "manifest.tsv").is_file():
                        # Indexed form=batch whose manifest.tsv was deleted: report it as a
                        # batch metadata failure instead of a raw FileNotFoundError.
                        local.fail(name, "form=batch case has no manifest.tsv")
                        return local
                    with (case_dir / "manifest.tsv").open(encoding="utf-8", newline="") as source:
                        reader = csv.DictReader(source, delimiter="\t")
                        fieldnames = list(reader.fieldnames or [])
                        manifest_rows = list(reader)
                    if tuple(fieldnames) != BATCH_MANIFEST_COLUMNS:
                        local.fail(name, "batch manifest header must be exactly member, input,"
                                   " encoding, colors (tab-separated); got " + repr(fieldnames))
                        return local
                    listed = [row.get("member") or "" for row in manifest_rows]
                    manifest_problems = _batch_manifest_problems(case_dir, manifest_rows)
                    if manifest_problems:
                        local.fail(name, "invalid batch manifest: "
                                   + "; ".join(manifest_problems))
                        return local
                    if not listed:
                        local.fail(name, "batch manifest lists no members")
                        return local
                    members_root = case_dir / "members"
                    actual = ([path.name for path in members_root.iterdir() if path.is_dir()]
                              if members_root.is_dir() else [])
                    if sorted(listed) != sorted(actual):
                        local.fail(name, "manifest.tsv does not match the member directories")
                    else:
                        problems = []
                        for member in listed:
                            problem = _batch_member_problem(members_root / member, probe)
                            if problem is not None:
                                problems.append(member + ": " + problem)
                        metadata_problems = _batch_metadata_problems(
                            case_dir, manifest_rows, listed)
                        if problems or metadata_problems:
                            message = ("unrunnable batch member(s): " + "; ".join(problems)
                                       if problems else "invalid batch: ")
                            if problems and metadata_problems:
                                message += "; invalid batch: " + "; ".join(metadata_problems)
                            elif not problems:
                                message += "; ".join(metadata_problems)
                            local.fail(name, message)
                        else:
                            local.metadata_pass()
                    return local
                shape = indexed_shape_problems(suite, case_dir)
                if shape:
                    # §13.3 / Extension §13.3.5: indexed non-batch shape and
                    # expected-column agreement run before decode/PNG/importer dispatch,
                    # so no mode branch can skip them.
                    local.fail(name, "; ".join(shape))
                    return local
                if mode == "pending":
                    local.skip(name, "pending case (not counted as pass)")
                    return local
                if mode == "importer":
                    local.skip(name, "importer-side case")
                    return local
                if (suite == "base" and not (case_dir / "expected.error").exists()
                        and (case_dir / "input.png").is_file()):
                    if not check_png_decode(probe, case_dir, name, local):
                        return local
                if mode == "decode":
                    local.pass_()
                elif mode == "png":
                    check_png_case(args.binary, suite, case_dir, local, tmpdir)
                else:
                    check_case(args.binary, suite, case_dir, mode, local, tmpdir)
            except (OSError, ValueError) as error:
                local.fail(name, str(error))
            return local

        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            for local in pool.map(one, runnable):
                report.ok += local.ok
                report.metadata += local.metadata
                report.skipped += local.skipped
                report.failures.extend(local.failures)

    print("passed " + str(report.ok) + ", skipped " + str(report.skipped) + ", failed " + str(len(report.failures)))
    if report.metadata:
        print("metadata checks passed " + str(report.metadata)
              + " (not counted as executed cases)")
    # 一条都没有真正跑过（空语料、--only 拼错）时退 0 是假绿：门禁必须响。
    # 已经有用例失败时不再补这一句：那时失败原因已经写清楚了。
    if report.ok == 0 and not report.failures:
        print("FAIL <none>: no case was executed (empty corpus or --only matched nothing)",
              file=sys.stderr)
    if report.ok == 0 or report.failures:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
