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
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import conformance as corpus  # noqa: E402  (same runner, same corpus walk; not a copy)

PREFIX = re.compile(rb"^texel-compiler(?:-cpp)?: ", re.MULTILINE)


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
    parser.add_argument("--jobs", type=int, default=8)
    args = parser.parse_args()
    if args.conformance_dir:
        corpus.CONF = Path(args.conformance_dir)
    # 两个 CLI 也都在 cwd=case_dir 下启动，相对路径必须先绝对化。
    args.cpp = str(Path(args.cpp).resolve())
    args.java = str(Path(args.java).resolve())

    mismatches = []
    compared = 0
    for suite, case_dir, mode in corpus.cases(["base", "v1"]):
        if mode == "importer":
            continue
        if args.only and args.only not in case_dir.name:
            continue
        document = corpus.document_of(case_dir)
        if document is None:
            continue
        work = case_dir
        for target, values in corpus.targets_of(case_dir):
            label = suite + "/" + case_dir.name + ("" if target is None else "#" + target)
            common = ["--asset-root", str(work)] + corpus.bind_args(values)
            ours = run(command_of(args.cpp), ["check", document] + common, work)
            java_command = ["cmd", "/c", args.java] if args.java_wrapper else [args.java]
            theirs = run(java_command, ["check", document] + common, work)
            compared += 1
            if (ours[0] != theirs[0] or normalize(ours[1]) != normalize(theirs[1])
                    or normalize(ours[2]) != normalize(theirs[2])):
                mismatches.append((label, ours, theirs))

    for label, ours, theirs in mismatches[:20]:
        print("MISMATCH " + label, flush=True)
        print("  cpp  rc=" + str(ours[0]) + " out=" + preview(ours[1], 120)
              + " err=" + preview(ours[2], 160), flush=True)
        print("  java rc=" + str(theirs[0]) + " out=" + preview(theirs[1], 120)
              + " err=" + preview(theirs[2], 160), flush=True)
    print("compared " + str(compared) + ", mismatches " + str(len(mismatches)), flush=True)
    return 1 if mismatches else 0


if __name__ == "__main__":
    sys.exit(main())
