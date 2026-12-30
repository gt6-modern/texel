package io.github.texel.core;

import java.nio.charset.Charset;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Current compiler unit tests（无第三方框架）：逻辑路径、resolver、asset stamp、依赖图、循环、预算、清单。
 *
 * <p>These tests cover resolver, dependency, parameter, and session-budget behavior.
 */
public final class CompilerTestMain {

    private static final Charset UTF8 = Charset.forName("UTF-8");
    private static int executed;
    private static final java.util.List<String> FAILURES = new java.util.ArrayList<String>();

    /**
     * 平台不支持的用例必须**显式记为 SKIPPED**，不能 return。
     *
     * <p>此前两条 symlink 用例在 Windows 上建链接失败就 return，runner 把它当成 PASS——
     * 于是 V1UNITS 这个数字高估了覆盖率（发布态复核 GATE-1）。
     */
    private static final java.util.List<String> SKIPPED = new java.util.ArrayList<String>();

    private static final class Skip extends RuntimeException {
        Skip(String why) {
            super(why);
        }
    }

    private static void skipped(String why) {
        throw new Skip(why);
    }

    private CompilerTestMain() {
    }

    public static void main(String[] args) {
        logicalPath();
        resolver();
        deepAmbiguousResolver();
        assetStamp();
        manifestAndCycle();
        versionGateAndGaps();
        params();
        jsonStrings();
        versionDispatch();
        budgets();
        forwarding();
        cacheCycle();
        cacheDepth();
        try {
            symlinkResolver();
        } catch (Exception failure) {
            throw new RuntimeException(failure);
        }
        twoPhaseBudgets();
        nestedRelativePaths();
        roundFour();
        mirrorRasterWork();
        report();
    }

    // ------------------------------------------------------------ 逻辑路径（§7）

    private static void logicalPath() {
        expectOk("a.pxl", "a.pxl");
        expectOk("parts/blade.pxl", "parts/blade.pxl");
        expectOk("parts/../legacy/x.png", "legacy/x.png");
        expectCode(Codes.PXL008, "Parts/Blade.pxl", "大写必须非法");
        expectCode(Codes.PXL008, "parts\\blade.pxl", "反斜杠必须非法");
        expectCode(Codes.PXL008, "/abs/x.png", "绝对路径必须非法");
        expectCode(Codes.PXL008, "a//b.png", "空段必须非法");
        expectCode(Codes.PXL008, "a/b.png/", "尾随斜杠必须非法");
        expectCode(Codes.PXL008, "a/./b.png", ". 段必须非法");
        expectCode(Codes.PXL008, "../x.png", "弹出根必须非法");
        expectCode(Codes.PXL008, "", "空路径必须非法");
        run("logical.resolve", new Body() {
            public void run() throws Exception {
                equal("parts/blade.pxl", LogicalPath.resolve("entry.pxl", "parts/blade.pxl"),
                        "相对解析");
                equal("legacy/x.png", LogicalPath.resolve("parts/a.pxl", "../legacy/x.png"),
                        "相对解析 + ..");
            }
        });
    }

    // ------------------------------------------------------------ resolver（§8）

    private static void resolver() {
        run("resolver.statuses", new Body() {
            public void run() throws Exception {
                MemoryAssetResolver mem = MemoryAssetResolver.builder()
                        .file("a.pxl", "x".getBytes(UTF8))
                        .spelling("b.pxl", "B.pxl")
                        .build();
                equal(AssetResolver.Status.OK, mem.resolve("a.pxl").status(), "命中");
                equal(AssetResolver.Status.MISSING, mem.resolve("zzz.pxl").status(), "缺失");
                equal(AssetResolver.Status.CASE_MISMATCH, mem.resolve("b.pxl").status(),
                        "显式声明的拼写不匹配");
                equal(AssetResolver.Status.CASE_MISMATCH, mem.resolve("A.pxl").status(),
                        "折叠后才相等的键也算拼写不匹配");
                equal(AssetResolver.Status.MISSING, mem.resolve("Parts/missing.pxl").status(),
                        "折叠目录+不存在末段 → 整条路径不存在，MISSING");
                MemoryAssetResolver asciiOnly = MemoryAssetResolver.of(
                        java.util.Collections.singletonMap("\u212a.pxl", "x".getBytes(UTF8)));
                equal(AssetResolver.Status.MISSING, asciiOnly.resolve("k.pxl").status(),
                        "ASCII-only 折叠：磁盘上的 U+212A KELVIN SIGN 与 k 不构成折叠相等");
            }
        });
        run("v1.resolver-file-case-scope", new Body() {
            public void run() throws Exception {
                java.nio.file.Path root = java.nio.file.Files.createTempDirectory("resolver-case");
                java.nio.file.Path parts = root.resolve("parts");
                java.nio.file.Files.createDirectory(parts);
                java.nio.file.Files.write(parts.resolve("blade.pxl"), "x".getBytes(UTF8));
                FileAssetResolver resolver = FileAssetResolver.rootedAt(root);
                equal(AssetResolver.Status.OK, resolver.resolve("parts/blade.pxl").status(),
                        "精确拼写 OK");
                equal(AssetResolver.Status.CASE_MISMATCH, resolver.resolve("Parts/blade.pxl").status(),
                        "整条路径折叠后与现有文件相等 → CASE_MISMATCH");
                equal(AssetResolver.Status.MISSING, resolver.resolve("Parts/missing.pxl").status(),
                        "折叠目录+不存在末段 → MISSING");
                java.nio.file.Files.write(root.resolve("\u212a.pxl"), "x".getBytes(UTF8));
                equal(AssetResolver.Status.MISSING, resolver.resolve("k.pxl").status(),
                        "ASCII-only 折叠：磁盘上 U+212A KELVIN SIGN 与 k 不折叠相等 → MISSING");
            }
        });
        run("v1.resolver-case-sibling-fallback", new Body() {
            public void run() throws Exception {
                // 与 C++ resolver 对齐：精确项（此处是空目录 parts/）走不通时，必须继续试
                // 其余仅大小写折叠命中的兄弟项（Parts/blade.pxl），整条路径折叠到常规文件
                // 应报 CASE_MISMATCH（PXL008），而不是被空目录遮蔽成 MISSING（PXL009）。
                java.nio.file.Path root = java.nio.file.Files.createTempDirectory("resolver-case-sibling");
                java.nio.file.Path lowerParts = root.resolve("parts");
                java.nio.file.Files.createDirectory(lowerParts);
                java.nio.file.Path upperParts = root.resolve("Parts");
                java.nio.file.Files.createDirectories(upperParts);
                java.nio.file.Files.write(upperParts.resolve("blade.pxl"), "x".getBytes(UTF8));
                java.nio.file.Path upperDeep = root.resolve("DEEP");
                java.nio.file.Files.createDirectories(upperDeep);
                java.nio.file.Path lowerDeep = root.resolve("deep").resolve("inner");
                java.nio.file.Files.createDirectories(lowerDeep);
                java.nio.file.Files.write(lowerDeep.resolve("blade.pxl"), "x".getBytes(UTF8));
                // 大小写不敏感的文件系统上 parts/ 与 Parts/ 是同一个目录（DEEP/ 与 deep/ 同理），
                // 这两个夹具无法成立，必须显式记为 SKIPPED。
                boolean collapsed;
                try {
                    collapsed = java.nio.file.Files.exists(lowerParts.resolve("blade.pxl"))
                            || java.nio.file.Files.isSameFile(lowerParts, upperParts)
                            || java.nio.file.Files.exists(upperDeep.resolve("inner").resolve("blade.pxl"));
                } catch (java.io.IOException collapse) {
                    collapsed = true;
                }
                if (collapsed) {
                    skipped("该文件系统大小写不敏感，无法区分 parts/ 与 Parts/");
                }
                FileAssetResolver resolver = FileAssetResolver.rootedAt(root);
                equal(AssetResolver.Status.CASE_MISMATCH, resolver.resolve("parts/blade.pxl").status(),
                        "空目录 parts/ 不得遮蔽折叠兄弟 Parts/blade.pxl → CASE_MISMATCH");
                equal(AssetResolver.Status.OK, resolver.resolve("Parts/blade.pxl").status(),
                        "精确分支 Parts/blade.pxl → OK");
                equal(AssetResolver.Status.MISSING, resolver.resolve("parts/absent.pxl").status(),
                        "两侧都没有 absent.pxl → MISSING");
                equal(AssetResolver.Status.CASE_MISMATCH,
                        resolver.resolve("DEEP/inner/blade.pxl").status(),
                        "中间段的精确空目录 DEEP/ 不得遮蔽折叠兄弟 deep/inner/blade.pxl");
            }
        });
        run("v1.resolver-windows-trailing-dot", new Body() {
            public void run() throws Exception {
                if (!System.getProperty("os.name", "").toLowerCase(java.util.Locale.ROOT)
                        .startsWith("windows")) {
                    skipped("末尾带点的文件名只在 Windows NTFS 上有意义");
                }
                java.nio.file.Path root = java.nio.file.Files.createTempDirectory("resolver-trailing-dot");
                java.util.List<java.io.File> created = new java.util.ArrayList<java.io.File>();
                try {
                    String prefix = "\\\\?\\" + root.toAbsolutePath().toString() + "\\";
                    String[] names = {"C.PXL.", "b.pxl.", "a.pxl", "a.pxl.", "plain.pxl"};
                    String[] contents = {"C-upper", "b-dotted", "a-plain", "a-dotted", "plain"};
                    for (int index = 0; index < names.length; index++) {
                        java.io.File target = new java.io.File(prefix + names[index]);
                        created.add(target);
                        java.io.FileOutputStream out = new java.io.FileOutputStream(target);
                        try {
                            out.write(contents[index].getBytes(UTF8));
                        } finally {
                            out.close();
                        }
                    }
                    String[] listed = new java.io.File(prefix.substring(0, prefix.length() - 1)).list();
                    java.util.List<String> entries = listed == null
                            ? java.util.Collections.<String>emptyList()
                            : java.util.Arrays.asList(listed);
                    if (!entries.contains("a.pxl") || !entries.contains("a.pxl.")
                            || !entries.contains("b.pxl.") || !entries.contains("C.PXL.")) {
                        skipped("该宿主无法创建末尾带点的文件");
                    }
                    FileAssetResolver resolver = FileAssetResolver.rootedAt(root);
                    equal(AssetResolver.Status.CASE_MISMATCH, resolver.resolve("c.pxl.").status(),
                            "只有 C.PXL. 时请求 c.pxl. → CASE_MISMATCH");
                    AssetResolver.Result dottedB = resolver.resolve("b.pxl.");
                    equal(AssetResolver.Status.OK, dottedB.status(),
                            "b.pxl. 精确命中");
                    equal("b-dotted", new String(dottedB.content(), UTF8), "b.pxl. 的字节");
                    AssetResolver.Result dottedA = resolver.resolve("a.pxl.");
                    equal(AssetResolver.Status.OK, dottedA.status(),
                            "a.pxl. 必须命中带点文件");
                    equal("a-dotted", new String(dottedA.content(), UTF8),
                            "a.pxl. 不得读到无点的 a.pxl");
                    AssetResolver.Result plainA = resolver.resolve("a.pxl");
                    equal(AssetResolver.Status.OK, plainA.status(), "a.pxl 命中无点文件");
                    equal("a-plain", new String(plainA.content(), UTF8), "a.pxl 的字节");
                    AssetResolver.Result plain = resolver.resolve("plain.pxl");
                    equal(AssetResolver.Status.OK, plain.status(), "普通文件名对照");
                    equal("plain", new String(plain.content(), UTF8), "plain.pxl 的字节");
                } finally {
                    for (java.io.File target : created) {
                        target.delete();
                    }
                    deleteQuietly(root);
                }
            }
        });
        run("v1.resolver-dotted-directory-conservative-refusal", new Body() {
            public void run() throws Exception {
                if (!System.getProperty("os.name", "").toLowerCase(java.util.Locale.ROOT)
                        .startsWith("windows")) {
                    skipped("尾点目录只在 Windows NTFS 上有意义");
                }
                // F46-02 的已知限制：java.base 无法可靠验证需要 verbatim 拼写的目录及其
                // 完整后代链（目录枚举只能看一层 isOther，见 FileAssetResolver.extendedWithinRoot），
                // 因此保守判为 ESCAPE，而不是像 C++/Python 那样接受 root/safe./entry.pxl。
                java.nio.file.Path root = java.nio.file.Files.createTempDirectory("resolver-dotted-safe");
                java.io.File dotted = null;
                try {
                    java.io.File rootFile = root.toFile();
                    dotted = new java.io.File("\\\\?\\" + root.toString() + "\\safe.");
                    if (!dotted.mkdir()) {
                        skipped("该宿主无法创建尾点目录");
                    }
                    java.io.File entry = new java.io.File(dotted, "entry.pxl");
                    java.io.FileOutputStream out = new java.io.FileOutputStream(entry);
                    try {
                        out.write("x".getBytes(UTF8));
                    } finally {
                        out.close();
                    }
                    FileAssetResolver resolver = FileAssetResolver.rootedAt(root);
                    equal(AssetResolver.Status.ESCAPE, resolver.resolve("safe./entry.pxl").status(),
                            "无法证明尾点目录内无 junction 时保守拒绝");
                    // F47-02：拒绝必须发生在列举之前，而不是先 list 再按下一段判定，
                    // 否则目标不存在时会在 ESCAPE / MISSING 之间摇摆，还会枚举它指向的目录。
                    equal(AssetResolver.Status.ESCAPE, resolver.resolve("safe./absent.pxl").status(),
                            "未知尾点目录在枚举前就拒绝，不因目标缺失变成 MISSING");
                    equal(AssetResolver.Status.MISSING, resolver.resolve("plain.pxl").status(),
                            "普通缺失路径不受影响");
                } finally {
                    if (dotted != null) {
                        deleteVerbatimTree(dotted);
                    }
                    deleteQuietly(root);
                }
            }
        });
    }

    // ------------------------------------------------------------ 第17轮：resolver 显式栈（P2）

    /**
     * 深度歧义目录链不得耗尽线程栈。
     *
     * <p>每一级同时存在精确子目录 {@code a/} 与折叠兄弟 {@code A/}；旧实现每级递归两次
     * （精确分支 + 折叠兄弟），4085 字节的合法逻辑路径在 512 KiB 线程栈上用 JDK 21 直接
     * StackOverflowError。树由 {@code ZipOutputStream} 预先生成再以只读 ZipFS 打开：
     * 既避免在宿主大小写不敏感 / 路径长度受限的文件系统上造 2040 层目录，也不依赖
     * 可写 ZipFS（本机 Files.isWritable 返回 false）。
     */
    private static void deepAmbiguousResolver() {
        run("v1.resolver-deep-ambiguous-chain-does-not-overflow-stack", new Body() {
            public void run() throws Exception {
                final int levels = 2040;
                java.nio.file.Path dir = java.nio.file.Files.createTempDirectory("resolver-deep-case");
                java.nio.file.Path zip = dir.resolve("deep.zip");
                java.nio.file.FileSystem fs = null;
                try {
                    java.util.zip.ZipOutputStream out = new java.util.zip.ZipOutputStream(
                            java.nio.file.Files.newOutputStream(zip));
                    try {
                        StringBuilder prefix = new StringBuilder();
                        for (int level = 0; level < levels; level++) {
                            zipDirectory(out, prefix.toString() + "A/");
                            prefix.append("a/");
                            zipDirectory(out, prefix.toString());
                        }
                        out.putNextEntry(new java.util.zip.ZipEntry(prefix.toString() + "e.pxl"));
                        out.write("x".getBytes(UTF8));
                        out.closeEntry();
                    } finally {
                        out.close();
                    }
                    fs = java.nio.file.FileSystems.newFileSystem(
                            java.net.URI.create("jar:" + zip.toUri()),
                            java.util.Collections.<String, Object>emptyMap());
                    FileAssetResolver resolver = FileAssetResolver.rootedAt(fs.getPath("/"));
                    StringBuilder path = new StringBuilder();
                    for (int level = 0; level < levels; level++) {
                        path.append("a/");
                    }
                    String prefix = path.toString();
                    String logical = prefix + "e.pxl";
                    equal(4085, logical.length(), "夹具逻辑路径长度");

                    AssetResolver.Result hit = resolveDeep(resolver, logical);
                    equal(AssetResolver.Status.OK, hit.status(), "2040 层精确链路 → OK");
                    equal("x", new String(hit.content(), UTF8), "命中的内容");

                    equal(AssetResolver.Status.CASE_MISMATCH,
                            resolveDeep(resolver, "A/" + logical.substring(2)).status(),
                            "首段走折叠兄弟 a/ 的整条链路 → CASE_MISMATCH");
                    equal(AssetResolver.Status.MISSING,
                            resolveDeep(resolver, prefix + "absent.pxl").status(),
                            "底层末段缺失 → 歧义树全部走完后 MISSING");
                } finally {
                    if (fs != null) {
                        try {
                            fs.close();
                        } catch (java.io.IOException ignored) {
                            // 关闭失败不影响判定。
                        }
                    }
                    try {
                        java.nio.file.Files.deleteIfExists(zip);
                        java.nio.file.Files.deleteIfExists(dir);
                    } catch (java.io.IOException ignored) {
                        // 临时目录清不掉不影响判定。
                    }
                }
            }
        });
    }

    private static void zipDirectory(java.util.zip.ZipOutputStream out, String name) throws java.io.IOException {
        out.putNextEntry(new java.util.zip.ZipEntry(name));
        out.closeEntry();
    }

    /** 在 512 KiB 线程栈上解析：旧递归实现会在这里以 StackOverflowError 失败。 */
    private static AssetResolver.Result resolveDeep(final FileAssetResolver resolver, final String logical)
            throws Exception {
        final Object[] outcome = new Object[1];
        Thread worker = new Thread(null, new Runnable() {
            public void run() {
                try {
                    outcome[0] = resolver.resolve(logical);
                } catch (Throwable failure) {
                    outcome[0] = failure;
                }
            }
        }, "resolver-deep", 512L * 1024L);
        worker.start();
        worker.join(60000L);
        if (worker.isAlive()) {
            worker.interrupt();
            throw new AssertionError("解析 " + logical.length() + " 字节逻辑路径超时");
        }
        Object result = outcome[0];
        if (result instanceof Throwable) {
            throw new AssertionError("解析 " + logical.length() + " 字节逻辑路径抛出 "
                    + result.getClass().getName());
        }
        return (AssetResolver.Result) result;
    }

    // ------------------------------------------------------------ asset stamp（§5.3）

    private static void assetStamp() {
        run("v1.stamp-asset", new Body() {
            public void run() throws Exception {
                String child = currentDocument(2, 2, "[\"FF0000FF\",\"00FF00FF\"]",
                        "[{\"op\":\"grid\",\"x\":0,\"y\":0,\"grid\":[\"01\",\"10\"]}]");
                String entry = v1Document(4, 2,
                        "{\"blade\":{\"kind\":\"pxl\",\"path\":\"parts/blade.pxl\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"blade\",\"x\":1,\"y\":0}]");
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", entry.getBytes(UTF8));
                files.put("parts/blade.pxl", child.getBytes(UTF8));
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(files));
                equal(4, out.width(), "宽度");
                equal(2, out.height(), "高度");
                byte[] rgba = out.renderRgba();
                // (0,0) 未被任何 stamp 覆盖 → 全零； (1,0)=红; (2,0)=绿; (3,0)=零
                assertPixel(rgba, 4, 0, 0, 0, 0, 0, 0);
                assertPixel(rgba, 4, 1, 0, 0xFF, 0x00, 0x00, 0xFF);
                assertPixel(rgba, 4, 2, 0, 0x00, 0xFF, 0x00, 0xFF);
                assertPixel(rgba, 4, 3, 0, 0, 0, 0, 0);
                // 第二行是翻转的： (1,1)=绿, (2,1)=红
                assertPixel(rgba, 4, 1, 1, 0x00, 0xFF, 0x00, 0xFF);
                assertPixel(rgba, 4, 2, 1, 0xFF, 0x00, 0x00, 0xFF);
            }
        });
    }

    // ------------------------------------------------------------ 清单 / 循环 / 预算

    private static void manifestAndCycle() {
        run("v1.manifest", new Body() {
            public void run() throws Exception {
                String leaf = currentDocument(1, 1, "[\"112233FF\"]",
                        "[{\"op\":\"fill\",\"slot\":1}]");
                String mid = v1Document(1, 1,
                        "{\"leaf\":{\"kind\":\"pxl\",\"path\":\"z/leaf.pxl\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"leaf\",\"x\":0,\"y\":0}]");
                String entry = v1Document(1, 1,
                        "{\"mid\":{\"kind\":\"pxl\",\"path\":\"a/mid.pxl\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"mid\",\"x\":0,\"y\":0}]");
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", entry.getBytes(UTF8));
                files.put("a/mid.pxl", mid.getBytes(UTF8));
                files.put("a/z/leaf.pxl", leaf.getBytes(UTF8));
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(files));
                List<PxlCompiler.Dependency> manifest = out.dependencies();
                equal(3, manifest.size(), "清单行数");
                equal("entry", manifest.get(0).role(), "第一行必须是入口");
                equal("entry.pxl", manifest.get(0).logicalPath(), "入口逻辑路径");
                equal("a/mid.pxl", manifest.get(1).logicalPath(), "其余按 ASCII 升序");
                equal("a/z/leaf.pxl", manifest.get(2).logicalPath(), "其余按 ASCII 升序");
                equal(64, manifest.get(1).sha256().length(), "sha256 十六进制长度");
                equal("dependency", manifest.get(1).role(), "依赖的 role");
                // 像素：leaf 的 1x1 色被 mid stamp 一次、entry 再 stamp 一次 → 仍是同一个色。
                assertPixel(out.renderRgba(), 1, 0, 0, 0x11, 0x22, 0x33, 0xFF);
            }
        });
        run("v1.cycle-self", new Body() {
            public void run() throws Exception {
                String entry = v1Document(1, 1,
                        "{\"me\":{\"kind\":\"pxl\",\"path\":\"entry.pxl\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"me\",\"x\":0,\"y\":0}]");
                expectCompile("entry.pxl", mapOf("entry.pxl", entry), Codes.PXL010, "自引用是循环");
            }
        });
        run("v1.depth", new Body() {
            public void run() throws Exception {
                Map<String, String> chain = new LinkedHashMap<String, String>();
                int layers = PxlCompiler.MAX_DEPTH + 1;
                for (int index = 0; index <= layers; index++) {
                    String self = index == 0 ? "entry.pxl" : "p" + index + ".pxl";
                    String child = "p" + (index + 1) + ".pxl";
                    if (index == layers) {
                        chain.put(self, currentDocument(1, 1, "[\"000000FF\"]",
                                "[{\"op\":\"fill\",\"slot\":1}]"));
                    } else {
                        chain.put(self, v1Document(1, 1,
                                "{\"c\":{\"kind\":\"pxl\",\"path\":\"" + child + "\"}}",
                                "[{\"op\":\"stamp\",\"asset\":\"c\",\"x\":0,\"y\":0}]"));
                    }
                }
                expectCompile("entry.pxl", chain, Codes.PXL011, "深度超限是 PXL011");
            }
        });
        run("v1.missing-dependency", new Body() {
            public void run() throws Exception {
                String entry = v1Document(1, 1,
                        "{\"gone\":{\"kind\":\"png\",\"path\":\"legacy/gone.png\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"gone\",\"x\":0,\"y\":0}]");
                expectCompile("entry.pxl", mapOf("entry.pxl", entry), Codes.PXL009,
                        "缺失依赖是 PXL009");
            }
        });
    }

    // ------------------------------------------------------------ 预算与深度门禁（§10.2 / §11.2）

    private static void budgets() {
        run("v1.ref-depth-64-is-legal", new Body() {
            public void run() throws Exception {
                // 64 层合法、65 层越界（§10.2）。这条是 F03 的**正例**：此前只有 65/66 的负例。
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl",
                        MemoryAssetResolver.of(chain(64)));
                equal(Integer.valueOf(1), Integer.valueOf(out.width()), "64 层应能编出来");
            }
        });
        run("v1.ref-depth-65-is-budget-error", new Body() {
            public void run() throws Exception {
                expectCompileBytes("entry.pxl", chain(65), Codes.PXL011, "65 层越界");
            }
        });
        run("v1.png-pixels-counted-per-unique-file", new Body() {
            public void run() throws Exception {
                // F05 的**正例**：同一份 PNG 被 5 份文档 stamp，像素只算一次，不得误报 PXL011。
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                StringBuilder ops = new StringBuilder();
                for (int index = 0; index < 5; index++) {
                    String name = "d" + index + ".pxl";
                    files.put(name, stampPngDocument("img.png").getBytes(UTF8));
                    if (index > 0) {
                        ops.append(',');
                    }
                    ops.append("{\"op\":\"stamp\",\"asset\":\"a").append(index).append("\",\"x\":0,\"y\":0}");
                }
                String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":64,\"height\":64,"
                        + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],\"assets\":{";
                for (int index = 0; index < 5; index++) {
                    if (index > 0) {
                        entry += ',';
                    }
                    entry += "\"a" + index + "\":{\"kind\":\"pxl\",\"path\":\"d" + index + ".pxl\"}";
                }
                entry += "},\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":["
                        + ops + "]}]}";
                files.put("entry.pxl", entry.getBytes(UTF8));
                // 规模必须**真的能触发预算**：2048x2048 = 2^22 像素，唯一文件口径合法
                // （4,194,304 <= 2^24），而"每次引用都计"是 5 x 2^22 > 2^24 -> PXL011。
                // 早前这里用 32x32（5120 像素，离 2^24 差 3000 倍），拆掉去重也全绿 —— 假门禁。
                files.put("img.png", PngEncoder.encode(2048, 2048, new byte[2048 * 2048 * 4]));
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(files));
                equal(Integer.valueOf(64), Integer.valueOf(out.width()), "同图多次 stamp 不该失败");
            }
        });
        run("v1.dependencies-visited-in-ascii-order", new Body() {
            public void run() throws Exception {
                // §9.3：按 asset 名 ASCII 升序访问。两个依赖都缺失时，报的必须是 ASCII 靠前的那个
                // （否则"第一个失败"取决于 op 的书写顺序，两套实现会分叉）。
                String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],\"assets\":{"
                        + "\"zbad\":{\"kind\":\"pxl\",\"path\":\"zzz.pxl\"},"
                        + "\"abad\":{\"kind\":\"pxl\",\"path\":\"aaa.pxl\"}},"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":["
                        + "{\"op\":\"stamp\",\"asset\":\"zbad\",\"x\":0,\"y\":0},"
                        + "{\"op\":\"stamp\",\"asset\":\"abad\",\"x\":0,\"y\":0}]}]}";
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", entry.getBytes(UTF8));
                try {
                    PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(files));
                    throw new AssertionError("两个依赖都缺失，必须失败");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL009, failure.code(), "缺依赖是 PXL009");
                    equal(Boolean.TRUE,
                            Boolean.valueOf(failure.getMessage().contains("aaa.pxl")),
                            "应按 ASCII 序先报 aaa.pxl，实际: " + failure.getMessage());
                }
            }
        });
        run("v1.missing-dependency-beats-budget", new Body() {
            public void run() throws Exception {
                // §11.2：R2（依赖可解析）先于 R4（预算）。所以"缺依赖"必须压过"超预算"。
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":2048,\"height\":2048,"
                        + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],\"assets\":{"
                        + "\"big\":{\"kind\":\"pxl\",\"path\":\"gone.pxl\"}},"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":["
                        + "{\"op\":\"stamp\",\"asset\":\"big\",\"x\":0,\"y\":0},"
                        + "{\"op\":\"stamp\",\"asset\":\"big\",\"x\":1,\"y\":0},"
                        + "{\"op\":\"stamp\",\"asset\":\"big\",\"x\":2,\"y\":0},"
                        + "{\"op\":\"stamp\",\"asset\":\"big\",\"x\":3,\"y\":0},"
                        + "{\"op\":\"stamp\",\"asset\":\"big\",\"x\":4,\"y\":0}]}]}";
                files.put("entry.pxl", entry.getBytes(UTF8));
                expectCompileBytes("entry.pxl", files, Codes.PXL009, "缺依赖必须压过预算");
            }
        });
    }

    /** 造一条 depth 层深的 PXL 引用链（entry.pxl -> p1.pxl -> ...）。 */
    private static Map<String, byte[]> chain(int depth) {
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        for (int index = 0; index < depth; index++) {
            String name = index == 0 ? "entry.pxl" : "p" + index + ".pxl";
            if (index == depth - 1) {
                files.put(name, currentDocument(1, 1, "[\"112233FF\"]",
                        "[{\"op\":\"fill\",\"slot\":1}]").getBytes(UTF8));
            } else {
                files.put(name, stampDocument("p" + (index + 1) + ".pxl").getBytes(UTF8));
            }
        }
        return files;
    }

    /** 一个只 stamp 指定 pxl 的最小 v1 文档。 */
    /** 一个只 stamp 指定 png asset 的最小 v1 文档。 */
    private static String stampPngDocument(String path) {
        return "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],\"assets\":{"
                + "\"c\":{\"kind\":\"png\",\"path\":\"" + path + "\"}},"
                + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":["
                + "{\"op\":\"stamp\",\"asset\":\"c\",\"x\":0,\"y\":0}]}]}";
    }

    private static String stampDocument(String path) {
        return "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],\"assets\":{"
                + "\"c\":{\"kind\":\"pxl\",\"path\":\"" + path + "\"}},"
                + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":["
                + "{\"op\":\"stamp\",\"asset\":\"c\",\"x\":0,\"y\":0}]}]}";
    }

    // ------------------------------------------------------------ 文件系统 resolver 的符号链接（§8.4）

    private static void symlinkResolver() throws Exception {
        run("v1.resolver-follows-final-symlink", new Body() {
            public void run() throws Exception {
                // N05：最后一级是符号链接、目标仍在 root 内 -> 必须正常解析（此前被误判为不存在）。
                java.nio.file.Path root = java.nio.file.Files.createTempDirectory("resolver-ok");
                java.nio.file.Files.write(root.resolve("real.pxl"), "x".getBytes(UTF8));
                try {
                    java.nio.file.Files.createSymbolicLink(root.resolve("link.pxl"),
                            root.resolve("real.pxl"));
                } catch (UnsupportedOperationException | java.io.IOException notAllowed) {
                    skipped("该平台不允许建符号链接");
                }
                FileAssetResolver resolver = FileAssetResolver.rootedAt(root);
                equal(AssetResolver.Status.OK, resolver.resolve("link.pxl").status(),
                        "root 内的符号链接必须可解析");
            }
        });
        run("v1.resolver-rejects-symlink-escape", new Body() {
            public void run() throws Exception {
                java.nio.file.Path base = java.nio.file.Files.createTempDirectory("resolver-esc");
                java.nio.file.Path root = base.resolve("root");
                java.nio.file.Files.createDirectory(root);
                java.nio.file.Files.write(base.resolve("outside.pxl"), "x".getBytes(UTF8));
                try {
                    java.nio.file.Files.createSymbolicLink(root.resolve("bad.pxl"),
                            base.resolve("outside.pxl"));
                } catch (UnsupportedOperationException | java.io.IOException notAllowed) {
                    skipped("该平台不允许建符号链接");
                }
                FileAssetResolver resolver = FileAssetResolver.rootedAt(root);
                equal(AssetResolver.Status.ESCAPE, resolver.resolve("bad.pxl").status(),
                        "指向 root 外的符号链接必须判逃逸");

                // 悬垂的越界链接：目标**不存在**，但仍必须判 ESCAPE（否则错误码取决于
                // "root 外那个文件在不在"，发布态复核 P3）。
                java.nio.file.Files.createSymbolicLink(root.resolve("dangling.pxl"),
                        base.resolve("not-there.pxl"));
                equal(AssetResolver.Status.ESCAPE, resolver.resolve("dangling.pxl").status(),
                        "悬垂的越界链接也必须判逃逸");
            }
        });
        run("v1.resolver-case-alias-chain", new Body() {
            public void run() throws Exception {
                // 24 层、每层两个仅大小写不同的目录别名（AA / Aa）：不按目录身份记忆失败搜索
                // 就会走成 2^24 条分支，命中记忆后应为线性且很快返回。
                java.nio.file.Path root = java.nio.file.Files.createTempDirectory("resolver-alias");
                java.nio.file.Path previous = root;
                for (int level = 0; level < 24; ++level) {
                    java.nio.file.Path following = root.resolve(".level" + (level + 1));
                    java.nio.file.Files.createDirectory(following);
                    try {
                        java.nio.file.Files.createSymbolicLink(previous.resolve("AA"), following);
                        java.nio.file.Files.createSymbolicLink(previous.resolve("Aa"), following);
                    } catch (UnsupportedOperationException | java.io.IOException notAllowed) {
                        skipped("该平台不允许建符号链接");
                    }
                    previous = following;
                }
                StringBuilder logical = new StringBuilder();
                for (int level = 0; level < 24; ++level) {
                    logical.append("aa/");
                }
                logical.append("missing.pxl");
                FileAssetResolver resolver = FileAssetResolver.rootedAt(root);
                equal(AssetResolver.Status.MISSING, resolver.resolve(logical.toString()).status(),
                        "同一目录经多个别名重复到达时必须按目录身份记忆，不能指数级重复搜索");
            }
        });
        run("v1.resolver-dotted-directory-junction-escape", new Body() {
            public void run() throws Exception {
                if (!System.getProperty("os.name", "").toLowerCase(java.util.Locale.ROOT)
                        .startsWith("windows")) {
                    skipped("尾点目录与 junction 组合只在 Windows NTFS 上有意义");
                }
                // F45-01：root/literal./link 是 root 内尾点目录里的 junction，指向 root 外的 stub。
                // NIO 看不见 literal.，若包含性检查退回到普通祖先 root，就会把根外文件读成成功。
                java.nio.file.Path base = java.nio.file.Files.createTempDirectory("resolver-dotted-junction");
                java.nio.file.Path root = base.resolve("root");
                java.nio.file.Path stub = base.resolve("stub");
                java.nio.file.Files.createDirectory(root);
                java.nio.file.Files.createDirectory(stub);
                java.nio.file.Files.write(stub.resolve("entry.pxl"), "x".getBytes(UTF8));
                java.nio.file.Path plain = root.resolve("plain");
                java.nio.file.Files.createDirectory(plain);
                java.io.File dotted = null;
                try {
                    ProcessBuilder builder = new ProcessBuilder("cmd", "/c", "mklink", "/J",
                            plain.toString() + "\\link", stub.toString());
                    builder.redirectErrorStream(true);
                    Process process = builder.start();
                    java.io.InputStream stream = process.getInputStream();
                    while (stream.read() >= 0) {
                        // drain so the child can exit
                    }
                    if (process.waitFor() != 0) {
                        skipped("该宿主无法创建 junction");
                    }
                    java.io.File verbatimPlain = new java.io.File("\\\\?\\" + plain.toString());
                    dotted = new java.io.File("\\\\?\\" + root.toString() + "\\literal.");
                    if (!verbatimPlain.renameTo(dotted)) {
                        skipped("该宿主无法把 junction 目录改名为尾点目录");
                    }
                    String[] entries = dotted.list();
                    if (entries == null || !java.util.Arrays.asList(entries).contains("link")) {
                        skipped("该宿主无法保留尾点目录中的 junction 项");
                    }
                    FileAssetResolver resolver = FileAssetResolver.rootedAt(root);
                    equal(AssetResolver.Status.ESCAPE,
                            resolver.resolve("literal./link/entry.pxl").status(),
                            "尾点目录下的 junction 指向 root 外必须判逃逸");
                    equal(AssetResolver.Status.MISSING,
                            resolver.resolve("plain/link/entry.pxl").status(),
                            "改名之后原普通目录不再存在");
                    // F46-01：尾点目录本身就是 asset root 时，java.base 无法取得它的真实路径，
                    // 也无法判断其下是否有 junction；保守拒绝，绝不返回 OK。
                    java.nio.file.Path dottedRoot = cmdPath(dotted);
                    equal(AssetResolver.Status.ESCAPE,
                            FileAssetResolver.rootedAt(dottedRoot).resolve("link/entry.pxl").status(),
                            "尾点 root 下的 junction 必须判定为逃逸（无法证明在 root 内）");
                } finally {
                    if (dotted != null) {
                        deleteVerbatimTree(dotted);
                    }
                    deleteQuietly(base);
                }
            }
        });
    }

    /** 把扩展拼写（\\\\?\\...\\literal.）的 File 还原成保留尾点的 Path 拼写。 */
    private static java.nio.file.Path cmdPath(java.io.File verbatim) {
        String text = verbatim.getPath();
        if (text.startsWith("\\\\?\\")) {
            text = text.substring(4);
        }
        return java.nio.file.Paths.get(text);
    }
    /** 递归删除扩展拼写（\\?\）路径下的目录项：NIO 看不见尾点目录，只能走 java.io.File。 */
    private static void deleteVerbatimTree(java.io.File target) {
        java.io.File[] children = target.listFiles();
        if (children != null) {
            for (java.io.File child : children) {
                deleteVerbatimTree(child);
            }
        }
        target.delete();
    }

    // ------------------------------------------------------------ 缓存不得绕过深度校验（§10.4）

    private static void cacheDepth() {
        run("v1.cached-deep-subtree-at-64-is-legal", new Body() {
            public void run() throws Exception {
                // asset 名按 ASCII 升序解析：a_leaf（浅）先解析 -> 预热缓存；z_head（深链）后解析 -> 链尾命中。
                // 命中点 stack = 1 + 59 + 1(s 自身) = 61 -> 总深度 61+4-1 = 64，合法。
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl",
                        MemoryAssetResolver.of(cachedDepthGraph(59)));
                equal(Integer.valueOf(1), Integer.valueOf(out.width()), "64 篇应合法");
            }
        });
        run("v1.cached-deep-subtree-over-limit-is-pxl011", new Body() {
            public void run() throws Exception {
                // 同一形状再长一层：栈 62 < 64（普通检查不触发），但 62+4-1 = 65 越界。
                // 只有缓存命中的上下文校验能抓住它——这条才真正钉住 F02。
                expectCompileBytes("entry.pxl", cachedDepthGraph(60), Codes.PXL011,
                        "缓存子树也要计入深度");
            }
        });
    }

    private static Map<String, byte[]> cachedDepthGraph(int links) {
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        String entry = "{\"format\":\"PXL\",\"version\":1,\"encoding\":\"char\","
                + "\"width\":1,\"height\":1,\"palette\":[\"FFFFFFFF\"],\"assets\":{"
                + "\"a_leaf\":{\"kind\":\"pxl\",\"path\":\"s.pxl\"},"
                + "\"z_head\":{\"kind\":\"pxl\",\"path\":\"c1.pxl\"}},"
                + "\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":["
                + "{\"op\":\"stamp\",\"asset\":\"a_leaf\",\"x\":0,\"y\":0},"
                + "{\"op\":\"stamp\",\"asset\":\"z_head\",\"x\":0,\"y\":0}]}]}";
        files.put("entry.pxl", entry.getBytes(UTF8));
        files.put("s.pxl", stampDocument("s2.pxl").getBytes(UTF8));
        files.put("s2.pxl", stampDocument("s3.pxl").getBytes(UTF8));
        files.put("s3.pxl", stampDocument("s4.pxl").getBytes(UTF8));
        files.put("s4.pxl", currentDocument(1, 1, "[\"112233FF\"]",
                "[{\"op\":\"fill\",\"slot\":1}]").getBytes(UTF8));
        for (int index = 1; index <= links; index++) {
            String child = index == links ? "s.pxl" : "c" + (index + 1) + ".pxl";
            files.put("c" + index + ".pxl", stampDocument(child).getBytes(UTF8));
        }
        return files;
    }

    // ------------------------------------------------------------ 缓存不得隐藏循环（§9.3 / §6.2）

    private static void cacheCycle() {
        run("v1.cache-hit-cannot-hide-a-cycle", new Body() {
            public void run() throws Exception {
                // DSv4 round6/7 的反例：§6.2 允许 asset 参数替换 stamp.asset，于是「同一路径的
                // 边集」会随 bindings 变化——box 被缓存时其子树里含 a.pxl(which=p)，随后
                // a.pxl(which=q) 再引用 box 就命中缓存，此时 a.pxl 是**当前祖先**，构成
                // 只有缓存才看得见的环。删掉缓存命中处的循环检查，这条就会 exit 0。
                expectCompileBytes("entry.pxl", cacheCycleGraph(), Codes.PXL010,
                        "缓存命中也要判祖先是否在后代集合里");
            }
        });
        run("v1.compiled-rgba-is-a-copy", new Body() {
            public void run() throws Exception {
                // 不泄漏内部数组：拿到的字节流被改写，不能影响下一次读取。
                PxlCompiler.Compiled compiled = new PxlCompiler.Compiled(1, 1,
                        new byte[] {1, 2, 3, 4},
                        new java.util.ArrayList<PxlCompiler.Dependency>());
                byte[] handed = compiled.renderRgba();
                handed[0] = 99;
                equal(Integer.valueOf(1), Integer.valueOf(compiled.renderRgba()[0] & 0xFF),
                        "renderRgba 必须返回副本，不能泄漏内部数组");
            }
        });
        run("v1.param-identity-treats-negative-zero-as-zero", new Body() {
            public void run() throws Exception {
                // 整数的身份是数学值（§6.4）：0 与 -0 必须落到同一个节点键，否则同一文档
                // 会被解析两次、节点数翻倍（发布态复核 F16）。
                equal("0", Params.identity(Json.Value.number("0")), "0 的身份");
                equal("0", Params.identity(Json.Value.number("-0")), "-0 归一到 0");
                equal("-1", Params.identity(Json.Value.number("-1")), "非零保留负号");
                equal("x", Params.identity(Json.Value.string("x")), "字符串原样");
            }
        });
    }

    private static Map<String, byte[]> cacheCycleGraph() {
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        String entry = "{\"format\":\"PXL\",\"version\":1,\"encoding\":\"char\","
                + "\"width\":1,\"height\":1,\"palette\":[\"FFFFFFFF\"],\"assets\":{"
                + "\"zbox\":{\"kind\":\"pxl\",\"path\":\"box.pxl\"},"
                + "\"zsecond\":{\"kind\":\"pxl\",\"path\":\"a.pxl\","
                + "\"params\":{\"which\":\"q\"}}},"
                + "\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":["
                + "{\"op\":\"stamp\",\"asset\":\"zbox\",\"x\":0,\"y\":0},"
                + "{\"op\":\"stamp\",\"asset\":\"zsecond\",\"x\":0,\"y\":0}]}]}";
        files.put("entry.pxl", entry.getBytes(UTF8));
        // box -> a(which=p) -> leaf（先把 box 与 a(p) 一起缓存下来）
        String box = "{\"format\":\"PXL\",\"version\":1,\"encoding\":\"char\","
                + "\"width\":1,\"height\":1,\"palette\":[\"FFFFFFFF\"],\"assets\":{"
                + "\"n\":{\"kind\":\"pxl\",\"path\":\"a.pxl\","
                + "\"params\":{\"which\":\"p\"}}},"
                + "\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":["
                + "{\"op\":\"stamp\",\"asset\":\"n\",\"x\":0,\"y\":0}]}]}";
        files.put("box.pxl", box.getBytes(UTF8));
        // a.pxl：asset 参数 which 决定引用 leaf 还是 box
        String a = "{\"format\":\"PXL\",\"version\":1,\"encoding\":\"char\","
                + "\"width\":1,\"height\":1,\"params\":{\"which\":{\"type\":\"asset\"}},"
                + "\"palette\":[\"FFFFFFFF\"],\"assets\":{"
                + "\"p\":{\"kind\":\"pxl\",\"path\":\"leaf.pxl\"},"
                + "\"q\":{\"kind\":\"pxl\",\"path\":\"box.pxl\"}},"
                + "\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":["
                + "{\"op\":\"stamp\",\"asset\":\"$which\",\"x\":0,\"y\":0}]}]}";
        files.put("a.pxl", a.getBytes(UTF8));
        files.put("leaf.pxl", currentDocument(1, 1, "[\"112233FF\"]",
                "[{\"op\":\"fill\",\"slot\":1}]").getBytes(UTF8));
        return files;
    }

    // ------------------------------------------------------------ 父参引转发（§5.2）

    private static void forwarding() {
        run("v1.parent-param-forwarding", new Body() {
            public void run() throws Exception {
                // 回归（发布态复核 P1/F04）：父参引经 asset.params 转发给子 PXL。
                // 此前子文档拿到替换前的字面 "$c"，把合法转发拒成 PXL012。
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl", upstream(null));
                assertPixel(out.renderRgba(), 2, 0, 0, 0xB8, 0x73, 0x33, 0xFF);
            }
        });
        run("v1.parent-param-forwarding-uses-bound-value", new Body() {
            public void run() throws Exception {
                // 转发必须是**绑定值**，不是默认值——否则"转发"只是把默认值抄了一遍。
                Map<String, String> bindings = new LinkedHashMap<String, String>();
                bindings.put("c", "112233FF");
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl", upstream(null), bindings);
                assertPixel(out.renderRgba(), 2, 0, 0, 0x11, 0x22, 0x33, 0xFF);
            }
        });
    }

    /** 父文档 + 子文档的最小转发夹具（子文档 palette 是 ["$tint"]）。 */
    private static MemoryAssetResolver upstream(Map<String, byte[]> ignored) {
        String entry = "{\"format\":\"PXL\",\"version\":1,\"encoding\":\"char\","
                + "\"width\":2,\"height\":2,\"params\":{\"c\":{\"type\":\"color\","
                + "\"default\":\"B87333FF\"}},\"palette\":[\"FFFFFFFF\"],"
                + "\"assets\":{\"blade\":{\"kind\":\"pxl\",\"path\":\"parts/blade.pxl\","
                + "\"params\":{\"tint\":\"$c\"}}},\"layers\":[{\"name\":\"base\","
                + "\"blend\":\"normal\",\"ops\":[{\"op\":\"stamp\",\"asset\":\"blade\","
                + "\"x\":0,\"y\":0}]}]}";
        String child = "{\"format\":\"PXL\",\"version\":1,\"encoding\":\"char\","
                + "\"width\":2,\"height\":2,\"params\":{\"tint\":{\"type\":\"color\"}},"
                + "\"palette\":[\"$tint\"],\"layers\":[{\"name\":\"base\","
                + "\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        files.put("entry.pxl", entry.getBytes(UTF8));
        files.put("parts/blade.pxl", child.getBytes(UTF8));
        return MemoryAssetResolver.of(files);
    }

    // ------------------------------------------------------------ JSON 字符串与代理项（§3.4 / §11.1 阶段 3）

    private static void jsonStrings() {
        // 孤立代理项不是合法 Unicode 文本。Python 的 jsonx 在解析阶段就以 PXL001 拒绝；
        // Java 以前原样接受半个代理项，于是同一份文档继续跑到"未知 op"的 PXL004 ——
        // 同一输入两条实现给出不同错误码（审查 #11）。这里把三个阶段一起钉住：
        // 两个孤立方向都拒绝、合法代理对仍然接受、且代理项抢在 op 检查之前。
        run("json.isolated-low-surrogate-is-pxl001", new Body() {
            public void run() throws Exception {
                expectJsonError("{\"k\":\"\\uDC00\"}", Codes.PXL001, "孤立的低代理项");
                expectJsonError("{\"k\":\"a\\uDFFFb\"}", Codes.PXL001, "孤立的低代理项");
            }
        });        run("json.isolated-high-surrogate-is-pxl001", new Body() {
            public void run() throws Exception {
                expectJsonError("{\"k\":\"\\uD800\"}", Codes.PXL001, "高代理项之后缺少低代理项");
                expectJsonError("{\"k\":\"\\uD800x\"}", Codes.PXL001, "高代理项之后缺少低代理项");
                expectJsonError("{\"k\":\"\\uD800\\u0041\"}", Codes.PXL001, "代理对不完整");
            }
        });
        run("json.valid-surrogate-pair-is-one-code-point", new Body() {
            public void run() throws Exception {
                Json.Value value = Json.parse("{\"k\":\"\\uD83D\\uDE00\"}".getBytes(UTF8));
                String text = value.members.get("k").text;
                equal(1, text.codePointCount(0, text.length()), "代理对按一个码点计数（§3.4）");
            }
        });
        run("json.surrogate-rejection-precedes-op-checks", new Body() {
            public void run() throws Exception {
                // 缺陷是"孤立低代理 + 未知 op"同时成立：JSON 阶段先失败，所以是 PXL001。
                String document = "{\"format\":\"PXL\",\"version\":1,\"encoding\":\"char\","
                        + "\"width\":1,\"height\":1,\"palette\":[\"FFFFFFFF\"],"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","
                        + "\"ops\":[{\"op\":\"bogus\",\"value\":\"\\uDC00\"}]}]}";
                expectCompile("entry.pxl", mapOf("entry.pxl", document),
                        Codes.PXL001, "JSON/Unicode 阶段先于 op 检查");
            }
        });
    }

    /** 直接喂 JSON 文本给解析器，断言错误码；与 Python ``jsonx`` 的诊断位置一致。 */
    private static void expectJsonError(final String text, final String code, final String what) {
        try {
            Json.parse(text.getBytes(UTF8));
            throw new AssertionError(what + "：应当失败却没有");
        } catch (PxlFormatException failure) {
            equal(code, failure.code(), what);
        }
    }

    // ------------------------------------------------------------ 版本分派与预算门禁（§2 / §11.2）
    private static void versionDispatch() {
        // 走**生产入口** PxlCompiler（不是 PxlParser）：F01 之所以漏网，就是因为门禁一直用
        // PxlParser 这个 v0 入口跑，v1 的域判定根本没被碰到。
        run("v1.version-negative-is-pxl001", new Body() {
            public void run() throws Exception {
                expectCompile("entry.pxl", mapOf("entry.pxl", versionDocument(-1)),
                        Codes.PXL001, "version -1 越出通用域");
            }
        });
        run("v1.version-over-domain-is-pxl001", new Body() {
            public void run() throws Exception {
                expectCompile("entry.pxl", mapOf("entry.pxl", versionDocument(65536)),
                        Codes.PXL001, "version 65536 越出通用域");
            }
        });
        run("v1.version-2-is-pxl007", new Body() {
            public void run() throws Exception {
                expectCompile("entry.pxl", mapOf("entry.pxl", versionDocument(2)),
                        Codes.PXL007, "域内但不受支持");
            }
        });
    }

    /** 造一个只有 version 不同的最小文档（结构故意最小：先撞版本判定）。 */
    private static String versionDocument(int version) {
        return "{\"format\":\"PXL\",\"version\":" + version
                + ",\"encoding\":\"char\",\"width\":1,\"height\":1,\"palette\":[\"FFFFFFFF\"],"
                + "\"layers\":[{\"name\":\"b\",\"blend\":\"normal\",\"ops\":[]}]}";
    }

    // ------------------------------------------------------------ 参数与 bindings（§6）

    private static void params() {
        run("v1.params-default", new Body() {
            public void run() throws Exception {
                // color 参数带默认值：不绑定也能编，且 palette 元素被替换成默认色。
                String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{\"base\":{\"type\":\"color\","
                        + "\"default\":\"112233FF\"}},\"palette\":[\"$base\"],\"layers\":"
                        + "[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":"
                        + "[{\"op\":\"fill\",\"slot\":1}]}]}";
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl",
                        MemoryAssetResolver.of(mapOfBytes("entry.pxl", entry)));
                assertPixel(out.renderRgba(), 1, 0, 0, 0x11, 0x22, 0x33, 0xFF);
            }
        });
        run("v1.params-bound-color", new Body() {
            public void run() throws Exception {
                String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{\"base\":{\"type\":\"color\"}},"
                        + "\"palette\":[\"$base\"],\"layers\":[{\"name\":\"base\","
                        + "\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";
                Map<String, String> bindings = new LinkedHashMap<String, String>();
                bindings.put("base", "AABBCCFF");
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl",
                        MemoryAssetResolver.of(mapOfBytes("entry.pxl", entry)), bindings);
                assertPixel(out.renderRgba(), 1, 0, 0, 0xAA, 0xBB, 0xCC, 0xFF);
            }
        });
        run("v1.params-required-missing", new Body() {
            public void run() throws Exception {
                String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{\"base\":{\"type\":\"color\"}},"
                        + "\"palette\":[\"$base\"],\"layers\":[{\"name\":\"base\","
                        + "\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";
                expectCompile("entry.pxl", mapOf("entry.pxl", entry), Codes.PXL012, "缺必需参数");
            }
        });
        run("v1.params-undeclared", new Body() {
            public void run() throws Exception {
                String entry = currentDocument(1, 1, "[\"FFFFFFFF\"]",
                        "[{\"op\":\"fill\",\"slot\":1}]");
                Map<String, String> bindings = new LinkedHashMap<String, String>();
                bindings.put("nope", "1");
                try {
                    PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(mapOfBytes("entry.pxl", entry)),
                            bindings);
                    throw new AssertionError("v0 文档不接受 bindings");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL012, failure.code(), "绑定未声明参数是 PXL012");
                }
            }
        });
        run("v1.params-type-mismatch", new Body() {
            public void run() throws Exception {
                String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{\"n\":{\"type\":\"integer\"}},"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":"
                        + "[{\"op\":\"pixel\",\"x\":\"$n\",\"y\":0,\"slot\":0}]}]}";
                Map<String, String> bindings = new LinkedHashMap<String, String>();
                bindings.put("n", "abc");
                try {
                    PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(mapOfBytes("entry.pxl", entry)),
                            bindings);
                    throw new AssertionError("整数参数给非整数必须失败");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL012, failure.code(), "类型不符是 PXL012");
                }
            }
        });
        run("v1.params-outside-whitelist", new Body() {
            public void run() throws Exception {
                String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":\"$w\",\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{\"w\":{\"type\":\"integer\"}},"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":[]}]}";
                Map<String, String> bindings = new LinkedHashMap<String, String>();
                bindings.put("w", "4");
                try {
                    PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(mapOfBytes("entry.pxl", entry)),
                            bindings);
                    throw new AssertionError("width 上的参引必须失败");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL012, failure.code(), "白名单之外的参引是 PXL012");
                }
            }
        });
        run("v1.params-slot-overflow-is-pxl005", new Body() {
            public void run() throws Exception {
                // 替换后 slot 越过 palette 长度：按目标字段原码报 PXL005，不是 PXL012（规范 §6.5）。
                String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{\"n\":{\"type\":\"integer\"}},"
                        + "\"palette\":[\"FFFFFFFF\"],\"layers\":[{\"name\":\"base\","
                        + "\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":\"$n\"}]}]}";
                Map<String, String> bindings = new LinkedHashMap<String, String>();
                bindings.put("n", "9");
                try {
                    PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(mapOfBytes("entry.pxl", entry)),
                            bindings);
                    throw new AssertionError("slot 越界必须失败");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL005, failure.code(), "替换后 slot 越界报 PXL005");
                }
            }
        });
        run("v1.params-subdocument-mapping", new Body() {
            public void run() throws Exception {
                String child = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{\"tint\":{\"type\":\"color\"}},"
                        + "\"palette\":[\"$tint\"],\"layers\":[{\"name\":\"base\","
                        + "\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";
                String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],\"assets\":{\"blade\":{\"kind\":\"pxl\","
                        + "\"path\":\"parts/blade.pxl\",\"params\":{\"tint\":\"336699FF\"}}},"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":"
                        + "[{\"op\":\"stamp\",\"asset\":\"blade\",\"x\":0,\"y\":0}]}]}";
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", entry.getBytes(UTF8));
                files.put("parts/blade.pxl", child.getBytes(UTF8));
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(files));
                assertPixel(out.renderRgba(), 1, 0, 0, 0x33, 0x66, 0x99, 0xFF);

                // Extension §5.2: null/array/object mapping values are structural PXL001 even on
                // unused assets, decided before the child is loaded.
                String[] invalidMappings = new String[] {"{\"x\":null}", "{\"!\":[]}",
                    "{\"x\":{}}"};
                for (String mapping : invalidMappings) {
                    String invalid = v1Document(1, 1,
                            "{\"unused\":{\"kind\":\"pxl\",\"path\":\"nonexistent.pxl\","
                                    + "\"params\":" + mapping + "}}",
                            "[{\"op\":\"fill\",\"slot\":1}]");
                    try {
                        PxlCompiler.compile("entry.pxl",
                                MemoryAssetResolver.of(mapOfBytes("entry.pxl", invalid)));
                        throw new AssertionError("invalid asset params mapping must fail");
                    } catch (PxlFormatException failure) {
                        equal(Codes.PXL001, failure.code(), "asset params 结构值是 PXL001");
                        contains(failure.getMessage(), "必须是常量或参引",
                                "PXL001 必须说明映射值只能是常量或参引");
                    }
                }
                String validScalar = v1Document(1, 1,
                        "{\"unused\":{\"kind\":\"pxl\",\"path\":\"nonexistent.pxl\","
                                + "\"params\":{\"n\":1}}}",
                        "[{\"op\":\"fill\",\"slot\":1}]");
                PxlCompiler.compile("entry.pxl",
                        MemoryAssetResolver.of(mapOfBytes("entry.pxl", validScalar)));
                String validReference = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],"
                        + "\"params\":{\"n\":{\"type\":\"integer\",\"default\":1}},"
                        + "\"assets\":{\"unused\":{\"kind\":\"pxl\",\"path\":\"nonexistent.pxl\","
                        + "\"params\":{\"n\":\"$n\"}}},"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","
                        + "\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";
                PxlCompiler.compile("entry.pxl",
                        MemoryAssetResolver.of(mapOfBytes("entry.pxl", validReference)));
                String pngWithParams = v1Document(1, 1,
                        "{\"bad\":{\"kind\":\"png\",\"path\":\"a.png\",\"params\":{\"n\":1}}}",
                        "[{\"op\":\"fill\",\"slot\":1}]");
                try {
                    PxlCompiler.compile("entry.pxl",
                            MemoryAssetResolver.of(mapOfBytes("entry.pxl", pngWithParams)));
                    throw new AssertionError("kind=png with params must fail");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL001, failure.code(), "kind=png 带 params 仍是 PXL001");
                }
                String selectedInvalid = v1Document(1, 1,
                        "{\"a\":{\"kind\":\"pxl\",\"path\":\"nonexistent.pxl\","
                                + "\"params\":{\"x\":null}}}",
                        "[{\"op\":\"stamp\",\"asset\":\"a\",\"x\":0,\"y\":0}]");
                try {
                    PxlCompiler.compile("entry.pxl",
                            MemoryAssetResolver.of(mapOfBytes("entry.pxl", selectedInvalid)));
                    throw new AssertionError("selected child with invalid mapping must fail");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL001, failure.code(),
                            "被引用的子文档映射非法时，在加载子文档之前报 PXL001");
                }
            }
        });
        run("v1.params-subdocument-missing", new Body() {
            public void run() throws Exception {
                String child = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{\"tint\":{\"type\":\"color\"}},"
                        + "\"palette\":[\"$tint\"],\"layers\":[{\"name\":\"base\","
                        + "\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";
                String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],\"assets\":{\"blade\":{\"kind\":\"pxl\","
                        + "\"path\":\"parts/blade.pxl\"}},"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":"
                        + "[{\"op\":\"stamp\",\"asset\":\"blade\",\"x\":0,\"y\":0}]}]}";
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", entry.getBytes(UTF8));
                files.put("parts/blade.pxl", child.getBytes(UTF8));
                try {
                    PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(files));
                    throw new AssertionError("子文档缺必需参数必须失败");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL012, failure.code(), "子文档缺必需参数是 PXL012");
                }
            }
        });
        run("v1.params-subdocument-missing-asset-location", new Body() {
            public void run() throws Exception {
                String child = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{\"n\":{\"type\":\"integer\"}},"
                        + "\"palette\":[\"FFFFFFFF\"],\"layers\":[{\"name\":\"base\","
                        + "\"blend\":\"normal\",\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";
                String[] assetMaps = new String[] {
                    "\"blue\":{\"kind\":\"pxl\",\"path\":\"tile.pxl\"},"
                            + "\"red\":{\"kind\":\"pxl\",\"path\":\"tile.pxl\","
                            + "\"params\":{\"n\":1}}",
                    "\"blue\":{\"kind\":\"pxl\",\"path\":\"tile.pxl\","
                            + "\"params\":{\"n\":1}},"
                            + "\"red\":{\"kind\":\"pxl\",\"path\":\"tile.pxl\"}",
                };
                String[] expected = new String[] {"assets.blue.params.n", "assets.red.params.n"};
                for (int index = 0; index < assetMaps.length; index++) {
                    String entry = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                            + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],"
                            + "\"assets\":{" + assetMaps[index] + "},"
                            + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":"
                            + "[{\"op\":\"stamp\",\"asset\":\"blue\",\"x\":0,\"y\":0},"
                            + "{\"op\":\"stamp\",\"asset\":\"red\",\"x\":0,\"y\":0}]}]}";
                    Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                    files.put("entry.pxl", entry.getBytes(UTF8));
                    files.put("tile.pxl", child.getBytes(UTF8));
                    try {
                        PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(files));
                        throw new AssertionError("子文档缺必需参数必须失败");
                    } catch (PxlFormatException failure) {
                        equal(Codes.PXL012, failure.code(), "子文档缺必需参数是 PXL012");
                        contains(failure.getMessage(), expected[index],
                                "缺必需参数的诊断必须定位到 asset 声明");
                    }
                }
            }
        });
        run("v1.public-parser-declaration-counts", new Body() {
            public void run() throws Exception {
                // 没有 params/assets 的合法 v1 文档不受声明数检查影响。
                PxlParser.parse(currentDocument(1, 1, "[\"FFFFFFFF\"]",
                        "[{\"op\":\"fill\",\"slot\":1}]").getBytes(UTF8));
                StringBuilder params = new StringBuilder();
                for (int index = 0; index < 257; index++) {
                    if (index > 0) {
                        params.append(',');
                    }
                    params.append("\"p").append(index)
                            .append("\":{\"type\":\"integer\",\"default\":0}");
                }
                String withParams = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],"
                        + "\"params\":{" + params + "},"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","
                        + "\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";
                try {
                    PxlParser.parse(withParams.getBytes(UTF8));
                    throw new AssertionError("PxlParser.parse must reject 257 params");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL002, failure.code(),
                            "PxlParser.parse 的 257 个默认参数报 PXL002");
                    contains(failure.getMessage(), "257", "PXL002 必须给出声明数");
                }
                // 声明阶段（缺 type 是 PXL001、默认值类型错是 PXL012）优先于阶段 6 的
                // 声明数上限 PXL002：256/257 × {合法, 末项缺 type, 末项 integer default true}。
                for (int count : new int[] {256, 257}) {
                    for (int mode = 0; mode < 3; mode++) {
                        StringBuilder declared = new StringBuilder();
                        for (int index = 0; index < count; index++) {
                            if (index > 0) {
                                declared.append(',');
                            }
                            declared.append("\"p").append(index).append("\":");
                            if (index < count - 1 || mode == 0) {
                                declared.append("{\"type\":\"integer\",\"default\":0}");
                            } else if (mode == 1) {
                                declared.append("{\"default\":0}");
                            } else {
                                declared.append("{\"type\":\"integer\",\"default\":true}");
                            }
                        }
                        String probe = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                                + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],"
                                + "\"params\":{" + declared + "},"
                                + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","
                                + "\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";
                        String expected = mode == 0
                                ? (count == 256 ? null : Codes.PXL002)
                                : (mode == 1 ? Codes.PXL001 : Codes.PXL012);
                        String label = "PxlParser.parse " + count + " params mode " + mode;
                        if (expected == null) {
                            PxlParser.parse(probe.getBytes(UTF8));
                        } else {
                            try {
                                PxlParser.parse(probe.getBytes(UTF8));
                                throw new AssertionError(label + " 必须以 " + expected + " 失败");
                            } catch (PxlFormatException failure) {
                                equal(expected, failure.code(), label);
                            }
                        }
                    }
                }
                StringBuilder assets = new StringBuilder();
                for (int index = 0; index < 4097; index++) {
                    if (index > 0) {
                        assets.append(',');
                    }
                    assets.append("\"a").append(index)
                            .append("\":{\"kind\":\"pxl\",\"path\":\"x.pxl\"}");
                }
                String withAssets = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],"
                        + "\"assets\":{" + assets + "},"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","
                        + "\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";
                try {
                    PxlParser.parse(withAssets.getBytes(UTF8));
                    throw new AssertionError("PxlParser.parse must reject 4097 assets");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL002, failure.code(),
                            "PxlParser.parse 的 4097 个未使用 asset 报 PXL002");
                    contains(failure.getMessage(), "4097", "PXL002 必须给出声明数");
                }
            }
        });
        run("v1.parser-phase-p-priority", new Body() {
            public void run() throws Exception {
                StringBuilder params = new StringBuilder();
                for (int index = 0; index < 257; index++) {
                    if (index > 0) {
                        params.append(',');
                    }
                    params.append("\"p").append(index)
                            .append("\":{\"type\":\"integer\",\"default\":1}");
                }
                String palette = "\"palette\":[\"FFFFFFFF\"],";
                String fill = "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","
                        + "\"ops\":[{\"op\":\"fill\",\"slot\":1}]}]}";
                String head = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{" + params + "},";
                // R19-1：公开 PxlParser.parse 必须走完整的阶段 P（声明/PXL012 先于阶段 6 的
                // 声明数 PXL002 与阶段 5 的网格 token 检查），与 PxlCompiler.compile 一致。
                expectParserAndCompiler(head + "\"palette\":[\"$foo\"]," + fill,
                        Codes.PXL012, "257 params + palette 引用未声明参数");
                expectParserAndCompiler(head + "\"palette\":[\"$p0\"]," + fill,
                        Codes.PXL012, "257 params + palette 引用整数参数");
                expectParserAndCompiler(head + palette
                        + "\"assets\":{\"a\":{\"kind\":\"pxl\",\"path\":\"a.pxl\","
                        + "\"params\":{\"tint\":\"$foo\"}}}," + fill,
                        Codes.PXL012, "257 params + asset 参数映射引用未声明参数");
                expectParserAndCompiler(head + "\"palette\":[\"$foo\"],"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","
                        + "\"ops\":[{\"op\":\"grid\",\"x\":0,\"y\":0,"
                        + "\"grid\":[\"!!!!\",\"!!!!\",\"!!!!\",\"!!!!\"]}]}]}",
                        Codes.PXL012, "257 params + 未声明参引 + 非法 grid token");
                // 非法 grid token 不再是合法字符 Z（大写 Z 在 char 字母表里）：256 个声明
                // 阶段 P/阶段 4 都通过后，阶段 5 的 token 检查必须报 PXL001（不是 PXL005/PXL002）。
                StringBuilder params256 = new StringBuilder();
                for (int index = 0; index < 256; index++) {
                    if (index > 0) {
                        params256.append(',');
                    }
                    params256.append("\"p").append(index)
                            .append("\":{\"type\":\"integer\",\"default\":1}");
                }
                String head256 = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{" + params256 + "},";
                String illegalGrid = palette
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","
                        + "\"ops\":[{\"op\":\"grid\",\"x\":0,\"y\":0,"
                        + "\"grid\":[\"!!!!\",\"!!!!\",\"!!!!\",\"!!!!\"]}]}]}";
                expectParserAndCompiler(head256 + illegalGrid, Codes.PXL001,
                        "256 params + 非法 grid token");
                expectParserAndCompiler(head + illegalGrid, Codes.PXL001,
                        "257 params + 非法 grid token（阶段 5 先于阶段 6 的 PXL002）");
                // R19-2：参引禁令（阶段 P，§11.2 行 3）先于 params 成员/名字语法（行 4）。
                String declarations = "\"params\":{\"n\":{\"type\":\"integer\",\"default\":1}},";
                String valid = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\"," + declarations + palette + fill;
                expectParserAndCompiler(valid, null, "合法控制组");
                expectParserAndCompiler("{\"format\":\"PXL\",\"version\":1,\"width\":1,"
                        + "\"height\":1,\"encoding\":\"char\",\"params\":{"
                        + "\"B\":{\"type\":\"integer\",\"default\":1}}," + palette + fill,
                        Codes.PXL001, "仅非法参数名");
                expectParserAndCompiler("{\"format\":\"PXL\",\"version\":1,\"width\":\"$n\","
                        + "\"height\":1,\"encoding\":\"char\"," + declarations + palette + fill,
                        Codes.PXL012, "仅禁止位置的 width 参引");
                expectParserAndCompiler("{\"format\":\"PXL\",\"version\":1,\"width\":\"$n\","
                        + "\"height\":1,\"encoding\":\"char\",\"params\":{"
                        + "\"n\":{\"type\":\"integer\",\"default\":1},"
                        + "\"B\":{\"type\":\"integer\",\"default\":1}},"
                        + palette + fill, Codes.PXL012, "非法参数名 + width 参引并存");
                expectParserAndCompiler("{\"format\":\"PXL\",\"version\":1,\"width\":\"$n\","
                        + "\"height\":1,\"encoding\":\"char\",\"params\":{"
                        + "\"n\":{\"type\":\"integer\",\"default\":1,\"extra\":true}},"
                        + palette + fill, Codes.PXL012, "多余声明成员 + width 参引并存");
                // 默认值补全后可替换、可渲染；带必填参数的文档在无 bindings 的公开入口报 PXL012。
                String colorRef = "{\"format\":\"PXL\",\"version\":1,\"width\":1,"
                        + "\"height\":1,\"encoding\":\"char\",\"params\":{"
                        + "\"c\":{\"type\":\"color\",\"default\":\"FFFFFFFF\"}},"
                        + "\"palette\":[\"$c\"]," + fill;
                byte[] parsedPixels = PxlParser.parse(colorRef.getBytes(UTF8)).renderRgba();
                equal(4, parsedPixels.length, "默认参数 + 合法参引的渲染长度");
                for (int index = 0; index < 4; index++) {
                    equal(0xFF, parsedPixels[index] & 0xFF, "默认参数 + 合法参引的渲染像素");
                }
                PxlCompiler.Compiled compiled = PxlCompiler.compile("entry.pxl",
                        MemoryAssetResolver.of(mapOfBytes("entry.pxl", colorRef)));
                equal(true, java.util.Arrays.equals(parsedPixels, compiled.renderRgba()),
                        "PxlParser.parse 与 PxlCompiler.compile 渲染一致");
                expectParserAndCompiler("{\"format\":\"PXL\",\"version\":1,\"width\":1,"
                        + "\"height\":1,\"encoding\":\"char\",\"params\":{"
                        + "\"n\":{\"type\":\"integer\"}}," + palette + fill,
                        Codes.PXL012, "必填参数在公开入口无 bindings");
            }
        });
        run("v1.parser-phase-p-lenient-matrix", new Body() {
            public void run() throws Exception {
                String fill = "{\"op\":\"fill\",\"slot\":1}";
                // 前置条件：params 不是对象 → PXL001，先于任何参引扫描。
                expectParserAndCompiler(phaseDocument("null", null, fill, null)
                        .replace("\"width\":1", "\"width\":\"$n\""),
                        Codes.PXL001, "params:null + width 参引");
                expectParserAndCompiler(phaseDocument("[]", null, fill, null)
                        .replace("\"width\":1", "\"width\":\"$n\""),
                        Codes.PXL001, "params:[] + width 参引");
                String bAndN = "{\"n\":{\"type\":\"integer\",\"default\":1},"
                        + "\"B\":{\"type\":\"integer\",\"default\":1}}";
                expectParserAndCompiler(phaseDocument(bAndN, "\"$Invalid\"", fill, null),
                        Codes.PXL012, "非法参数名 + palette 非法参引");
                expectParserAndCompiler(phaseDocument(bAndN, "\"$foo\"", fill, null),
                        Codes.PXL012, "非法参数名 + palette 未声明参引");
                expectParserAndCompiler(phaseDocument(
                        "{\"B\":{\"type\":\"integer\",\"default\":1},"
                                + "\"r\":{\"type\":\"integer\"}}", null, fill, null),
                        Codes.PXL012, "非法参数名 + 缺必需参数");
                expectParserAndCompiler(phaseDocument(
                        "{\"B\":{\"type\":\"integer\",\"default\":1},"
                                + "\"x\":{\"type\":\"integer\",\"default\":true}}",
                        null, fill, null),
                        Codes.PXL012, "非法参数名在前 + 后续 integer default true");
                expectParserAndCompiler(phaseDocument(
                        "{\"x\":{\"type\":\"integer\",\"default\":true},"
                                + "\"B\":{\"type\":\"integer\",\"default\":1}}",
                        null, fill, null),
                        Codes.PXL012, "integer default true 在前 + 非法参数名在后");
                expectParserAndCompiler(phaseDocument(
                        "{\"B\":{\"type\":\"integer\",\"default\":1}}", null, fill, null),
                        Codes.PXL001, "仅非法参数名 B");
                // round-21 P2-2：只有严格形状的声明且无 default 才触发阶段 P 的缺必需参数
                // PXL012；畸形声明（非法名字/多余成员）缺值留给阶段 4 的严格校验报 PXL001。
                expectParserAndCompiler(phaseDocument(
                        "{\"B\":{\"type\":\"integer\"}}", null, fill, null),
                        Codes.PXL001, "非法参数名 B 无默认值 → PXL001");
                expectParserAndCompiler(phaseDocument(
                        "{\"n\":{\"type\":\"integer\",\"extra\":1}}", null, fill, null),
                        Codes.PXL001, "多余声明成员 n 无默认值 → PXL001");
                expectParserAndCompilerMessage(phaseDocument(
                        "{\"a\":{\"type\":\"integer\",\"extra\":1,\"default\":1},"
                                + "\"z\":{\"type\":\"integer\"}}", null, fill, null),
                        Codes.PXL012, "缺少必需参数: \"z\"", "\"a\"",
                        "多余成员带默认值 + 严格必填 z 缺绑定 → PXL012 指向 z");
                expectParserAndCompiler(phaseDocument(
                        "{\"a\":{\"type\":\"integer\",\"extra\":1,\"default\":1},"
                                + "\"z\":{\"type\":\"integer\"},"
                                + "\"n\":{\"type\":\"integer\",\"default\":0}}",
                        null, fill, null).replace("\"width\":1", "\"width\":\"$n\""),
                        Codes.PXL012, "多余成员带默认值 + 严格必填 z + width 禁止位置参引（阶段 P 参引优先）");
                expectParserAndCompiler(phaseDocument(
                        "{\"n\":{\"type\":\"integer\",\"default\":1}}", null, fill, null)
                        .replace("\"width\":1", "\"width\":\"$n\""),
                        Codes.PXL012, "仅 width 禁止位置参引");
                for (int count : new int[] {256, 257}) {
                    for (int mode = 0; mode < 3; mode++) {
                        String expected = mode == 0 ? (count == 256 ? null : Codes.PXL002)
                                : (mode == 1 ? Codes.PXL001 : Codes.PXL012);
                        expectParserAndCompiler(phaseDocument(
                                phaseNumberedParams(count, mode), null, fill, null),
                                expected, count + " params mode " + mode);
                    }
                }
                StringBuilder assets = new StringBuilder("{");
                for (int index = 0; index < 4097; index++) {
                    if (index > 0) {
                        assets.append(',');
                    }
                    assets.append("\"a").append(index)
                            .append("\":{\"kind\":\"pxl\",\"path\":\"x.pxl\"}");
                }
                assets.append('}');
                expectParserAndCompiler(phaseDocument(null, null, fill, assets.toString()),
                        Codes.PXL002, "4097 unused assets");
                expectParserAndCompiler(phaseDocument(
                        "{\"n\":{\"type\":\"integer\",\"default\":1}}", null, fill, null),
                        null, "合法控制组");
            }
        });
        run("v1.parser-external-asset-stamps", new Body() {
            public void run() throws Exception {
                String parameterized = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],"
                        + "\"params\":{\"pick\":{\"type\":\"asset\",\"default\":\"a\"}},"
                        + "\"assets\":{\"a\":{\"kind\":\"png\",\"path\":\"a.png\"}},"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","
                        + "\"ops\":[{\"op\":\"stamp\",\"x\":0,\"y\":0,\"asset\":\"$pick\"}]}]}";
                try {
                    PxlParser.parse(parameterized.getBytes(UTF8));
                    throw new AssertionError("PxlParser.parse 不得为外部资产文档返回 Renderer");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL009, failure.code(), "PxlParser 外部资产引用必须 PXL009");
                    contains(failure.getMessage(), "asset resolver",
                            "PXL009 必须说明 PxlParser 没有 asset resolver");
                    contains(failure.getMessage(), "PxlCompiler",
                            "PXL009 必须指引使用 PxlCompiler");
                }
                String literal = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],"
                        + "\"assets\":{\"a\":{\"kind\":\"png\",\"path\":\"a.png\"}},"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","
                        + "\"ops\":[{\"op\":\"stamp\",\"x\":0,\"y\":0,\"asset\":\"a\"}]}]}";
                try {
                    PxlParser.parse(literal.getBytes(UTF8));
                    throw new AssertionError("字面 asset stamp 也不得从 PxlParser 返回 Renderer");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL009, failure.code(), "字面外部资产引用必须 PXL009");
                }
                // 自包含的默认 color/integer 参数文档：parser 与 compiler 逐字节一致。
                String selfContained = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"
                        + "\"encoding\":\"char\",\"params\":{"
                        + "\"c\":{\"type\":\"color\",\"default\":\"FFFFFFFF\"},"
                        + "\"n\":{\"type\":\"integer\",\"default\":0}},"
                        + "\"palette\":[\"$c\"],"
                        + "\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","
                        + "\"ops\":[{\"op\":\"pixel\",\"x\":\"$n\",\"y\":\"$n\",\"slot\":1}]}]}";
                byte[] parsedPixels = PxlParser.parse(selfContained.getBytes(UTF8)).renderRgba();
                PxlCompiler.Compiled compiled = PxlCompiler.compile("entry.pxl",
                        MemoryAssetResolver.of(mapOfBytes("entry.pxl", selfContained)));
                equal(true, java.util.Arrays.equals(parsedPixels, compiled.renderRgba()),
                        "自包含参数文档 parser/compiler 渲染一致");
                equal(4, compiled.renderRgba().length, "1×1 渲染长度");
                // 带真实 PNG 资产根：PxlCompiler 必须能编译同一份参数化外部资产文档并渲染。
                java.nio.file.Path root = java.nio.file.Files.createTempDirectory("texel-asset-stamp");
                try {
                    java.nio.file.Files.write(root.resolve("entry.pxl"), parameterized.getBytes(UTF8));
                    byte[] png = PngEncoder.encode(1, 1,
                            new byte[] {(byte) 0xFF, 0, 0, (byte) 0xFF});
                    java.nio.file.Files.write(root.resolve("a.png"), png);
                    PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl",
                            FileAssetResolver.rootedAt(root));
                    byte[] rgba = out.renderRgba();
                    equal(4, rgba.length, "外部资产 stamp 渲染长度");
                    equal(0xFF, rgba[0] & 0xFF, "stamp 像素 R");
                    equal(0x00, rgba[1] & 0xFF, "stamp 像素 G");
                    equal(0x00, rgba[2] & 0xFF, "stamp 像素 B");
                    equal(0xFF, rgba[3] & 0xFF, "stamp 像素 A");
                } finally {
                    deleteQuietly(root);
                }
            }
        });
    }

    // ------------------------------------------------------------ 分派与阶段缺口

    private static void versionGateAndGaps() {
        run("v1.unsupported-subdocument", new Body() {
            public void run() throws Exception {
                String entry = v1Document(1, 1,
                        "{\"future\":{\"kind\":\"pxl\",\"path\":\"f.pxl\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"future\",\"x\":0,\"y\":0}]");
                String future = "{\"format\":\"PXL\",\"version\":2}";
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", entry.getBytes(UTF8));
                files.put("f.pxl", future.getBytes(UTF8));
                try {
                    PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(files));
                    throw new AssertionError("version 2 的子文档必须被拒绝");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL007, failure.code(), "不支持的版本是 PXL007");
                }
            }
        });
        run("v1.stamp-png-asset", new Body() {
            public void run() throws Exception {
                // 用**生产编码器**造一张 2x2 PNG，再让 v1 的 png asset 引用它：
                // 这样既测到了解码路径，也测到了 PNG asset 的放置语义（与 sprite stamp 一致）。
                byte[] rgba = new byte[] {
                    (byte) 0xFF, 0, 0, (byte) 0xFF,   0, (byte) 0xFF, 0, (byte) 0xFF,
                    0, 0, (byte) 0xFF, (byte) 0xFF,   (byte) 0xFF, (byte) 0xFF, (byte) 0xFF, (byte) 0xFF,
                };
                byte[] png = PngEncoder.encode(2, 2, rgba);
                String entry = v1Document(2, 2,
                        "{\"img\":{\"kind\":\"png\",\"path\":\"art/tile.png\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"img\",\"x\":0,\"y\":0}]");
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", entry.getBytes(UTF8));
                files.put("art/tile.png", png);
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(files));
                assertPixel(out.renderRgba(), 2, 0, 0, 0xFF, 0x00, 0x00, 0xFF);
                assertPixel(out.renderRgba(), 2, 1, 0, 0x00, 0xFF, 0x00, 0xFF);
                assertPixel(out.renderRgba(), 2, 0, 1, 0x00, 0x00, 0xFF, 0xFF);
                assertPixel(out.renderRgba(), 2, 1, 1, 0xFF, 0xFF, 0xFF, 0xFF);
                // 清单里 png 依赖的 kind 必须是 png（增量构建按它分类）。
                boolean sawPng = false;
                for (PxlCompiler.Dependency item : out.dependencies()) {
                    if ("art/tile.png".equals(item.logicalPath())) {
                        sawPng = "png".equals(item.kind());
                    }
                }
                equal(Boolean.TRUE, Boolean.valueOf(sawPng), "清单里应有 kind=png 的依赖行");
            }
        });
        run("v1.png-asset-with-non-png-bytes", new Body() {
            public void run() throws Exception {
                String entry = v1Document(1, 1,
                        "{\"img\":{\"kind\":\"png\",\"path\":\"bad.png\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"img\",\"x\":0,\"y\":0}]");
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", entry.getBytes(UTF8));
                files.put("bad.png", new byte[] {1, 2, 3, 4, 5, 6, 7, 8, 9});
                try {
                    PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(files));
                    throw new AssertionError("非法 PNG 必须被拒绝");
                } catch (PxlFormatException failure) {
                    // 规范 §11.1：声明的 kind 与实际字节不符（这里连 PNG 签名都没有）归 PXL009；
                    // 有签名但结构非法才归 PXL006。这条原先写的是 PXL006，与 Python 侧相反
                    // （审查 R4-03），规范补了那句之后两侧同码。
                    equal(Codes.PXL009, failure.code(), "不是 PNG 的字节是 PXL009");
                }
            }
        });
        run("current.rejects-undeclared-asset-stamp", new Body() {
            public void run() throws Exception {
                String document = "{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,"

                        + "\"encoding\":\"char\",\"layers\":[{\"name\":\"base\",\"blend\":\"normal\","

                        + "\"ops\":[{\"op\":\"stamp\",\"asset\":\"x\",\"x\":0,\"y\":0}]}]}";
                try {
                    PxlParser.parse(document.getBytes(UTF8));
                    throw new AssertionError("undeclared asset stamp must be rejected");
                } catch (PxlFormatException failure) {
                    equal(Codes.PXL005, failure.code(), "undeclared asset stamp is PXL005");
                }
            }
        });
    }

// ------------------------------------------------------------ 两相位预算门禁（§11.2 / §10.2）

    /**
     * 审查 N-01..N-05 的门禁：预算必须在**依赖图解析完之后**统一判（R2 先于 R4），
     * 只有单文档的格式边界先于会话累计（65 MiB 是 PXL002 不是 PXL011），
     * 且判预算必须早于光栅化（R4 先于"写像素"）。
     */
    private static void twoPhaseBudgets() {
        run("v1.nodes-over-limit-is-pxl011", new Body() {
            public void run() throws Exception {
                // 4097 个唯一渲染节点 > 4096（§10.2）。入口 1 + 4096 个 1x1 子文档。
                PxlFormatException failure = expectCompileFailure("entry.pxl",
                        nodeFanOut(PxlCompiler.MAX_NODES, false), Codes.PXL011, "节点数超限");
                contains(failure.getMessage(), "唯一渲染节点数", "PXL011 必须说明是哪一项预算");
                contains(failure.getMessage(), "引用链:", "PXL011 必须带引用链（§9.3）");
            }
        });
        run("v1.nodes-over-limit-with-missing-dependency", new Body() {
            public void run() throws Exception {
                // §11.2：R2（依赖可解析）先于 R4（会话预算）。节点数会先越过上限，但缺失依赖
                // 在 ASCII 序里排在后面（zz），所以"先记满、后报缺"才是对的：报 PXL009。
                expectCompileFailure("entry.pxl", nodeFanOut(PxlCompiler.MAX_NODES, true),
                        Codes.PXL009, "缺失依赖必须压过节点数超限");
            }
        });
        run("v1.files-over-limit-is-pxl011", new Body() {
            public void run() throws Exception {
                // 唯一实际源文件 8194 > 8192（§10.2）。用 png 叶节点：PNG 只计文件、不建渲染节点
                // （§10.4 第 1 条），否则这条会先撞节点数上限，测不到文件数预算。
                PxlFormatException failure = expectCompileFailure("entry.pxl",
                        pngFanOut(false), Codes.PXL011, "文件数超限");
                contains(failure.getMessage(), "唯一实际源文件数", "PXL011 必须说明是哪一项预算");
                contains(failure.getMessage(), "引用链:", "PXL011 必须带引用链（§9.3）");
            }
        });
        run("v1.files-over-limit-with-missing-dependency", new Body() {
            public void run() throws Exception {
                expectCompileFailure("entry.pxl", pngFanOut(true),
                        Codes.PXL009, "缺失依赖必须压过文件数超限");
            }
        });
        run("v1.bytes-over-limit-is-pxl011", new Body() {
            public void run() throws Exception {
                // 累计 PXL 字节按**唯一文件**计（§10.2）：64 份 1.1 MiB 的链 = 70.4 MiB > 64 MiB。
                PxlFormatException failure = expectCompileFailure("entry.pxl",
                        byteChain(64, 1100 * 1024, false), Codes.PXL011, "累计字节超限");
                contains(failure.getMessage(), "累计 PXL UTF-8 字节数", "PXL011 必须说明是哪一项预算");
                contains(failure.getMessage(), "引用链:", "PXL011 必须带引用链（§9.3）");
            }
        });
        run("v1.bytes-over-limit-with-missing-dependency", new Body() {
            public void run() throws Exception {
                expectCompileFailure("entry.pxl", byteChain(64, 1100 * 1024, true),
                        Codes.PXL009, "缺失依赖必须压过累计字节超限");
            }
        });
        run("v1.single-document-65mib-is-pxl002", new Body() {
            public void run() throws Exception {
                // §5.0.2：**单文档** 64 MiB 是格式边界 → PXL002。PXL011 只用于会话累计，
                // 把这一条报成 PXL011 就是把"这一份文档不合法"说成"这次编译太大"。
                byte[] huge = padded(currentDocument(1, 1, "[\"FFFFFFFF\"]",
                        "[{\"op\":\"fill\",\"slot\":1}]"), 65 * 1024 * 1024);
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", huge);
                expectCompileFailure("entry.pxl", files, Codes.PXL002, "单文档 65 MiB 是 PXL002");
            }
        });
        run("v1.global-raster-over-limit-is-pxl011", new Body() {
            public void run() throws Exception {
                // 全局光栅工作 401 × 2^22 = 1681915904（子文档 fill 2^22 + 入口 400 次 stamp
                // 各 2^22）> 2^24。判据两条：码是 PXL011，且**在光栅化之前**拒绝（见下）。
                long started = System.nanoTime();
                PxlFormatException failure = expectCompileFailure("entry.pxl",
                        rasterHeavy(400), Codes.PXL011, "全局光栅超限");
                long elapsedMs = (System.nanoTime() - started) / 1000000L;
                System.out.println("[GATE] v1.global-raster-over-limit 判定耗时=" + elapsedMs
                        + "ms（若光栅化先发生，本例要写 1681915904 个像素；修前实测 200 次 stamp 是"
                        + " 1173ms、400 次约 2.3s）");
                contains(failure.getMessage(), "1681915904", "PXL011 必须报出算出来的工作量");
                contains(failure.getMessage(), "引用链:", "PXL011 必须带引用链（§9.3）");
                // 相位 A 只做解析与算术；同样的输入若先把像素画出来再判，耗时在秒级。
                // 实测：修后 1ms，修前 1173ms（200 次）/ 约 2.3s（400 次）。阈值取 500ms：
                // 比修后的实测值松 500 倍，又比修前的实测值紧 2.3 倍以上，两头都不脆。
                if (elapsedMs >= 500L) {
                    throw new AssertionError("预算判定用了 " + elapsedMs + "ms：光栅化发生在预算之前"
                            + "（§11.2：R4 必须先于光栅化）");
                }
            }
        });
    }

    /**
     * 入口 + {@code children} 个互不相同的 1x1 子文档，入口把它们各 stamp 一次。
     *
     * <p>缺失依赖放在**最后一个子文档**里而不是入口：每文档 {@code assets} 声明数上限是 4096
     * （§10.1），往入口再塞一个就变成 PXL002，测不到预算。放在最深处的子文档还有个好处——
     * 此时所有文件/节点/字节都已经记满了，正是"计数器先越过上限、随后才撞上缺失依赖"的顺序。
     */
    private static Map<String, byte[]> nodeFanOut(int children, boolean withMissing) {
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        String leaf = currentDocument(1, 1, "[\"112233FF\"]", "[{\"op\":\"fill\",\"slot\":1}]");
        StringBuilder assets = new StringBuilder();
        StringBuilder ops = new StringBuilder();
        for (int index = 0; index < children; index++) {
            String name = "d" + pad4(index);
            boolean last = index == children - 1;
            files.put(name + ".pxl", last && withMissing
                    ? v1Document(1, 1, "{\"zz\":{\"kind\":\"pxl\",\"path\":\"gone.pxl\"}}",
                            "[{\"op\":\"fill\",\"slot\":1},"
                                    + "{\"op\":\"stamp\",\"asset\":\"zz\",\"x\":0,\"y\":0}]")
                            .getBytes(UTF8)
                    : leaf.getBytes(UTF8));
            if (index > 0) {
                assets.append(',');
                ops.append(',');
            }
            assets.append("\"a").append(name).append("\":{\"kind\":\"pxl\",\"path\":\"")
                    .append(name).append(".pxl\"}");
            ops.append("{\"op\":\"stamp\",\"asset\":\"a").append(name).append("\",\"x\":0,\"y\":0}");
        }
        files.put("entry.pxl", v1Document(1, 1, "{" + assets + "}", "[" + ops + "]").getBytes(UTF8));
        return files;
    }

    /**
     * 唯一 PNG 叶节点总数够 {@code MAX_FILES + 1} 组文件，但每文档 {@code assets} 声明数必须
     * ≤ 4096（§10.1），所以拆成三份文档：entry → mid0 → mid1。PNG 只计文件、不建渲染节点
     * （§10.4 第 1 条），于是节点数仍是 3，测到的确实是**文件数**预算。
     *
     * <p>缺失依赖放在最深处的 mid1 里：那时文件数早已越过上限。
     */
    private static Map<String, byte[]> pngFanOut(boolean withMissing) {
        byte[] png = PngEncoder.encode(1, 1, new byte[] {(byte) 0xFF, 0, 0, (byte) 0xFF});
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        String[] names = {"mid0.pxl", "mid1.pxl"};
        int perDocument = 4095;
        int counter = 0;
        for (int document = 0; document < names.length + 1; document++) {
            StringBuilder assets = new StringBuilder();
            StringBuilder ops = new StringBuilder();
            if (document < names.length) {
                for (int index = 0; index < perDocument; index++) {
                    String name = "p" + pad4(counter) + ".png";
                    counter++;
                    files.put(name, png);
                    if (assets.length() > 0) {
                        assets.append(',');
                        ops.append(',');
                    }
                    assets.append("\"a").append(name.substring(0, name.length() - 4))
                            .append("\":{\"kind\":\"png\",\"path\":\"").append(name).append("\"}");
                    ops.append("{\"op\":\"stamp\",\"asset\":\"a")
                            .append(name.substring(0, name.length() - 4))
                            .append("\",\"x\":0,\"y\":0}");
                }
                if (assets.length() > 0) {
                    assets.append(',');
                    ops.append(',');
                }
                assets.append("\"next\":{\"kind\":\"pxl\",\"path\":\"").append(names[document])
                        .append("\"}");
                ops.append("{\"op\":\"stamp\",\"asset\":\"next\",\"x\":0,\"y\":0}");
                files.put(document == 0 ? "entry.pxl" : names[document - 1],
                        v1Document(1, 1, "{" + assets + "}", "[" + ops + "]").getBytes(UTF8));
            } else {
                String leaf = currentDocument(1, 1, "[\"FFFFFFFF\"]",
                        "[{\"op\":\"fill\",\"slot\":1}]");
                files.put(names[names.length - 1], withMissing
                        ? v1Document(1, 1, "{\"zz\":{\"kind\":\"png\",\"path\":\"gone.png\"}}",
                                "[{\"op\":\"fill\",\"slot\":1},"
                                        + "{\"op\":\"stamp\",\"asset\":\"zz\",\"x\":0,\"y\":0}]")
                                .getBytes(UTF8)
                        : leaf.getBytes(UTF8));
            }
        }
        return files;
    }

    /**
     * 一条 {@code depth} 层的链，每份文档都填充到 {@code bytes} 字节（尾部空白，合法 JSON）。
     *
     * <p>尾部空白是刻意的：累计字节按**原始字节数**算（§10.2），而 JSON 允许对象之后有空白，
     * 于是"文档很小、字节很大"这种组合可以被精确构造出来。
     */
    private static Map<String, byte[]> byteChain(int depth, int bytes, boolean withMissing) {
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        for (int index = 0; index < depth; index++) {
            String name = index == 0 ? "entry.pxl" : "p" + index + ".pxl";
            StringBuilder assets = new StringBuilder();
            StringBuilder ops = new StringBuilder();
            if (index == depth - 1) {
                // 链尾：只有一个 fill，不再引用别的文档。
                files.put(name, padded(v1Document(1, 1, "{}", "[{\"op\":\"fill\",\"slot\":1}]"),
                        bytes));
                continue;
            }
            String child = "p" + (index + 1) + ".pxl";
            assets.append("\"c\":{\"kind\":\"pxl\",\"path\":\"").append(child).append("\"}");
            ops.append("{\"op\":\"stamp\",\"asset\":\"c\",\"x\":0,\"y\":0}");
            if (index == 0) {
                appendMissing(files, assets, ops, withMissing, "pxl");
            }
            files.put(name, padded(v1Document(1, 1, "{" + assets + "}", "[" + ops + "]"), bytes));
        }
        return files;
    }

    /**
     * 一份 2048x2048 的子文档 + 入口 {@code stamps} 次全幅 stamp。
     *
     * <p>次数刻意取大：判据要能区分"预算先于光栅化"与"光栅化之后再判"。修的代码在相位 A 只
     * 做算术（毫秒级），坏的代码会真的画完 {@code stamps × 2^22} 次像素写入。5 次只有 243ms、
     * 与 0ms 拉不开量级；200 次是 8.4e8 次写入（实测约 8s），两者相差三个数量级，阈值才不脆。
     */
    private static Map<String, byte[]> rasterHeavy(int stamps) {
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        files.put("big.pxl", currentDocument(2048, 2048, "[\"FFFFFFFF\"]",
                "[{\"op\":\"fill\",\"slot\":1}]").getBytes(UTF8));
        StringBuilder ops = new StringBuilder();
        for (int index = 0; index < stamps; index++) {
            if (index > 0) {
                ops.append(',');
            }
            ops.append("{\"op\":\"stamp\",\"asset\":\"big\",\"x\":0,\"y\":0}");
        }
        files.put("entry.pxl", v1Document(2048, 2048,
                "{\"big\":{\"kind\":\"pxl\",\"path\":\"big.pxl\"}}", "[" + ops + "]").getBytes(UTF8));
        return files;
    }

    private static void appendMissing(Map<String, byte[]> files, StringBuilder assets,
            StringBuilder ops, boolean withMissing, String kind) {
        if (!withMissing) {
            return;
        }
        // 名字以 z 开头：按 asset 名 ASCII 升序排在最后，于是"计数器先越过上限、随后才撞上
        // 缺失依赖"这条最刁钻的顺序被真的构造出来。
        if (assets.length() > 0) {
            assets.append(',');
            ops.append(',');
        }
        assets.append("\"zz\":{\"kind\":\"").append(kind).append("\",\"path\":\"gone."
                + ("png".equals(kind) ? "png" : "pxl") + "\"}");
        ops.append("{\"op\":\"stamp\",\"asset\":\"zz\",\"x\":0,\"y\":0}");
    }

    private static byte[] padded(String document, int totalBytes) {
        byte[] base = document.getBytes(UTF8);
        if (base.length >= totalBytes) {
            return base;
        }
        byte[] out = new byte[totalBytes];
        System.arraycopy(base, 0, out, 0, base.length);
        for (int index = base.length; index < totalBytes; index++) {
            out[index] = ' ';
        }
        return out;
    }

    private static String pad4(int value) {
        StringBuilder out = new StringBuilder();
        out.append(value);
        while (out.length() < 4) {
            out.insert(0, '0');
        }
        return out.toString();
    }

    private static PxlFormatException expectCompileFailure(String entry, Map<String, byte[]> files,
            String code, String what) {
        try {
            PxlCompiler.compile(entry, MemoryAssetResolver.of(files));
            throw new AssertionError(what + "：期望 " + code + "，实际编译成功");
        } catch (PxlFormatException failure) {
            equal(code, failure.code(), what);
            return failure;
        }
    }

    private static void contains(String text, String needle, String what) {
        if (text == null || text.indexOf(needle) < 0) {
            throw new AssertionError(what + "：消息里没有 \"" + needle + "\"，实际: " + text);
        }
    }

// ------------------------------------------------------------ 逻辑路径相对声明文档（§7 / F07）

    /**
     * R1 的逃逸判定必须相对**声明该引用的文档**，而不是相对 asset root。
     *
     * <p>F07：parts/a.pxl 里的 ../shared/b.pxl 是合法的（结果 shared/b.pxl），按 root 规范化会
     * 弹出根、把它误判成 PXL008，于是与 Python 侧分叉。
     */
    private static void nestedRelativePaths() {
        run("v1.nested-parent-reference-is-legal", new Body() {
            public void run() throws Exception {
                String leaf = currentDocument(2, 2, "[\"FF0000FF\",\"00FF00FF\"]",
                        "[{\"op\":\"grid\",\"x\":0,\"y\":0,\"grid\":[\"01\",\"10\"]}]");
                String mid = v1Document(2, 2,
                        "{\"b\":{\"kind\":\"pxl\",\"path\":\"../shared/b.pxl\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"b\",\"x\":0,\"y\":0}]");
                String entry = v1Document(2, 2,
                        "{\"a\":{\"kind\":\"pxl\",\"path\":\"parts/a.pxl\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"a\",\"x\":0,\"y\":0}]");
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", entry.getBytes(UTF8));
                files.put("parts/a.pxl", mid.getBytes(UTF8));
                files.put("shared/b.pxl", leaf.getBytes(UTF8));
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl",
                        MemoryAssetResolver.of(files));
                byte[] rgba = out.renderRgba();
                assertPixel(rgba, 2, 0, 0, 0xFF, 0x00, 0x00, 0xFF);
                assertPixel(rgba, 2, 1, 0, 0x00, 0xFF, 0x00, 0xFF);
                assertPixel(rgba, 2, 0, 1, 0x00, 0xFF, 0x00, 0xFF);
                assertPixel(rgba, 2, 1, 1, 0xFF, 0x00, 0x00, 0xFF);
                // 清单里必须是**解析后**的逻辑路径（shared/b.pxl），不能留着 ../shared/b.pxl。
                StringBuilder paths = new StringBuilder();
                for (PxlCompiler.Dependency item : out.dependencies()) {
                    if (paths.length() > 0) {
                        paths.append(", ");
                    }
                    paths.append(item.logicalPath());
                }
                equal("entry.pxl, parts/a.pxl, shared/b.pxl", paths.toString(), "清单里的依赖路径");
            }
        });
        run("v1.nested-escape-is-pxl008", new Body() {
            public void run() throws Exception {
                // 同一份排版，但 ../../ 从 parts/ 出发仍然弹出根 -> PXL008。
                // 而且这条声明**没有被选中**（没有 stamp）：§9.1 要求未选中的声明也过路径校验。
                String mid = v1Document(1, 1,
                        "{\"b\":{\"kind\":\"pxl\",\"path\":\"../../outside/b.pxl\"}}",
                        "[{\"op\":\"fill\",\"slot\":1}]");
                String entry = v1Document(1, 1,
                        "{\"a\":{\"kind\":\"pxl\",\"path\":\"parts/a.pxl\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"a\",\"x\":0,\"y\":0}]");
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", entry.getBytes(UTF8));
                files.put("parts/a.pxl", mid.getBytes(UTF8));
                PxlFormatException failure = expectCompileFailure("entry.pxl", files, Codes.PXL008,
                        "相对声明文档的逃逸仍是 PXL008");
                contains(failure.getMessage(), "逃逸", "应当是逃逸而非语法错");
            }
        });
    }

    // ------------------------------------------------------------ 工具

    /** 期望编译失败并给出指定错误码（字节夹具版）。 */
    private static void expectCompileBytes(String entry, Map<String, byte[]> files, String code,
            String what) {
        try {
            PxlCompiler.compile(entry, MemoryAssetResolver.of(files));
            throw new AssertionError(what + "：期望 " + code + "，实际编译成功");
        } catch (PxlFormatException failure) {
            equal(code, failure.code(), what);
        }
    }

    private static Map<String, byte[]> mapOfBytes(String key, String text) {
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        files.put(key, text.getBytes(UTF8));
        return files;
    }

    private static Map<String, String> mapOf(String key, String text) {
        Map<String, String> files = new LinkedHashMap<String, String>();
        files.put(key, text);
        return files;
    }

    private static String currentDocument(int width, int height, String palette, String ops) {
        return "{\"format\":\"PXL\",\"version\":1,\"width\":" + width + ",\"height\":" + height
                + ",\"encoding\":\"char\",\"palette\":" + palette + ",\"layers\":[{\"name\":\"base\","
                + "\"blend\":\"normal\",\"ops\":" + ops + "}]}";
    }

    private static String v1Document(int width, int height, String assets, String ops) {
        return "{\"format\":\"PXL\",\"version\":1,\"width\":" + width + ",\"height\":" + height
                + ",\"encoding\":\"char\",\"palette\":[\"FFFFFFFF\"],\"assets\":" + assets
                + ",\"layers\":[{\"name\":\"base\","
                + "\"blend\":\"normal\",\"ops\":" + ops + "}]}";
    }

    private static void expectCompile(String entryId, Map<String, String> files, String code,
            String what) throws PxlFormatException {
        Map<String, byte[]> raw = new LinkedHashMap<String, byte[]>();
        for (Map.Entry<String, String> item : files.entrySet()) {
            raw.put(item.getKey(), item.getValue().getBytes(UTF8));
        }
        try {
            PxlCompiler.compile(entryId, MemoryAssetResolver.of(raw));
            throw new AssertionError(what + "：应当失败却没有");
        } catch (PxlFormatException failure) {
            equal(code, failure.code(), what);
        }
    }

    /** 同一份文档在公开 PxlParser.parse 与 PxlCompiler.compile 上必须给出同一个码。 */
    private static void expectParserAndCompiler(String document, String code, String what)
            throws PxlFormatException {
        if (code == null) {
            PxlParser.parse(document.getBytes(UTF8));
            PxlCompiler.compile("entry.pxl", MemoryAssetResolver.of(mapOfBytes("entry.pxl", document)));
            return;
        }
        try {
            PxlParser.parse(document.getBytes(UTF8));
            throw new AssertionError(what + "：PxlParser.parse 应当失败却没有");
        } catch (PxlFormatException failure) {
            equal(code, failure.code(), what + "（PxlParser.parse）：" + failure.getMessage());
        }
        expectCompile("entry.pxl", mapOf("entry.pxl", document), code,
                what + "（PxlCompiler.compile）");
    }

    /** 同 expectParserAndCompiler，并校验失败消息包含 needle、不包含 forbidden。 */
    private static void expectParserAndCompilerMessage(String document, String code,
            String needle, String forbidden, String what) throws PxlFormatException {
        try {
            PxlParser.parse(document.getBytes(UTF8));
            throw new AssertionError(what + "：PxlParser.parse 应当失败却没有");
        } catch (PxlFormatException failure) {
            equal(code, failure.code(), what + "（PxlParser.parse）：" + failure.getMessage());
            contains(failure.getMessage(), needle, what + "（PxlParser.parse 消息）");
            if (forbidden != null && failure.getMessage().indexOf(forbidden) >= 0) {
                throw new AssertionError(what + "：消息不应包含 \"" + forbidden + "\"，实际: "
                        + failure.getMessage());
            }
        }
        PxlFormatException compiled = expectCompileFailure("entry.pxl",
                mapOfBytes("entry.pxl", document), code, what + "（PxlCompiler.compile）");
        contains(compiled.getMessage(), needle, what + "（PxlCompiler.compile 消息）");
        if (forbidden != null && compiled.getMessage().indexOf(forbidden) >= 0) {
            throw new AssertionError(what + "：消息不应包含 \"" + forbidden + "\"，实际: "
                    + compiled.getMessage());
        }
    }

    /** 构造 1×1 char 探针文档；params/assets 为 null 表示不写该成员。 */
    private static String phaseDocument(String params, String palette, String ops, String assets) {
        StringBuilder out = new StringBuilder();
        out.append("{\"format\":\"PXL\",\"version\":1,\"width\":1,\"height\":1,\"encoding\":\"char\",")
                .append("\"palette\":[").append(palette == null ? "\"FFFFFFFF\"" : palette)
                .append("],");
        if (params != null) {
            out.append("\"params\":").append(params).append(',');
        }
        if (assets != null) {
            out.append("\"assets\":").append(assets).append(',');
        }
        out.append("\"layers\":[{\"name\":\"base\",\"blend\":\"normal\",\"ops\":[")
                .append(ops).append("]}]}");
        return out.toString();
    }

    /** 编号参数：mode 0 合法、1 末项缺 type、2 末项 integer default true。 */
    private static String phaseNumberedParams(int count, int mode) {
        StringBuilder params = new StringBuilder("{");
        for (int index = 0; index < count; index++) {
            if (index > 0) {
                params.append(',');
            }
            params.append("\"p").append(index).append("\":");
            if (index < count - 1 || mode == 0) {
                params.append("{\"type\":\"integer\",\"default\":1}");
            } else if (mode == 1) {
                params.append("{\"default\":0}");
            } else {
                params.append("{\"type\":\"integer\",\"default\":true}");
            }
        }
        return params.append('}').toString();
    }

    private static void assertPixel(byte[] rgba, int width, int x, int y,
            int r, int g, int b, int a) {
        int offset = (y * width + x) * 4;
        equal(r, rgba[offset] & 0xff, "像素 (" + x + "," + y + ") 的 R");
        equal(g, rgba[offset + 1] & 0xff, "像素 (" + x + "," + y + ") 的 G");
        equal(b, rgba[offset + 2] & 0xff, "像素 (" + x + "," + y + ") 的 B");
        equal(a, rgba[offset + 3] & 0xff, "像素 (" + x + "," + y + ") 的 A");
    }

    private static void expectOk(final String input, final String expected) {
        run("logical.ok " + input, new Body() {
            public void run() throws Exception {
                equal(expected, LogicalPath.normalize(input), "规范化 " + input);
            }
        });
    }

    private static void expectCode(final String code, final String input, final String what) {
        run("logical.reject " + input, new Body() {
            public void run() throws Exception {
                try {
                    LogicalPath.normalize(input);
                    throw new AssertionError(what + "：应当失败却没有");
                } catch (PxlFormatException failure) {
                    equal(code, failure.code(), what);
                }
            }
        });
    }

    private static void equal(Object expected, Object actual, String what) {
        if (expected == null ? actual != null : !expected.equals(actual)) {
            throw new AssertionError(what + "：期望 " + expected + "，实际 " + actual);
        }
    }

    private interface Body {
        void run() throws Exception;
    }

    /**
     * 平台相关的跳过**只允许**这两条：名单或总数一变就红。
     *
     * <p>为什么需要不变量（DSv4 round7）：SKIPPED 通道只让跳过可打印，但 SKIPPED&gt;0 仍然
     * exit 0；CI 里 grep "COMPILER_UNITS=68" 会把「66 跑 + 2 跳过」和「68 全跑」混为一谈。
     * 断言 executed + SKIPPED == 总数，并限定跳过名单，才让这个数字可信。
     */
    private static final int EXPECTED_TOTAL = 88;

    private static final java.util.Set<String> ALLOWED_SKIPS =
            new java.util.HashSet<String>(java.util.Arrays.asList(
                    "v1.resolver-follows-final-symlink",
                    "v1.resolver-rejects-symlink-escape",
                    "v1.resolver-case-alias-chain",
                    "v1.resolver-case-sibling-fallback",
                    "v1.resolver-dotted-directory-junction-escape",
                    "v1.resolver-dotted-directory-conservative-refusal",
                    "v1.resolver-windows-trailing-dot",
                    "v1.conflict-source-uses-read-host-path"));

    private static void run(String name, Body body) {
        executed++;
        try {
            body.run();
        } catch (Skip skip) {
            executed--;
            SKIPPED.add(name + " -> " + skip.getMessage());
        } catch (AssertionError failure) {
            FAILURES.add(name + " → " + failure.getMessage());
        } catch (Exception failure) {
            StackTraceElement[] frames = failure.getStackTrace();
            String where = frames.length == 0 ? "?" : frames[0].toString();
            FAILURES.add(name + " → 异常 " + failure + " @ " + where);
        }
    }

    // ------------------------------------------------------------ 第四轮：预算口径 / 引用链 / 解码缓存 / 别名

    private static void roundFour() {
        run("v1.same-pxl-many-asset-names-is-legal", new Body() {
            public void run() throws Exception {
                // §10.2 的"唯一实际源文件数"按**唯一文件**计，不按读取次数：两份子文档各声明
                // 4096 个 asset 名、全部指向同一个 tile.pxl，读取 8195 次、唯一文件只有 4 个。
                // 按读取次数计会误报 PXL011（审查 R3-01）。
                //
                // 为什么 target 是 **.pxl** 而不是 .png：本轮给 PNG 加了解码缓存，同一个 PNG 路径
                // 在一次会话里只会被 read 一次，于是"按读取次数计"与"按唯一文件计"在 PNG 上恰好
                // 相等——用 PNG 做 target 时这条门禁对计数口径**不敏感**（审查 R4-01 实测：退掉
                // R3-01 的守卫它仍全绿）。PXL 没有读取缓存（loadGraph 的 read 发生在节点缓存
                // 检查之前），换成 .pxl 后按读取次数计会立刻误报 PXL011，门禁才咬得住。
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl",
                        MemoryAssetResolver.of(samePxlManyNames()));
                equal(4, out.dependencies().size(), "唯一实际源文件应是 4");
                assertPixel(out.renderRgba(), 1, 0, 0, 0xFF, 0x00, 0x00, 0xFF);
            }
        });
        run("v1.budget-table-order-nodes-before-files", new Body() {
            public void run() throws Exception {
                // §11.2 阶段 R4 的表内顺序：节点数在文件数之前。两项同时越界时，消息里必须是
                // 表内第一项（审查 PM5：交换两者顺序原先没有任何门禁）。
                PxlFormatException failure = expectCompileFailure("entry.pxl",
                        nodesAndFilesOverLimit(), Codes.PXL011, "节点数与文件数同时越界");
                contains(failure.getMessage(), "唯一渲染节点数", "必须报表内第一项（节点数）");
            }
        });
        run("v1.propagated-unknown-op-carries-chain", new Body() {
            public void run() throws Exception {
                // §9.3：被引用文档原样传播上来的码也要带「入口 -> … -> 失败文件」。
                PxlFormatException failure = expectCompileFailure("entry.pxl",
                        nestedBrokenDocument("{\"op\":\"bogus\",\"x\":0,\"y\":0}"), Codes.PXL004,
                        "三层嵌套的未知 op");
                equal("entry.pxl -> parts/a.pxl -> parts/deep/b.pxl", failure.chain(), "三层的链");
                contains(failure.getMessage(), "parts/deep/b.pxl", "消息里必须出现失败文件");
            }
        });
        run("v1.propagated-reference-error-carries-chain", new Body() {
            public void run() throws Exception {
                PxlFormatException failure = expectCompileFailure("entry.pxl",
                        nestedBrokenDocument("{\"op\":\"fill\",\"slot\":2}"), Codes.PXL005,
                        "三层嵌套的 slot 越界");
                equal("entry.pxl -> parts/a.pxl -> parts/deep/b.pxl", failure.chain(), "三层的链");
            }
        });
        run("v1.png-read-once-per-unique-file", new Body() {
            public void run() throws Exception {
                // 同一张 2048x2048 的 PNG 被 60 个节点各 stamp 一次：预算全合法（唯一像素
                // 2^22 <= 2^24），但没有解码缓存时峰值要 60 x 16 MiB（审查 R3-03，-Xmx1g 先 OOM）。
                //
                // 观测方式（审查 R4-07：生产 core 不携带测试埋点）：解码缓存挡住了**读取**，
                // 所以"同一 PNG 只被读一次"与"只被解码一次"是同一件事，用计数 resolver 从
                // 测试侧观测即可；命中缓存后 resolve 只发生一次，退掉缓存则为 60 次。
                CountingResolver resolver = new CountingResolver(manyNodesOnePng(60));
                PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl", resolver);
                equal(1, resolver.count("big.png"), "同一 PNG 必须只被读（=解码）一次");
                equal(1, out.width(), "画布宽度");
            }
        });
        run("v1.png-pixel-budget-stops-decoding", new Body() {
            public void run() throws Exception {
                // 前 4 张恰好用完预算。第 5 张只有合法的 IHDR，读取后超限，不应尝试解码。
                // 第 6 张的 IHDR CRC 错误，超限后连头部也不应解析（§11.2）。
                Map<String, byte[]> files = manyDistinctPngs(6, 4);
                String lastPath = "art/p0005.png";
                byte[] badHeader = files.get(lastPath).clone();
                badHeader[badHeader.length - 1] ^= 1;
                files.put(lastPath, badHeader);
                PxlFormatException failure = expectCompileFailure("entry.pxl",
                        files, Codes.PXL011, "超限后不再解析 PNG 头部");
                contains(failure.getMessage(), "累计 PNG 解码像素数", "必须是像素预算");
                contains(failure.getMessage(), "20971520", "只累计前 5 张 2048 x 2048");

                files.put(lastPath, new byte[0]);
                expectCompileFailure("entry.pxl", files, Codes.PXL009, "超限后仍须检查 PNG 签名");
            }
        });
        run("v1.asset-stamp-area-only-in-session-budget", new Body() {
            public void run() throws Exception {
                // 规范 §10.1：asset stamp 的写入面积**不计入**单文档 2^22，只按 §10.3 计入会话
                // 全局光栅（尺寸要等 R2 才知道，单文档预算属阶段 6；审查要求把它写成明文）。
                // 构造：画布 2048^2（恰好等于单文档面积上限）、本文档自身 op 工作为 0（只有 stamp），
                //   2048^2 x 4 次 = 16,777,216；1024^2 x 1 次 = 1,048,576；合计 17,825,792 > 2^24。
                // 面积若被算进单文档就会先报 PXL002 —— 所以"报 PXL011 且数字是 17825792"
                // 同时钉住"只进会话"与"两个不同尺寸各自按自己的面积求和"。
                byte[] bigPng = PngEncoder.encode(2048, 2048, new byte[2048 * 2048 * 4]);
                byte[] smallPng = PngEncoder.encode(1024, 1024, new byte[1024 * 1024 * 4]);
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("big.png", bigPng);
                files.put("small.png", smallPng);
                StringBuilder ops = new StringBuilder();
                for (int index = 0; index < 4; index++) {
                    if (index > 0) {
                        ops.append(',');
                    }
                    ops.append("{\"op\":\"stamp\",\"asset\":\"big\",\"x\":0,\"y\":0}");
                }
                ops.append(",{\"op\":\"stamp\",\"asset\":\"small\",\"x\":0,\"y\":0}");
                files.put("entry.pxl", v1Document(2048, 2048,
                        "{\"big\":{\"kind\":\"png\",\"path\":\"big.png\"},"
                                + "\"small\":{\"kind\":\"png\",\"path\":\"small.png\"}}",
                        "[" + ops + "]").getBytes(UTF8));
                PxlFormatException failure = expectCompileFailure("entry.pxl", files, Codes.PXL011,
                        "asset stamp 的会话光栅超限");
                contains(failure.getMessage(), "全局光栅工作", "必须是会话光栅那一项");
                contains(failure.getMessage(), "17825792", "两个尺寸各自按面积求和");
            }
        });
        run("v1.png-asset-kind-mismatch-is-pxl009", new Body() {
            public void run() throws Exception {
                // 规范 §11.1：声明的 kind 与实际字节不符 → PXL009；有签名但结构非法 → PXL006。
                // 这条钉住两个码的边界（审查 R4-03：Java 曾在第一类上报 PXL006，与 Python 相反）。
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", stampPngDocument("art/tile.png").getBytes(UTF8));
                files.put("art/tile.png", "这不是 PNG".getBytes(UTF8));
                PxlFormatException failure = expectCompileFailure("entry.pxl", files, Codes.PXL009,
                        "声明为 png 但字节不是 PNG");
                equal("entry.pxl -> art/tile.png", failure.chain(), "失败文件是那张 png");
                files.put("art/tile.png", new byte[0]);
                expectCompileFailure("entry.pxl", files, Codes.PXL009, "零字节的 png asset");
                // 对照：签名正确但结构非法（只有 IHDR）→ PXL006，不是 PXL009。
                files.put("art/tile.png", ihdrOnlyPng(1, 1));
                expectCompileFailure("entry.pxl", files, Codes.PXL006, "有签名但缺 IDAT/IEND");
            }
        });
        run("v1.conflict-source-uses-read-host-path", new Body() {
            public void run() throws Exception {
                // R9-3: the resolver reads paint.pxl. through an extended path; conflict
                // detection must use that host path instead of rebuilding a plain path
                // that Windows folds onto the paint.pxl sibling.
                if (!System.getProperty("os.name", "").toLowerCase(java.util.Locale.ROOT)
                        .startsWith("windows")) {
                    skipped("trailing-dot leaf files only exist on Windows NTFS");
                }
                java.nio.file.Path root = java.nio.file.Files.createTempDirectory("texel-dotted-alias");
                try {
                    String doc = currentDocument(1, 1, "[\"FF0000FF\"]", "[{\"op\":\"fill\",\"slot\":1}]");
                    java.nio.file.Files.write(root.resolve("entry.pxl"),
                            v1Document(1, 1, "{\"a\":{\"kind\":\"pxl\",\"path\":\"paint.pxl.\"}}",
                                    "[{\"op\":\"stamp\",\"asset\":\"a\",\"x\":0,\"y\":0}]")
                                    .getBytes(UTF8));
                    java.io.File dotted = new java.io.File(
                            "\\\\?\\" + root.toString() + "\\paint.pxl.");
                    java.io.FileOutputStream stream = new java.io.FileOutputStream(dotted);
                    try {
                        stream.write(doc.getBytes(UTF8));
                    } finally {
                        stream.close();
                    }
                    java.nio.file.Files.write(root.resolve("paint.pxl"),
                            currentDocument(1, 1, "[\"0000FFFF\"]", "[{\"op\":\"fill\",\"slot\":1}]")
                                    .getBytes(UTF8));
                    PxlCompiler.Compiled compiled = PxlCompiler.compile("entry.pxl",
                            FileAssetResolver.rootedAt(root));
                    String sibling = root.resolve("paint.pxl").toString();
                    equal(null, PxlCompiler.conflictingSource(sibling, root.toFile(),
                            compiled.dependencies()),
                            "输出到无点兄弟不得误报 CLI002（那会破坏可重复构建）");
                    equal("paint.pxl.", PxlCompiler.conflictingSource(
                            "\\\\?\\" + root.toString() + "\\paint.pxl.", root.toFile(),
                            compiled.dependencies()),
                            "输出到真实带点源必须仍判冲突");
                } finally {
                    // 尾点文件要用扩展前缀删；NIO walk 会折到无点兄弟。
                    new java.io.File("\\\\?\\" + root.toString() + "\\paint.pxl.").delete();
                    deleteQuietly(root);
                }
            }
        });
        run("v1.output-alias-covers-dependencies", new Body() {
            public void run() throws Exception {
                // PRD §13.2 CLI002：输出目标不得与**任何被读的源文件**别名冲突。只挡入口时，
                // -o 指向被引用的素材会把它静默改写成 PNG（审查 R3-04）。
                java.nio.file.Path root = java.nio.file.Files.createTempDirectory("texel-alias");
                try {
                    java.nio.file.Path parts = root.resolve("parts");
                    java.nio.file.Files.createDirectories(parts);
                    java.nio.file.Files.write(root.resolve("entry.pxl"),
                            v1Document(1, 1, "{\"a\":{\"kind\":\"pxl\",\"path\":\"parts/blade.pxl\"}}",
                                    "[{\"op\":\"stamp\",\"asset\":\"a\",\"x\":0,\"y\":0}]")
                                    .getBytes(UTF8));
                    java.nio.file.Files.write(parts.resolve("blade.pxl"),
                            currentDocument(1, 1, "[\"112233FF\"]", "[{\"op\":\"fill\",\"slot\":1}]")
                                    .getBytes(UTF8));
                    PxlCompiler.Compiled out = PxlCompiler.compile("entry.pxl",
                            FileAssetResolver.rootedAt(root));
                    java.io.File base = root.toFile();
                    equal("parts/blade.pxl", PxlCompiler.conflictingSource(
                            parts.resolve("blade.pxl").toString(), base, out.dependencies()),
                            "依赖必须被挡住");
                    equal("entry.pxl", PxlCompiler.conflictingSource(
                            root.resolve("entry.pxl").toString(), base, out.dependencies()),
                            "入口同样必须被挡住");
                    equal(null, PxlCompiler.conflictingSource(
                            root.resolve("out.png").toString(), base, out.dependencies()),
                            "无关的输出路径不得误报");
                } finally {
                    deleteQuietly(root);
                }
            }
        });
        run("v1.ct2-trns-before-plte-is-pxl006", new Body() {
            public void run() throws Exception {
                // §8.5：tRNS 存在时 PLTE 必须更早。色彩类型 3 的等价用例会先被"ct3 必须有
                // PLTE"抓住（语料 neg-png-trns-before-plte 就是 ct3），所以 ct2 这条支路
                // 一直没有门禁（审查 PM6）。
                Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
                files.put("entry.pxl", v1Document(1, 1,
                        "{\"img\":{\"kind\":\"png\",\"path\":\"art/tile.png\"}}",
                        "[{\"op\":\"stamp\",\"asset\":\"img\",\"x\":0,\"y\":0}]").getBytes(UTF8));
                files.put("art/tile.png", ct2TrnsBeforePltePng());
                PxlFormatException failure = expectCompileFailure("entry.pxl", files, Codes.PXL006,
                        "ct2 的 tRNS 早于 PLTE");
                equal("entry.pxl -> art/tile.png", failure.chain(), "失败文件是那张 png");
            }
        });
    }

    /** 两份子文档各 4096 个 asset 名，全部指向同一个 tile.pxl：唯一文件 4、读取 8195。 */
    private static Map<String, byte[]> samePxlManyNames() {
        byte[] tile = currentDocument(1, 1, "[\"FF0000FF\"]", "[{\"op\":\"fill\",\"slot\":1}]")
                .getBytes(UTF8);
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        files.put("tile.pxl", tile);
        StringBuilder entryAssets = new StringBuilder();
        StringBuilder entryOps = new StringBuilder();
        for (int child = 1; child <= 2; child++) {
            StringBuilder assets = new StringBuilder();
            StringBuilder ops = new StringBuilder();
            for (int index = 0; index < 4096; index++) {
                String name = "a" + pad4(index);
                if (index > 0) {
                    assets.append(',');
                    ops.append(',');
                }
                assets.append('"').append(name).append("\":{\"kind\":\"pxl\",\"path\":\"tile.pxl\"}");
                ops.append("{\"op\":\"stamp\",\"asset\":\"").append(name)
                        .append("\",\"x\":0,\"y\":0}");
            }
            files.put("c" + child + ".pxl",
                    v1Document(1, 1, "{" + assets + "}", "[" + ops + "]").getBytes(UTF8));
            if (child > 1) {
                entryAssets.append(',');
                entryOps.append(',');
            }
            entryAssets.append("\"c").append(child).append("\":{\"kind\":\"pxl\",\"path\":\"c")
                    .append(child).append(".pxl\"}");
            entryOps.append("{\"op\":\"stamp\",\"asset\":\"c").append(child)
                    .append("\",\"x\":0,\"y\":0}");
        }
        files.put("entry.pxl", v1Document(1, 1, "{" + entryAssets + "}", "[" + entryOps + "]")
                .getBytes(UTF8));
        return files;
    }

    /** {@code total} 张互不相同的 2048x2048 PNG；前 {@code complete} 张完整，其余只到 IHDR。 */
    private static Map<String, byte[]> manyDistinctPngs(int total, int complete) {
        byte[] rgba = new byte[2048 * 2048 * 4];
        byte[] full = PngEncoder.encode(2048, 2048, rgba);
        byte[] headerOnly = ihdrOnlyPng(2048, 2048);
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        StringBuilder assets = new StringBuilder();
        StringBuilder ops = new StringBuilder();
        for (int index = 0; index < total; index++) {
            String name = "p" + pad4(index);
            String path = "art/p" + pad4(index) + ".png";
            files.put(path, index < complete ? full : headerOnly);
            if (index > 0) {
                assets.append(',');
                ops.append(',');
            }
            assets.append('"').append(name).append("\":{\"kind\":\"png\",\"path\":\"")
                    .append(path).append("\"}");
            ops.append("{\"op\":\"stamp\",\"asset\":\"").append(name)
                    .append("\",\"x\":0,\"y\":0}");
        }
        files.put("entry.pxl", v1Document(1, 1, "{" + assets + "}", "[" + ops + "]")
                .getBytes(UTF8));
        return files;
    }

    /** 只有 签名 + IHDR 的 PNG（其后没有 IDAT/IEND）：读头部合法，解码必报 PXL006。 */
    private static byte[] ihdrOnlyPng(int width, int height) {
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        byte[] signature = {(byte) 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        out.write(signature, 0, signature.length);
        byte[] ihdr = {
            (byte) (width >>> 24), (byte) (width >>> 16), (byte) (width >>> 8), (byte) width,
            (byte) (height >>> 24), (byte) (height >>> 16), (byte) (height >>> 8), (byte) height,
            8,
            0,
            0,
            0,
            0,
        };
        writeChunk(out, "IHDR", ihdr);
        return out.toByteArray();
    }

    /** 计数 resolver：同一逻辑路径被 resolve 几次（门禁从测试侧观测缓存，生产 core 不埋点）。 */
    private static final class CountingResolver implements AssetResolver {

        private final Map<String, byte[]> files;
        private final Map<String, Integer> counts = new LinkedHashMap<String, Integer>();

        CountingResolver(Map<String, byte[]> files) {
            this.files = files;
        }

        public Result resolve(String logicalPath) {
            Integer previous = counts.get(logicalPath);
            counts.put(logicalPath, previous == null ? 1 : previous + 1);
            byte[] content = files.get(logicalPath);
            if (content == null) {
                return Result.of(Status.MISSING);
            }
            return Result.ok(content);
        }

        int count(String logicalPath) {
            Integer value = counts.get(logicalPath);
            return value == null ? 0 : value;
        }
    }

    /** 节点数 4097 > 4096 且唯一文件 8193 > 8192：用来钉 R4 的表内顺序。 */
    private static Map<String, byte[]> nodesAndFilesOverLimit() {
        byte[] png = PngEncoder.encode(1, 1, new byte[] {(byte) 0xFF, 0, 0, (byte) 0xFF});
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        StringBuilder entryAssets = new StringBuilder();
        StringBuilder entryOps = new StringBuilder();
        for (int index = 0; index < PxlCompiler.MAX_NODES; index++) {
            String name = "d" + pad4(index);
            String left = name + "x.png";
            String right = name + "y.png";
            files.put(left, png);
            files.put(right, png);
            StringBuilder assets = new StringBuilder();
            assets.append("\"p\":{\"kind\":\"png\",\"path\":\"").append(left).append("\"},");
            assets.append("\"q\":{\"kind\":\"png\",\"path\":\"").append(right).append("\"}");
            files.put(name + ".pxl", v1Document(1, 1, "{" + assets + "}",
                    "[{\"op\":\"stamp\",\"asset\":\"p\",\"x\":0,\"y\":0},"
                            + "{\"op\":\"stamp\",\"asset\":\"q\",\"x\":0,\"y\":0}]").getBytes(UTF8));
            if (index > 0) {
                entryAssets.append(',');
                entryOps.append(',');
            }
            entryAssets.append("\"a").append(name).append("\":{\"kind\":\"pxl\",\"path\":\"")
                    .append(name).append(".pxl\"}");
            entryOps.append("{\"op\":\"stamp\",\"asset\":\"a").append(name)
                    .append("\",\"x\":0,\"y\":0}");
        }
        files.put("entry.pxl", v1Document(1, 1, "{" + entryAssets + "}", "[" + entryOps + "]")
                .getBytes(UTF8));
        return files;
    }

    /** entry -> parts/a.pxl -> parts/deep/b.pxl，最内层带一条坏 op。 */
    private static Map<String, byte[]> nestedBrokenDocument(String innerOp) {
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        files.put("entry.pxl", v1Document(1, 1,
                "{\"a\":{\"kind\":\"pxl\",\"path\":\"parts/a.pxl\"}}",
                "[{\"op\":\"stamp\",\"asset\":\"a\",\"x\":0,\"y\":0}]").getBytes(UTF8));
        files.put("parts/a.pxl", v1Document(1, 1,
                "{\"b\":{\"kind\":\"pxl\",\"path\":\"deep/b.pxl\"}}",
                "[{\"op\":\"stamp\",\"asset\":\"b\",\"x\":0,\"y\":0}]").getBytes(UTF8));
        files.put("parts/deep/b.pxl",
                v1Document(1, 1, "{}", "[" + innerOp + "]").getBytes(UTF8));
        return files;
    }

    /** 60 个节点各 stamp 同一张 2048x2048 的 PNG；唯一像素 2^22，预算全合法。 */
    private static Map<String, byte[]> manyNodesOnePng(int nodes) {
        byte[] rgba = new byte[2048 * 2048 * 4];
        byte[] png = PngEncoder.encode(2048, 2048, rgba);
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        files.put("big.png", png);
        StringBuilder entryAssets = new StringBuilder();
        StringBuilder entryOps = new StringBuilder();
        for (int index = 0; index < nodes; index++) {
            String name = "n" + pad4(index);
            files.put(name + ".pxl", v1Document(1, 1,
                    "{\"big\":{\"kind\":\"png\",\"path\":\"big.png\"}}",
                    "[{\"op\":\"stamp\",\"asset\":\"big\",\"x\":0,\"y\":0}]").getBytes(UTF8));
            if (index > 0) {
                entryAssets.append(',');
                entryOps.append(',');
            }
            entryAssets.append("\"a").append(name).append("\":{\"kind\":\"pxl\",\"path\":\"")
                    .append(name).append(".pxl\"}");
            entryOps.append("{\"op\":\"stamp\",\"asset\":\"a").append(name)
                    .append("\",\"x\":0,\"y\":0}");
        }
        files.put("entry.pxl", v1Document(1, 1, "{" + entryAssets + "}", "[" + entryOps + "]")
                .getBytes(UTF8));
        return files;
    }

    /** 1x1、色彩类型 2（RGB）、chunk 顺序 IHDR, tRNS, PLTE, IDAT, IEND —— 必须 PXL006。 */
    private static byte[] ct2TrnsBeforePltePng() {
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
        byte[] signature = {(byte) 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        out.write(signature, 0, signature.length);
        byte[] ihdr = {
            0, 0, 0, 1,
            0, 0, 0, 1,
            8,
            2,
            0,
            0,
            0,
        };
        writeChunk(out, "IHDR", ihdr);
        writeChunk(out, "tRNS", new byte[6]);
        writeChunk(out, "PLTE", new byte[] {0, 0, 0});
        java.util.zip.Deflater deflater = new java.util.zip.Deflater();
        byte[] row = {0, 1, 2, 3};
        deflater.setInput(row);
        deflater.finish();
        byte[] buffer = new byte[64];
        int length = deflater.deflate(buffer);
        deflater.end();
        byte[] idat = new byte[length];
        System.arraycopy(buffer, 0, idat, 0, length);
        writeChunk(out, "IDAT", idat);
        writeChunk(out, "IEND", new byte[0]);
        return out.toByteArray();
    }

    private static void writeChunk(java.io.ByteArrayOutputStream out, String type, byte[] payload) {
        out.write((payload.length >>> 24) & 0xFF);
        out.write((payload.length >>> 16) & 0xFF);
        out.write((payload.length >>> 8) & 0xFF);
        out.write(payload.length & 0xFF);
        byte[] kind = type.getBytes(UTF8);
        out.write(kind, 0, kind.length);
        out.write(payload, 0, payload.length);
        java.util.zip.CRC32 crc = new java.util.zip.CRC32();
        crc.update(kind);
        crc.update(payload);
        long value = crc.getValue();
        out.write((int) ((value >>> 24) & 0xFF));
        out.write((int) ((value >>> 16) & 0xFF));
        out.write((int) ((value >>> 8) & 0xFF));
        out.write((int) (value & 0xFF));
    }

    private static void deleteQuietly(java.nio.file.Path root) {
        try {
            java.util.List<java.nio.file.Path> paths =
                    new java.util.ArrayList<java.nio.file.Path>();
            java.nio.file.Files.walk(root).forEach(paths::add);
            java.util.Collections.reverse(paths);
            for (java.nio.file.Path path : paths) {
                java.nio.file.Files.deleteIfExists(path);
            }
        } catch (java.io.IOException ignored) {
            // 临时目录清不掉不影响判定。
        } catch (java.io.UncheckedIOException ignored) {
            // 同上。
        }
    }

// ------------------------------------------------------------ 第五轮：mirror 面积 / 假门禁

    /**
     * G-02：会话全局光栅必须把 **mirror** 的写入面积算进去。
     *
     * <p>mirror 的面积在 {@code fromW/fromH}（目标侧面积与 from 同尺寸），而它的 {@code w/h}
     * 从来不被赋值——按 {@code op.w/op.h} 算会恒得 0，于是"只由 mirror 组成的超预算图"在
     * 会话光栅里完全不计数，Java 直接编译成功并真的写掉几亿个像素。Python 侧一直是
     * {@code fromW/fromH}，所以这条同时是对齐门禁。
     */
    private static void mirrorRasterWork() {
        run("v1.mirror-only-session-raster-is-pxl011", new Body() {
            public void run() throws Exception {
                // 5 份 2048² 纯 mirror 文档：mirror 5 x 2^22 = 20,971,520，加 4 次 stamp
                // 4 x 2^22 = 16,777,216，合计 37,748,736 > 2^24。
                // 把 mirror 算成 0 时总数恰好是 16,777,216（== 上限，不超），于是编译成功 -> 这条会红。
                PxlFormatException failure = expectCompileFailure("entry.pxl",
                        mirrorChain(5), Codes.PXL011, "mirror-only 的会话超限");
                contains(failure.getMessage(), "37748736", "工作量必须是相位 A 算出来的那个数");
            }
        });
        run("v1.mirror-raster-matches-python-fixture", new Body() {
            public void run() throws Exception {
                // 与 Python 侧 tests/test_python_compiler.py 的 raster_heavy() **同一份形状**
                // （4 份 2048² 的 mirror + stamp）：两侧报的工作量必须逐位相同。
                PxlFormatException failure = expectCompileFailure("entry.pxl",
                        mirrorChain(4), Codes.PXL011, "4 份 mirror 链");
                contains(failure.getMessage(), "29360128", "与 Python 侧同一个数");
            }
        });
        run("v1.ref-depth-message-reports-actual-depth", new Body() {
            public void run() throws Exception {
                // 深度消息印的是**实际走到的层数**（在进入第 65 篇之前停），并明写"更深的层
                // 未被读取"——否则 66 / 70 篇的链都会打"深度 65"，读者会把它误当成链长
                // （审查 R4-04）。深度必须 fail-fast 才符合 §10.4「进入更深一层之前判」，
                // 所以输入链的真实长度本就不可知；这里钉的是措辞不再冒充链长。
                for (int depth = 65; depth <= 66; depth++) {
                    PxlFormatException failure = expectCompileFailure("entry.pxl", chain(depth),
                            Codes.PXL011, depth + " 层越界");
                    contains(failure.getMessage(), "深度 65",
                            depth + " 层链：停在第 65 篇");
                    contains(failure.getMessage(), "拒绝再进入第 65 篇",
                            depth + " 层链：必须说明停在哪儿");
                    contains(failure.getMessage(), "更深的层未被读取",
                            depth + " 层链：不得让人把 65 读成链长");
                }
            }
        });
    }

    /** {@code docs} 份 2048x2048 文档的链，每份只有一条全幅 mirror（flipX）+ 一次子文档 stamp。 */
    private static Map<String, byte[]> mirrorChain(int docs) {
        Map<String, byte[]> files = new LinkedHashMap<String, byte[]>();
        String mirror = "{\"op\":\"mirror\",\"flipX\":true,\"from\":{\"x\":0,\"y\":0,"
                + "\"w\":2048,\"h\":2048},\"to\":{\"x\":0,\"y\":0}}";
        String[] names = new String[docs];
        for (int index = 0; index < docs; index++) {
            names[index] = index == 0 ? "entry.pxl" : "p" + index + ".pxl";
        }
        for (int index = 0; index < docs; index++) {
            if (index == docs - 1) {
                files.put(names[index], v1Document(2048, 2048, "{}", "[" + mirror + "]")
                        .getBytes(UTF8));
                continue;
            }
            files.put(names[index], v1Document(2048, 2048,
                    "{\"next\":{\"kind\":\"pxl\",\"path\":\"" + names[index + 1] + "\"}}",
                    "[" + mirror + ",{\"op\":\"stamp\",\"asset\":\"next\",\"x\":0,\"y\":0}]")
                    .getBytes(UTF8));
        }
        return files;
    }

    private static void report() {
        // 不变量必须**先**判、再打印 summary：否则 CI 里 grep "FAILURES=0" 会把
        // 「总数不符但 FAILURES 还没加上」读成绿（DSv4 round8 P2-1）。
        for (String skip : SKIPPED) {
            String name = skip.contains(" -> ") ? skip.substring(0, skip.indexOf(" -> ")) : skip;
            if (!ALLOWED_SKIPS.contains(name)) {
                FAILURES.add("非白名单跳过: " + name);
            }
        }
        if (executed + SKIPPED.size() != EXPECTED_TOTAL) {
            FAILURES.add("用例总数 " + (executed + SKIPPED.size()) + " != " + EXPECTED_TOTAL);
        }
        System.out.println("COMPILER_UNITS=" + executed + " SKIPPED=" + SKIPPED.size()
                + " FAILURES=" + FAILURES.size());
        for (String skip : SKIPPED) {
            System.out.println("  SKIP " + skip);
        }
        for (String failure : FAILURES) {
            System.out.println("  FAIL " + failure);
        }
        if (!FAILURES.isEmpty()) {
            System.out.println("COMPILER UNIT TESTS FAILED");
            System.exit(1);
        }
        System.out.println("COMPILER UNIT TESTS OK");
    }
}
