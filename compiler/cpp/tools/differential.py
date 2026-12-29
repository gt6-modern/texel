#!/usr/bin/env python3
"""Differential runner: the C++ CLI against the Java CLI on the same corpus target.

Why this exists: the conformance gate compares codes and pixels, never "what the line actually
says". What drifts between two implementations is diagnostic text, usage messages, and the bytes
`--deps -` writes to stdout. This runner executes both CLIs and compares exit code, stdout and
stderr byte for byte; the only normalisation is the program-name prefix, which is supposed to
differ (`texel-compiler: ` vs `texel-compiler-cpp: `).

Every target of a bindings case is compared with its own bindings — running only the first target
would silently skip the rest, which is how a "816 compared, 0 mismatches" claim can be true and
still uninformative.
"""
import argparse
import hashlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import conformance as corpus  # noqa: E402  (same runner, same corpus walk; not a copy)

PREFIX = re.compile(rb"^texel-compiler(?:-cpp)?: ", re.MULTILINE)

#: A comparable language result: success (0), usage (2) or PXL semantic failure (3).
#: Exit 4 is host I/O (CLI001/CLI003); negative exits are crashes. Two identical
#: infrastructure failures must never count as agreement (F45-04).
ALLOWED_EXITS = (0, 2, 3)


def infrastructure_label(left, right):
    return " (infrastructure failure exit " + str(left) + "/" + str(right) + ")"


def command_of(spec):
    return [spec]


def run(command, args, cwd):
    done = subprocess.run(command + args, capture_output=True, cwd=str(cwd))
    return done.returncode, done.stdout, done.stderr


def normalize(data):
    # 行尾先归一：Java 在 Windows 上把 System.out/err 的 '\n' 翻成 "\r\n"（平台文本模式），
    # 而本 CLI 用二进制模式只写 '\n'。不归一就会把"传输层的行尾约定"当成 180 处诊断文本
    # 不一致——那既不是语义差异，也不是任何一侧的缺陷。
    return PREFIX.sub(b"PROG: ", data.replace(b"\r\n", b"\n"))


def preview(data, limit):
    return repr(normalize(data)[:limit].decode("utf-8", errors="surrogateescape"))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cpp", required=True, help="C++ CLI binary")
    parser.add_argument("--java", required=True, help="Java CLI executable")
    # 批处理文件不能直接 exec：Windows 上必须经 cmd /c。单独一个开关比让调用方
    # 去拼 "cmd /c ..." 更可靠（引号在 cmd 与 python 之间会被吞一层）。
    parser.add_argument("--java-wrapper", action="store_true",
                        help="run --java through cmd /c (Windows .bat launcher)")
    parser.add_argument("--conformance-dir", default=None)
    parser.add_argument("--only", default=None)
    # check 只比诊断，比不了像素：default 是关，开了之后每个 target 多跑两次 compile
    # 并比解码后的 (宽, 高, RGBA8 sha256)——这是"两个实现真的画出同一张图"的唯一证据。
    parser.add_argument("--pixels", action="store_true", help="also compare compiled pixels")
    parser.add_argument("--work-dir", default=None)
    parser.add_argument("--jobs", type=int, default=8)
    args = parser.parse_args()
    if args.conformance_dir:
        corpus.CONF = Path(args.conformance_dir)
        # 用例以 cwd=case_dir 启动，CONF 会同时当作子进程工作目录与 --asset-root 用：
        # 相对路径在父进程解析一次、在子进程 cwd 下再解析一次，两次落在不同位置。
        corpus.CONF = corpus.CONF.resolve()
    # 两个 CLI 也都在 cwd=case_dir 下启动，相对路径必须先绝对化。
    args.cpp = str(Path(shutil.which(args.cpp) or args.cpp).resolve())
    args.java = str(Path(shutil.which(args.java) or args.java).resolve())

    pixel_mismatches = []
    compile_mismatches = []
    error_compared = 0
    decode_failures = []
    pixel_compared = 0
    if args.pixels:
        # 不用 tempfile：Windows 上 mkdtemp 建出的目录带受保护 DACL（不继承父目录），
        # 被测 CLI 作为子进程写它会 EACCES，两个实现会一起报 CLI003——那是环境假失败。
        # 必须绝对化：每个用例都在 cwd=case_dir 下启动，相对路径会被解析成用例目录里的那一份。
        work_root = (Path(args.work_dir) if args.work_dir
                     else (Path(args.cpp).parent / "texel-diff-work")).resolve()
        work_root.mkdir(parents=True, exist_ok=True)
    mismatches = []
    # Suite-level index problems are reported regardless of --only and of whether any
    # case directory was discovered; the remaining valid cases are still compared.
    for suite in ("base", "v1"):
        label = "v1/CASES.tsv" if suite == "v1" else "CASES.tsv"
        for problem in corpus.index_global_problems(suite):
            mismatches.append((label,
                               (2, b"", problem.encode("utf-8")),
                               (2, b"", b"invalid index")))
    compared = 0
    for suite, case_dir, mode in corpus.cases(["base", "v1"]):
        # 与 conformance.py 同一条判据（含祖先目录名）：批成员的目录名不含父批名，
        # 只按目录名过滤会把 --only <父批> 变成 0 个比对。--only 必须在 missing/跳过
        # 分支之前生效，否则语料外的缺失目录也会被报告成 --only 选中的失配。
        if args.only and not corpus._matches_only(suite, case_dir, args.only):
            continue
        if mode in ("importer", "batch"):
            continue
        if mode == "missing" or not case_dir.is_dir():
            mismatches.append((suite + "/" + case_dir.name,
                               (2, b"", b"indexed case directory not found"),
                               (2, b"", b"missing")))
            continue
        document = corpus.document_of(case_dir)
        if document is None:
            continue
        work = case_dir
        try:
            targets = corpus.targets_of(case_dir)
        except (OSError, ValueError) as error:
            # Corrupt bindings are a corpus failure, not a runner crash: report them as a
            # mismatch so the gate exits 1 with a printed label instead of raising.
            mismatches.append((suite + "/" + case_dir.name,
                               (2, b"", str(error).encode("utf-8")),
                               (2, b"", b"invalid bindings")))
            continue
        for target, values in targets:
            label = suite + "/" + case_dir.name + ("" if target is None else "#" + target)
            try:
                bound = corpus.bind_args(values)
            except (OSError, ValueError) as error:
                mismatches.append((label,
                                   (2, b"", str(error).encode("utf-8")),
                                   (2, b"", b"invalid bindings")))
                continue
            common = ["--asset-root", str(work)] + bound
            # --deps - 让两个 CLI 都把依赖清单写到 stdout：清单格式也是契约的一部分，
            # 不传的话 stdout 恒为空，下面的 stdout 比对对清单什么都没看到。
            ours = run(command_of(args.cpp), ["check", document, "--deps", "-"] + common, work)
            java_command = ["cmd", "/c", args.java] if args.java_wrapper else [args.java]
            theirs = run(java_command, ["check", document, "--deps", "-"] + common, work)
            compared += 1
            if ours[0] not in ALLOWED_EXITS or theirs[0] not in ALLOWED_EXITS:
                mismatches.append((label + infrastructure_label(ours[0], theirs[0]),
                                   ours, theirs))
            elif (ours[0] != theirs[0] or normalize(ours[1]) != normalize(theirs[1])
                    or normalize(ours[2]) != normalize(theirs[2])):
                mismatches.append((label, ours, theirs))

            if args.pixels:
                observed = []
                exit_codes = []
                for tag, command in (("cpp", command_of(args.cpp)), ("java", java_command)):
                    out_png = work_root / (corpus.worker_stem(suite, case_dir, target) + "-" + tag + ".png")
                    if out_png.exists():
                        out_png.unlink()
                    argv = ["compile", document, "--asset-root", str(work), "-o", str(out_png),
                            "--deps", "-"]
                    code, out, err = run(command, argv + corpus.bind_args(values), work)
                    exit_codes.append(code)
                    if code != 0:
                        # 失败也要可比：比**归一化后的完整 stderr**，不能截断——两个程序名
                        # 前缀长度不同，任何定长截断都会在相同诊断上切出不同的尾巴。
                        observed.append(("exit", code, normalize(err), normalize(out)))
                        continue
                    try:
                        width, height, rgba = corpus.png_ref.decode_rgba8(out_png.read_bytes())
                        # stderr is part of a successful compile's observable output too: a
                        # warning one implementation prints and the other does not is a drift.
                        observed.append((width, height, hashlib.sha256(rgba).hexdigest(),
                                         normalize(out), normalize(err)))
                    except Exception as exc:
                        decode_failures.append((label, tag, str(exc)))
                        observed.append(None)
                left, right = observed
                if left is None or right is None:
                    continue  # A decode failure is already reported separately.
                if exit_codes[0] not in ALLOWED_EXITS or exit_codes[1] not in ALLOWED_EXITS:
                    compile_mismatches.append((
                        label + infrastructure_label(exit_codes[0], exit_codes[1]),
                        left, right))
                    continue
                left_error, right_error = left[0] == "exit", right[0] == "exit"
                if left_error or right_error:
                    if left_error and right_error:
                        error_compared += 1
                    if left != right:
                        compile_mismatches.append((label, left, right))
                else:
                    pixel_compared += 1
                    if left != right:
                        pixel_mismatches.append((label, left, right))

    for label, ours, theirs in mismatches[:20]:
        print("MISMATCH " + label, flush=True)
        print("  cpp  rc=" + str(ours[0]) + " out=" + preview(ours[1], 120)
              + " err=" + preview(ours[2], 160), flush=True)
        print("  java rc=" + str(theirs[0]) + " out=" + preview(theirs[1], 120)
              + " err=" + preview(theirs[2], 160), flush=True)
    for label, ours, theirs in pixel_mismatches[:10]:
        print("PIXEL MISMATCH " + label, flush=True)
        print("  cpp  " + repr(ours), flush=True)
        print("  java " + repr(theirs), flush=True)
    for label, ours, theirs in compile_mismatches[:10]:
        print("COMPILE MISMATCH " + label, flush=True)
        print("  cpp  " + repr(ours), flush=True)
        print("  java " + repr(theirs), flush=True)
    for label, tag, message in decode_failures[:10]:
        print("PIXEL DECODE FAILURE " + label + " (" + tag + "): " + repr(message), flush=True)
    print("compared " + str(compared) + ", mismatches " + str(len(mismatches)), flush=True)
    if args.pixels:
        if pixel_compared:
            print(f"pixels compared {pixel_compared}, mismatches {len(pixel_mismatches)}",
                  flush=True)
        else:
            print("no pixel comparisons performed", flush=True)
        print(f"compile errors compared {error_compared}, compile mismatches "
              f"{len(compile_mismatches)}, decode failures {len(decode_failures)}", flush=True)
    # 一个用例都没比对时不能报成功：那等于「两个实现一致」这个结论没有证据。
    # 保留「确实比对过且没有差异」返回 0 的行为。
    if compared == 0 and not mismatches and (not args.pixels or pixel_compared == 0):
        print("differential: 没有可比对的用例（compared " + str(compared)
              + ", pixels " + str(pixel_compared) + "）", file=sys.stderr, flush=True)
        return 2
    return 1 if (mismatches or pixel_mismatches or compile_mismatches or decode_failures) else 0


if __name__ == "__main__":
    sys.exit(main())
