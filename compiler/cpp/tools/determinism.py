#!/usr/bin/env python3
"""Determinism gate: compile every corpus target twice and compare what came out.

The conformance gate compares **pixel digests**, and Core §6 lets an implementation pick its own
PNG bytes, so a matching digest does not mean "the same input twice produced the same file".
Contract 2 requires exactly that, so this gate compares output bytes, stdout, stderr and exit code
across two runs. The second run also carries a deliberately hostile environment
(LC_ALL/LANG/TZ): a locale-sensitive formatter or a clock read shows up here and nowhere else.

Bindings matter: a case with bindings.json is only exercising its intended target when the
bindings are passed, so every target is run with its own bindings (same source as conformance.py).

Usage (from the repository root, after building):

    python compiler/cpp/tools/determinism.py
    python compiler/cpp/tools/determinism.py --binary X --conformance-dir Y --jobs 12
"""
import argparse
import concurrent.futures
import hashlib
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import conformance as corpus  # noqa: E402  (sibling module, loaded by path on purpose)

HOSTILE_ENV = {
    "LC_ALL": "tr_TR.UTF-8",
    "LANG": "tr_TR.UTF-8",
    "LC_NUMERIC": "de_DE.UTF-8",
    "TZ": "Pacific/Kiritimati",
    "SOURCE_DATE_EPOCH": "1",
}


def run(binary, args, cwd, extra_env=None):
    env = dict(os.environ)
    if extra_env:
        env.update(extra_env)
    # 不解码：text=True 会把 CRLF 折成 LF，errors="replace" 还会把不同的无效字节并成
    # 同一个 U+FFFD——两种都会让「两次运行其实不同」变成「看起来相同」。
    completed = subprocess.run([binary] + args, capture_output=True, cwd=str(cwd), env=env)
    return completed.returncode, completed.stdout, completed.stderr


def manifest_path_of(argv):
    """从命令行里取出 --deps 的目标路径；没有 --deps 时返回 None。"""
    for index, value in enumerate(argv):
        if value == "--deps" and index + 1 < len(argv):
            return Path(argv[index + 1])
    return None


def observe(binary, case_dir, argv, out_path, extra_env):
    if out_path.exists():
        out_path.unlink()
    # 依赖清单也要在每次运行前清掉：否则第二次运行看到的是上一次留下的文件，
    # "清单有没有被写出来"这一差别就被抹平了。
    deps_path = manifest_path_of(argv)
    if deps_path is not None and deps_path.exists():
        deps_path.unlink()
    code, out, err = run(binary, argv, case_dir, extra_env)
    produced = hashlib.sha256(out_path.read_bytes()).hexdigest() if out_path.exists() else ""
    # 清单的存在性与内容摘要同样属于观察结果：只比 PNG 会漏掉"两次清单不一样"。
    manifest = ""
    if deps_path is not None:
        manifest = (hashlib.sha256(deps_path.read_bytes()).hexdigest()
                    if deps_path.exists() else "<missing>")
    return code, out, err, produced, manifest


def check_case(binary, suite, case_dir, mode, tmpdir):
    if mode == "batch":
        # A batch parent is metadata only (conformance validates its manifest); it is never
        # a compile target even when a stray entry.pxl sits beside manifest.tsv.
        return 0, True, []
    if mode == "missing" or not Path(case_dir).is_dir():
        return (0, False, [(suite + "/" + Path(case_dir).name,
                            "indexed case directory not found", "")])
    # 工作目录必须绝对化：子进程以 cwd=case_dir 启动，相对路径会被解释成用例目录下的同名路径，
    # 而父进程却在运行器目录里找产物——两次都「没有产物」会被当成确定性通过。
    tmpdir = Path(tmpdir).resolve()
    case_dir = Path(case_dir).resolve()
    document = corpus.document_of(case_dir)
    if document is None:
        return 0, True, []
    deps = case_dir / "expected.dependencies.tsv"
    failures = []
    compared = 0
    try:
        targets = corpus.targets_of(case_dir)
    except (OSError, ValueError) as error:
        # 损坏的 bindings.json / form=bindings 缺 target 是语料失败，不是门禁崩溃：
        # 不抓就会在整个线程池里抛出，连一行判定都不打印。
        return 0, False, [(suite + "/" + case_dir.name,
                            "invalid bindings: " + str(error), "")]
    for target, values in targets:
        label = suite + "/" + case_dir.name
        if target is not None:
            label += "#" + target
        try:
            bound = corpus.bind_args(values)
        except (OSError, ValueError) as error:
            # 一个 target 的坏绑定值（含 NUL）只作废这个 target：此前比过的 result 必须保留，
            # 后面的 target 仍要跑，不能整例立刻 return 把两者一起丢掉。
            failures.append((label, "invalid bindings: " + str(error), ""))
            continue
        stamp = corpus.worker_stem(suite, case_dir, target)
        argv = ["compile", document, "--asset-root", str(case_dir),
                "-o", str(Path(tmpdir) / (stamp + ".png"))] + bound
        if deps.exists():
            argv += ["--deps", str(Path(tmpdir) / (stamp + ".deps.tsv"))]
        first = observe(binary, case_dir, argv, Path(tmpdir) / (stamp + ".png"), None)
        second = observe(binary, case_dir, argv, Path(tmpdir) / (stamp + ".png"), HOSTILE_ENV)
        compared += 1
        # 成功编译却没有预期产物是门禁自己在撒谎：两次都「没有产物」会得到相同观察值，
        # 只比 first != second 会把它当成确定性通过。
        missing_output = ((first[0] == 0 and first[3] == "")
                          or (second[0] == 0 and second[3] == ""))
        missing_manifest = deps.exists() and (
            (first[0] == 0 and first[4] == "<missing>")
            or (second[0] == 0 and second[4] == "<missing>"))
        if first != second:
            failures.append((label, first, second))
        elif first[0] not in (0, 2, 3) or second[0] not in (0, 2, 3):
            # Repeated infrastructure failure is not determinism: exit 4 is host I/O
            # (CLI001/CLI003), anything outside 0/2/3 is a crash. Identical failures
            # must still fail the gate instead of counting as a stable target.
            failures.append((label + " (infrastructure failure exit " + str(first[0])
                             + "/" + str(second[0]) + ")", first, second))
        elif missing_output:
            failures.append((label + " (exit 0 without output)", first, second))
        elif missing_manifest:
            failures.append((label + " (exit 0 without manifest)", first, second))
    return compared, False, failures


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default=str(corpus.default_binary_path()))
    parser.add_argument("--suite", action="append", choices=["base", "v1"], default=None)
    parser.add_argument("--jobs", type=int, default=8)
    parser.add_argument("--conformance-dir", default=None)
    parser.add_argument("--only", default=None)
    parser.add_argument("--work-dir", default=None)
    args = parser.parse_args()
    if args.conformance_dir:
        corpus.CONF = Path(args.conformance_dir).resolve()
    # 用例以 cwd=case_dir 启动，相对二进制路径会解析到用例目录里（同 conformance.py）。
    args.binary = str(Path(args.binary).resolve())

    # --only 与 conformance.py 同一条判据：命中用例目录名，或命中套件 cases 目录之下的任一祖先。
    # 批用例的成员目录名不含父批名（real-chain-overlay-dedupe/members/copper-chain-overlay），
    # 只看目录名会选中批父目录（没有文档）而漏掉全部可运行成员，最后以 0 个目标退出。
    suites = args.suite or ["base", "v1"]
    selected = [(suite, case_dir, mode) for suite, case_dir, mode in corpus.cases(suites)
                if args.only is None or corpus._matches_only(suite, case_dir, args.only)]
    tmpdir = Path(args.work_dir or (Path(args.binary).resolve().parent / "texel-determinism-work")).resolve()
    tmpdir.mkdir(parents=True, exist_ok=True)

    def one(item):
        return check_case(args.binary, item[0], item[1], item[2], tmpdir)

    targets = 0
    skipped = 0
    failures = []
    for suite in suites:
        # Suite-level index problems are reported even when no target is selected: an
        # invalid index must not pass because its cases are missing or --only filtered them.
        label = "v1/CASES.tsv" if suite == "v1" else "CASES.tsv"
        for problem in corpus.index_global_problems(suite):
            failures.append((label, problem, ""))
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        for compared, was_skipped, local in pool.map(one, selected):
            skipped += was_skipped
            targets += compared
            failures.extend(local)

    print("targets " + str(targets) + ", skipped " + str(skipped) +
          ", nondeterministic " + str(len(failures)), flush=True)
    for label, first, second in failures[:5]:
        print("  " + label, flush=True)
        print("    run1 " + repr(first), flush=True)
        print("    run2 " + repr(second), flush=True)
    if targets == 0:
        print("determinism: no targets compared", file=sys.stderr)
        return 1
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
