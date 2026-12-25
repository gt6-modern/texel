#!/usr/bin/env python3
"""Cross-check every public release version and capability surface.

每个"发布面"都在 ``SURFACES`` 里登记一次:路径 + 取值正则 + 人读名字。新增一个要跟
``VERSION`` 同步的值时,必须同时加进这张表,否则它就是一个**不在门禁里**的版本面 ——
``texel_compiler.__version__`` 曾经就是这样漏掉的(审查 #22)。

``PYPI_PAGES`` / ``MAVEN_PAGES`` 守的是另一种发布面:注册表上**给人看的那段正文**。同一份
0.1.0 曾经在三个地方落成三种东西 —— PyPI 的 importer 页 3,185 字符、PyPI 的 compiler 页
只有子目录 README 1,164 字符且链着 ``../../README.md``、Maven Central 只有 38 / 42 个字符的
POM description。版本号全对、资产全齐,三页却像三个项目:没有任何门禁读过这些正文。这里把
"正文必须存在、必须够长、必须有约定章节、不许有相对链接"钉住,并把 Maven 侧的 POM 正文一起查。

链接检查的**支持范围是明确的子集**,不是 CommonMark 全集:标准库没有 Markdown 解析器,
而本仓库不为门禁引入第三方依赖(契约 7 的零依赖姿态)。已支持:行内 ``[x](url)`` /
``[x](<url>)`` / ``[x](url "title")``、引用式定义(可套引用与列表、目标可换行)、
``href``/``src`` 属性(引号可省)、绝对 autolink;围栏与行内代码不计。**认不出的写法一律
报错而不是放行** —— 正则门禁真正的风险是静默漏检,不是误报,所以 ``unparsed_link_count``
把"没解析掉的 ``](``"变成硬失败。对仓库内链接做的是**存在性校验**(分支名 + 工作树里的
路径),不探测外部 URL 的实时可达性。
"""
import argparse
import json
import os
import re
import sys
import xml.etree.ElementTree as ElementTree
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def must(pattern, path):
    text = path.read_text(encoding="utf-8")
    match = re.search(pattern, text, re.MULTILINE)
    if not match:
        raise AssertionError("missing release metadata in " + str(path))
    return match.group(1)


#: (人读名字, 相对路径, 取值正则)。顺序按"最该先改的"排,报错时容易定位。
SURFACES = (
    ("importer pyproject", "pyproject.toml", r'^version = "([^"]+)"$'),
    ("compiler pyproject", "compiler/python/pyproject.toml", r'^version = "([^"]+)"$'),
    ("python package __version__", "compiler/python/texel_compiler/__init__.py",
     r'^__version__ = "([^"]+)"$'),
    ("python capability", "compiler/python/texel_compiler/capabilities.py",
     r'^COMPILER_VERSION = "([^"]+)"$'),
    ("java capability", "compiler/java/cli/src/main/java/io/github/texel/cli/Capabilities.java",
     r'compiler_version\\": \\"([^\\]+)\\"'),
    ("cpp cmake project", "compiler/cpp/CMakeLists.txt",
     r'^project\(texel_cpp VERSION ([0-9.]+) LANGUAGES CXX C\)$'),
    ("cpp capability", "compiler/cpp/src/cli/capabilities.cpp",
     r'compiler_version\\": \\"([^\\]+)\\"'),
    ("cpp abi version", "compiler/cpp/include/texel.h",
     r'^#define TEXEL_VERSION_STRING "([^"]+)"$'),
)


def observe(root):
    """读出所有发布面的版本值;``capability fixture`` 按 JSON 读,其余按正则。"""
    root = Path(root)
    version = (root / "VERSION").read_text(encoding="ascii").strip()
    if not re.match(r"^0\.[0-9]+\.[0-9]+$", version):
        raise AssertionError("VERSION must be a pre-1.0 semantic version")
    observed = {}
    for name, relative, pattern in SURFACES:
        observed[name] = must(pattern, root / relative)
    fixture = json.loads((root / "spec/conformance/capabilities/pxl-v1.json")
                         .read_text(encoding="utf-8"))
    observed["capability fixture"] = fixture["compiler_version"]
    return version, observed


#: (人读名字, pyproject 相对路径, 必备二级标题, 正文字符下限)。
#:
#: PyPI 把 `readme` 指向的文件原样当 long_description 渲染 —— 注册表上那一页是**哪个文件**
#: 由 pyproject 说了算,所以这里登记 pyproject、路径现解析:写死路径的话,`readme` 一改,
#: 门禁就转去查一个没人发布的文件,而真正上网的那页无人过问。字符下限不是审美:它挡的是
#: "这一页又退化回子目录说明"—— `texel-compiler` 那页曾经是 1,164 字符的 `README.md`,
#: 而 importer 页是 3,185。
PYPI_PAGES = (
    ("importer page", "pyproject.toml",
     ("Components", "Five-minute workflow", "Registries", "Guarantees", "Community and security"),
     2500),
    ("python compiler page", "compiler/python/pyproject.toml",
     ("Components", "Install and use", "Registries", "Guarantees", "Community and security"),
     2500),
)

#: Maven 侧没有 `readme` 字段可依:Central 只渲染 POM,模块 README 是给人看的长文,路径直接登记。
MAVEN_PAGES = (
    ("java module page", "compiler/java/README.md",
     ("Modules and artifacts", "Build", "Registries", "Guarantees", "Community and security"),
     2500),
)

#: Maven Central **不渲染 README**:artifact 页只显示 POM 的 name、description、url、
#: licenses、developers 与 scm。所以这两段写在 Gradle 里,是 Maven 侧唯一可查的正文。
JAVA_BUILD = "compiler/java/build.gradle"
JAVA_SETTINGS = "compiler/java/settings.gradle"
POM_DESCRIPTION_MIN_CHARS = 120

#: PyPI 原样渲染 Markdown、不重写相对路径:页面挂在 `/project/<name>/` 下,
#: `../../README.md` 会被解析成 pypi.org 上的 404。发布页正文里只许绝对链接。
#:
#: 三种合法写法都要认:`[x](url)`、`[x](<url>)`、`[x](url "title")`。只认第一种会让
#: `[x](../../README.md "repo")` 静默放行——那恰恰是这道门禁存在的理由,漏在它身上最荒唐。
PAGE_LINK = re.compile(r"\]\(\s*<?([^)\s>]+)>?(?:\s+(?:\"[^\"]*\"|'[^']*'))?\s*\)")
#: 引用式定义是第二条路。CommonMark 允许它前面套 `>` 引用、`-`/`*`/`+` 列表,目标也可以
#: 写到下一行,所以先按行首前缀解析、再把"换行后的目标"接回来。
PAGE_LINK_DEFINITION = re.compile(
    r"(?m)^[ \t]*(?:>[ \t]*)*(?:[-*+][ \t]+)?\[([^\]\n]+)\]:[ \t]*(.*)$")
PAGE_DEFINITION_CONTINUATION = re.compile(r"(?m)\]:[ \t]*\n[ \t]+")
#: HTML 写法与 autolink 也是真链接:`<a href>`、`<img src>`、`<https://…>`。属性可以不写引号。
PAGE_HTML_ATTR = re.compile(
    r"""(?i)\b(?:href|src)[ \t]*=[ \t]*(?:"([^"]+)"|'([^']+)'|([^\s>"']+))""")
PAGE_AUTOLINK = re.compile(r"<((?:https?|mailto):[^>\s]+)>")
#: 围栏代码块与行内代码里的内容不是链接:示例里出现 Markdown 片段不该让门禁变红。
#: 两个都按 CommonMark 的**长度规则**来,不能用 `\1` 或 `(`+)…`+` 图省事:
#: * 结束围栏必须同字符、且长度**不小于**开始围栏,所以 `~~~` 开、`~~~~` 关是合法结束。
#:   把"必须等长"写死,匹配会越过这个结束点,把后面的真实链接一起吞掉——静默放行。
#: * 代码 span 的反引号串必须**整段等长**:`` ` [r](…) `` `` 首尾是 1 个和 2 个反引号,
#:   它不是代码,里面的相对链接必须照样被扫到。
PAGE_FENCE_OPEN = re.compile(r"^ {0,3}(`{3,}|~{3,})")
PAGE_INLINE_CODE = re.compile(r"(`+)(?!`)[^`\n]*?(?<!`)\1(?!`)")
#: 行内链接的起始标记。**这道门禁只支持常见写法**,所以每出现一个 `](` 都必须被
#: `PAGE_LINK` 解析掉;解析不掉的宁可报错,也不要静默放行——静默放行正是这些洞的来源。
PAGE_INLINE_LINK_START = re.compile(r"\]\(")
#: ATX 标题允许 `##\tTitle`、也允许收尾 `##`;标题里还可能带行内代码/强调标记。
PAGE_HEADING = re.compile(r"(?m)^[ \t]{0,3}##[ \t]+(.+?)[ \t]*#*[ \t]*$")
LINK_SKIP = ("http://", "https://", "mailto:", "#")

#: 仓库内绝对链接:指向哪个分支、指向的路径在不在,两件事都得管。相对链接全改绝对之后,
#: 「链接 404」这个原始故障只是换了个形式——重命名一个文档、换一个默认分支,一批 URL 一起烂,
#: 而只查「是否以 https:// 开头」的门禁一条都不会红。
REPO_URL = "https://github.com/gt6-modern/texel/"
PAGE_BRANCH = "master"
REPO_LINK = re.compile(
    r"^https://github\.com/gt6-modern/texel/(?:blob|tree)/([^/]+)/(.+?)(?:[?#].*)?$")


def strip_fences(text):
    """剥掉围栏代码块:结束围栏须同字符、长度不小于开始围栏,且其后没有别的内容。"""
    kept = []
    opening = None
    for line in text.split("\n"):
        match = PAGE_FENCE_OPEN.match(line)
        if opening is None:
            if match is not None:
                opening = (match.group(1)[0], len(match.group(1)))
                kept.append("")
                continue
            kept.append(line)
            continue
        if (match is not None and match.group(1)[0] == opening[0]
                and len(match.group(1)) >= opening[1]
                and not line.strip()[len(match.group(1)):].strip()):
            opening = None
        kept.append("")
    return "\n".join(kept)


def scannable_text(text):
    """剥掉围栏代码与行内代码:留在里面的 Markdown 是示例,不是这条页面的链接。"""
    return PAGE_INLINE_CODE.sub("", strip_fences(text))


def link_targets(text):
    """页面里所有链接目标:行内、引用式、HTML 属性、autolink。

    支持范围是**常见写法**,不是 CommonMark 全集(标准库没有 Markdown 解析器,而本仓库
    不为门禁引入第三方依赖):`[x](url)`、`[x](<url>)`、`[x](url "title")`、引用式定义
    (可套引用/列表、目标可换行)、`href`/`src` 属性(引号可省)、绝对 autolink。认不出的
    行内链接由 `unparsed_link_count` 报错兜底。
    """
    scannable = scannable_text(text)
    joined = PAGE_DEFINITION_CONTINUATION.sub("]: ", scannable)
    targets = list(PAGE_LINK.findall(scannable))
    for _label, rest in PAGE_LINK_DEFINITION.findall(joined):
        target = rest.split()[0] if rest.split() else ""
        if target:
            targets.append(target)
    for quoted, single, bare in PAGE_HTML_ATTR.findall(scannable):
        targets.append(quoted or single or bare)
    targets.extend(PAGE_AUTOLINK.findall(scannable))
    return [target[1:-1] if target.startswith("<") and target.endswith(">") else target
            for target in targets]


def unparsed_link_count(text):
    """有多少个 `](` 没被解析成链接目标 —— 也就是"我们认不出的写法"。

    正则门禁的真正风险不是误报,是**静默漏检**。这里把它变成硬失败:不支持就说话,
    而不是当作没有链接。
    """
    scannable = scannable_text(text)
    return len(PAGE_INLINE_LINK_START.findall(scannable)) - len(PAGE_LINK.findall(scannable))


def heading_titles(text):
    """二级标题的纯文本:去掉收尾 `#`、行内代码与强调标记。"""
    return [re.sub(r"[`*_]", "", title).strip()
            for title in PAGE_HEADING.findall(scannable_text(text))]


def repo_path_exists(root, rest):
    """`rest` 是否指向工作树里真实存在的一段路径。

    必须**逐段精确比较大小写**并拒绝 `..` 与反斜杠:仓库的门禁在 Windows 上跑,而
    `Path.exists()` 对 `readme.md` / `docs\\README.md` 一样返回真,这两者在 GitHub 上都是 404。
    """
    if not rest or rest.startswith("/") or "\\" in rest:
        return False
    current = Path(root).resolve()
    parts = [part for part in rest.split("/") if part not in ("", ".")]
    if not parts or any(part == ".." for part in parts):
        return False
    for part in parts:
        if not current.is_dir():
            return False
        try:
            names = os.listdir(str(current))
        except OSError:
            return False
        if part not in names:
            return False
        current = current / part
    return True



def project_table(text):
    """只取 `[project]` 表的内容。

    PEP 621 的发布正文来自 `[project].readme`;`[tool.*]` 里同名的 `readme` 与发布无关。
    整文件搜索会让后者抢先命中,于是门禁去查一个没人发布的文件。
    """
    block = []
    inside = False
    for line in text.split("\n"):
        header = re.match(r"^[ \t]*\[([^\]]+)\][ \t]*$", line)
        if header is not None:
            inside = header.group(1).strip() == "project"
            continue
        if inside:
            block.append(line)
    return "\n".join(block)


def resolve_readme(root, project):
    """`pyproject` 的 `readme` 指向哪个文件,注册表上那一页就是哪个文件。

    PEP 621 允许两种写法:`readme = "README.md"` 与
    `readme = {file = "README.md", content-type = "text/markdown"}`,两种都要认;
    TOML 的 basic string 与 literal string(`'README.md'`)也都是合法写法。
    解析出来的目标还必须落在**本项目目录内**:绝对路径或 `..` 逃逸出去的文件不是这个包会
    发布的那一页,放行等于让门禁去查一个没人上网的文件。
    """
    path = Path(root) / project
    if not path.is_file():
        raise AssertionError("%s is missing, so its registry page is undefined" % project)
    text = project_table(path.read_text(encoding="utf-8"))
    if not text.strip():
        raise AssertionError("%s has no [project] table, so its registry page is undefined"
                             % project)
    declared = None
    table = re.search(r"(?m)^readme = \{(.*)\}$", text)
    if table is not None:
        # 内联表里的字段顺序是自由的:`{content-type = "…", file = "README.md"}` 一样合法。
        field = re.search(r"""\bfile[ \t]*=[ \t]*["']([^"']+)["']""", table.group(1))
        if field is not None:
            declared = field.group(1)
    else:
        string = re.search(r"""(?m)^readme = ["']([^"']+)["']$""", text)
        if string is not None:
            declared = string.group(1)
    if declared is None:
        raise AssertionError("%s has no `readme` the gate can parse (string or file form), "
                             "so its registry page is undefined" % project)
    project_dir = path.parent.resolve()
    target = (project_dir / declared).resolve()
    if project_dir != target and project_dir not in target.parents:
        raise AssertionError("%s declares readme %r, which escapes %s"
                             % (project, declared, project))
    if not target.is_file():
        raise AssertionError("%s declares readme %r, which does not exist"
                             % (project, declared))
    return target


def check_page(root, name, path, sections, minimum):
    """一个发布页正文:存在、够长、章节齐全、无相对链接、仓库内绝对链接真的指得到东西。"""
    root = Path(root)
    path = Path(path)
    if not path.is_file():
        raise AssertionError("%s is missing: %s" % (name, path.as_posix()))
    text = path.read_text(encoding="utf-8")
    if len(text) < minimum:
        raise AssertionError("%s is %d characters, below the %d-character floor: %s"
                             % (name, len(text), minimum, path.as_posix()))
    targets = link_targets(text)
    unparsed = unparsed_link_count(text)
    if unparsed:
        raise AssertionError(
            "%s has %d inline link(s) the gate cannot parse; rewrite them as "
            "`[label](target)` or teach tools/check_release_metadata.py the shape (%s)"
            % (name, unparsed, path.as_posix()))
    broken = [target for target in targets if not target.startswith(LINK_SKIP)]
    if broken:
        raise AssertionError("%s has relative links that resolve nowhere on a registry: %r (%s)"
                             % (name, broken, path.as_posix()))
    wrong_branch = []
    missing_paths = []
    for target in targets:
        if not target.startswith(REPO_URL):
            continue
        match = REPO_LINK.match(target)
        if match is None:
            continue
        branch, rest = match.group(1), match.group(2).rstrip("/")
        if branch != PAGE_BRANCH:
            wrong_branch.append(target)
        elif not repo_path_exists(root, rest):
            missing_paths.append(rest)
    if wrong_branch:
        raise AssertionError("%s links to a branch other than %r: %r (%s)"
                             % (name, PAGE_BRANCH, wrong_branch[:3], path.as_posix()))
    if missing_paths:
        raise AssertionError("%s links to repository paths that do not exist: %r (%s)"
                             % (name, missing_paths[:5], path.as_posix()))
    headings = heading_titles(text)
    missing = [section for section in sections if section not in headings]
    if missing:
        raise AssertionError("%s is missing sections %r (%s)" % (name, missing, path.as_posix()))


#: `include 'x'`、`include("x")`、`include 'a', 'b'` 都是合法 Groovy。只认第一种的话,
#: 有人把写法统一一下,模块就从"要检查的集合"里**静默消失**——而那正是这道门禁要防的
#: "Central 上出现空 name"。所以这里只认行首的 `include`,名字再从整行里抠;抠不出名字
#: 的行一律报错,不做静默跳过。
GRADLE_INCLUDE = re.compile(r"(?m)^[ \t]*include\b[ \t]*(.*)$")
GROOVY_BLOCK_COMMENT = re.compile(r"(?s)/\*.*?\*/")
GROOVY_LINE_COMMENT = re.compile(r"(?m)//.*$")


def strip_groovy_comments(text):
    """注释掉的条目不算"写了"——`// 'core': 'Texel Core'` 曾经能满足判据。"""
    return GROOVY_LINE_COMMENT.sub("", GROOVY_BLOCK_COMMENT.sub("", text))


def gradle_modules(settings):
    """`settings.gradle` 里声明的子项目名。

    一次列多个、以及换行写(`include('core',` 换行 `'cli')`)都是合法 Groovy。只读首行会让
    后面列出的模块**静默消失**——那正是这道门禁要防的"Central 上出现空 name",所以括号
    没配平就继续吃下一行,行的正文里一个名字都抠不出来就直接失败。
    """
    lines = settings.splitlines()
    modules = []
    unparsed = []
    index = 0
    while index < len(lines):
        match = GRADLE_INCLUDE.match(lines[index])
        if match is None:
            index += 1
            continue
        statement = match.group(1)
        depth = statement.count("(") - statement.count(")")
        while depth > 0 and index + 1 < len(lines):
            index += 1
            statement += " " + lines[index]
            depth += lines[index].count("(") - lines[index].count(")")
        names = re.findall(r"""['"]([^'"]+)['"]""", statement)
        if names:
            modules.extend(names)
        else:
            unparsed.append(lines[index].strip())
        index += 1
    if unparsed:
        raise AssertionError("cannot parse these include lines: %r" % (unparsed[:3],))
    return modules


def check_pom_surfaces(root):
    """每个 Gradle 子项目都要有自己的 POM name 与够长的 POM description。

    返回 `module -> (name, description)` 供生成物校验复用。
    """
    root = Path(root)
    settings = strip_groovy_comments((root / JAVA_SETTINGS).read_text(encoding="utf-8"))
    modules = gradle_modules(settings)
    if not modules:
        raise AssertionError("no Gradle subproject declared in " + JAVA_SETTINGS)
    build = strip_groovy_comments((root / JAVA_BUILD).read_text(encoding="utf-8"))
    expected = {}
    for module in modules:
        quoted = re.escape(module)
        name = re.search(r"'" + quoted + r"': '([^']+)'", build)
        if name is None:
            raise AssertionError("ext.pomNames has no entry for module %r (%s)"
                                 % (module, JAVA_BUILD))
        entry = re.search(r"'" + quoted + r"': \[(.*?)\]\.join\(' '\)", build, re.S)
        if entry is None:
            raise AssertionError("ext.pomDescriptions has no joined entry for module %r (%s)"
                                 % (module, JAVA_BUILD))
        description = " ".join(re.findall(r"'([^']*)'", entry.group(1)))
        if len(description) < POM_DESCRIPTION_MIN_CHARS:
            raise AssertionError(
                "POM description for %r is %d characters, below the %d-character floor: %r"
                % (module, len(description), POM_DESCRIPTION_MIN_CHARS, description))
        expected[module] = (name.group(1), description)
    return expected


def pom_text(path, tag):
    """从生成的 POM 里取 `tag` 的纯文本(命名空间无关、实体已解码、空白已归一)。"""
    try:
        root_el = ElementTree.parse(str(path)).getroot()
    except ElementTree.ParseError as exc:
        raise AssertionError("cannot parse %s: %s" % (Path(path).as_posix(), exc))
    for element in root_el.iter():
        if element.tag.split("}")[-1] == tag:
            return " ".join((element.text or "").split())
    return None


def check_generated_poms(root, expected, require=False):
    """真正要上网的是 `generatePomFileFor…Publication` 产出那份 XML,不是 build.gradle 的文本。

    静态正则查得到「表里写没写」,查不到「Gradle 求值后还剩什么」:key 拼错、`.get()`
    返回 null、模板写法变了,都能让 Central 上出现一个空 name 的页面而门禁全绿。

    只在 `require=True` 时比对(CI 的 Java 作业先跑生成任务):工作树里的 `build/` 是陈旧
    产物,拿它判"仓库是否合格"会让一份旧目录决定测试红绿。比对用 XML 解析而不是正则,
    否则 `PNG & PXL` 这种描述永远比不上 Gradle 输出的 `&amp;`。
    """
    if not require:
        return 0
    root = Path(root)
    checked = 0
    for module, (name, description) in expected.items():
        candidate = (root / "compiler" / "java" / module / "build" / "publications" /
                     "mavenJava" / "pom-default.xml")
        if not candidate.is_file():
            raise AssertionError(
                "no generated POM for module %r; run "
                "`./gradlew :%s:generatePomFileForMavenJavaPublication` first (%s)"
                % (module, module, candidate.as_posix()))
        got_name = pom_text(candidate, "name")
        if got_name != " ".join(name.split()):
            raise AssertionError(
                "generated POM name for %r is %r, expected %r (%s)"
                % (module, got_name, name, candidate.as_posix()))
        got_description = pom_text(candidate, "description")
        if got_description != " ".join(description.split()):
            raise AssertionError(
                "generated POM description for %r is %r, expected %r (%s)"
                % (module, got_description, description, candidate.as_posix()))
        checked += 1
    return checked


def check(root, require_generated_poms=False):
    """返回版本号;任何发布面不一致就 AssertionError。"""
    root = Path(root)
    version, observed = observe(root)
    wrong = dict((name, value) for name, value in observed.items() if value != version)
    if wrong:
        raise AssertionError("release versions differ from %s: %r" % (version, wrong))
    changelog = (root / "CHANGELOG.md").read_text(encoding="utf-8")
    if ("## [" + version + "]") not in changelog:
        raise AssertionError("CHANGELOG has no release section for " + version)
    for name, project, sections, minimum in PYPI_PAGES:
        check_page(root, name, resolve_readme(root, project), sections, minimum)
    for name, relative, sections, minimum in MAVEN_PAGES:
        check_page(root, name, root / relative, sections, minimum)
    expected_poms = check_pom_surfaces(root)
    check_generated_poms(root, expected_poms, require=require_generated_poms)
    return version


def main(argv=None):
    parser = argparse.ArgumentParser(description="发布版本面与发布页正文的一致性门禁")
    parser.add_argument(
        "--require-generated-poms", action="store_true",
        help="要求 Gradle 已生成 pom-default.xml 并与 build.gradle 的 name/description 一致")
    args = parser.parse_args(argv)
    print("RELEASE_METADATA_OK version=" + check(ROOT, args.require_generated_poms))
    return 0


if __name__ == "__main__":
    sys.exit(main())
