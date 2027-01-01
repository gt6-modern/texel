package io.github.texel.core;

import java.io.IOException;
import java.io.UncheckedIOException;
import java.io.File;
import java.io.FileInputStream;
import java.nio.file.NoSuchFileException;
import java.nio.file.NotDirectoryException;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;

/**
 * 标准文件系统 resolver（规范 v1 §8.4）：把逻辑路径解析成 asset root 下的真实文件。
 *
 * <p>它是**安全边界**，不是路径拼接工具。四条硬要求逐条实现：
 * <ol>
 *   <li>逐段校验实际拼写：在大小写不敏感的文件系统上，{@code Parts/Blade.pxl} 不得命中
 *       {@code parts/blade.pxl}（用目录列举 + 精确比较，不靠 {@code File.exists}）；</li>
 *   <li>真实路径必须仍在 root 下，且用**路径段关系**判断（{@code Path.startsWith} 是段级比较，
 *       不是字符串前缀——{@code /a/bc} 不会被当成 {@code /a/b} 的子路径）；</li>
 *   <li>拒绝经 symlink / junction 逃出 root 的目标（对真实路径再判一次）；</li>
 *   <li>不搜索备用目录、不读环境变量、不联网。</li>
 * </ol>
 *
 * <p>缺失与拼写不符必须**分开**报告：前者 {@code PXL009}，后者 {@code PXL008}。
 */
public final class FileAssetResolver implements AssetResolver {

    private static final boolean WINDOWS = System.getProperty("os.name", "")
            .toLowerCase(java.util.Locale.ROOT).startsWith("windows");
    private static final String VERBATIM_PREFIX = "\\\\?\\";

    private final Path root;

    private FileAssetResolver(Path root) {
        this.root = root;
    }

    /**
     * 以 {@code root} 为 asset root 构造 resolver。
     *
     * @throws IOException root 不存在或不是目录
     */
    public static FileAssetResolver rootedAt(Path root) throws IOException {
        if (root == null) {
            throw new NullPointerException("root");
        }
        String rootText = root.toString();
        if (isWindowsDefault(root) && (rootText.startsWith(VERBATIM_PREFIX)
                || rootText.startsWith("//?/"))) {
            // 调用方已经给了 \\?\ 逐字形式：原样保留，不能再去规范化（会削掉末尾的点）。
            if (!new File(rootText).isDirectory()) {
                throw new IOException("asset root 不是目录: " + root);
            }
            return new FileAssetResolver(root);
        }
        Path absolute = root.toAbsolutePath().normalize();
        if (needsExtended(absolute)) {
            // 末尾带点的 root 不能走普通 Win32 规范化（会削掉点），只能用扩展路径判目录。
            if (!extendedFile(absolute).isDirectory()) {
                throw new IOException("asset root 不是目录: " + absolute);
            }
            return new FileAssetResolver(absolute);
        }
        if (!Files.isDirectory(absolute)) {
            throw new IOException("asset root 不是目录: " + absolute);
        }
        return new FileAssetResolver(absolute.toRealPath());
    }

    /** asset root 的真实路径（已展开重解析点）。 */
    public Path root() {
        return root;
    }

    @Override
    public Result resolve(String logicalPath) {
        return resolve(logicalPath, null);
    }

    @Override
    public Result resolve(String logicalPath, String expectedKind) {
        if (logicalPath == null || logicalPath.isEmpty()) {
            throw new NullPointerException("logicalPath");
        }
        return resolveFrom(root, logicalPath.split("/"), 0, false, expectedKind,
                new java.util.HashMap<SearchKey, Status>());
    }

    /**
     * 带记忆的入口：把失败（MISSING / ESCAPE）的子树搜索按「目录身份 + 剩余路径起点」记下，
     * 同一目录经不同大小写别名再次到达时直接复用，避免歧义分支沿别名指数级重复搜索
     * （契约 2）。成功分支直接返回，不缓存；包含/逃逸检查每次进入前照常执行。
     *
     * <p>用显式栈迭代 DFS（round-17 F1）：旧实现每级歧义段递归两次（精确分支 + 折叠兄弟），
     * 4085 字节的合法逻辑路径在 -Xss1m 下即可 StackOverflowError。帧只在进入时取一次
     * 记忆键；单候选推进不重新取键、不压新帧，因此记忆粒度与递归版本完全一致。
     */
    private Result resolveFrom(Path start, String[] segments, int startIndex, boolean foldedAny,
                               String expectedKind, java.util.Map<SearchKey, Status> memo) {
        List<Frame> stack = new ArrayList<Frame>();
        stack.add(new Frame(start, startIndex, foldedAny));
        Result pending = null;
        while (!stack.isEmpty()) {
            Frame frame = stack.get(stack.size() - 1);

            if (!frame.entered) {
                frame.entered = true;
                if (frame.index < segments.length) {
                    Object identity = directoryKey(frame.current);
                    if (identity != null) {
                        frame.key = new SearchKey(identity, frame.index);
                        Status remembered = memo.get(frame.key);
                        if (remembered != null) {
                            pending = Result.of(remembered);
                            stack.remove(stack.size() - 1);
                            continue;
                        }
                    }
                } else {
                    // 末段之后的叶子帧：不取目录身份、不进记忆表，直接读文件。
                    pending = resolveLeaf(frame.current, frame.folded, expectedKind);
                    stack.remove(stack.size() - 1);
                    continue;
                }
            }

            if (pending != null) {
                Result child = pending;
                pending = null;
                Status status = child.status();
                if (status == Status.OK || status == Status.CASE_MISMATCH
                        || status == Status.TOO_LARGE) {
                    // 成功/拼写不符/超限立刻终止整次搜索；祖先帧也不落记忆表。
                    return child;
                }
                if (status == Status.ESCAPE) {
                    frame.escaped = true;
                }
                // MISSING 或 ESCAPE：继续试下一个候选。
            }

            while (true) {
                if (frame.index >= segments.length) {
                    pending = resolveLeaf(frame.current, frame.folded, expectedKind);
                    remember(frame, pending, memo);
                    stack.remove(stack.size() - 1);
                    break;
                }
                if (frame.candidates == null) {
                    String segment = segments[frame.index];
                    if (segment.isEmpty() || ".".equals(segment) || "..".equals(segment)) {
                        pending = Result.of(Status.ESCAPE);
                        remember(frame, pending, memo);
                        stack.remove(stack.size() - 1);
                        break;
                    }
                    if (needsExtended(frame.current)) {
                        // F47-02：要进入的目录本身需要扩展拼写（如 root/junction. 或 root/safe.），
                        // java.base 无法可靠验证这类目录的完整后代链（Files.find 只能看一层
                        // isOther，之后的 NIO 访问会落到无点兄弟）；在列举之前就拒绝，避免经由
                        // 会跟随 junction 的 File.list() 枚举 root 外目录，也避免结果因目标名字
                        // 是否存在而在 ESCAPE / MISSING 之间摇摆。
                        pending = Result.of(Status.ESCAPE);
                        remember(frame, pending, memo);
                        stack.remove(stack.size() - 1);
                        break;
                    }
                    // 每段只列一次目录：精确项（若有）排第一且不折叠；随后是**全部**仅大小写折叠
                    // 命中的兄弟项（按 list() 的排序）。精确分支在后续段走不通时，仍要继续试折叠
                    // 兄弟项——否则 root/parts/（空目录）与 root/Parts/blade.pxl 并存时会把
                    // CASE_MISMATCH 误报成 MISSING（与 C++ resolver 对齐）。
                    List<String> children = list(frame.current);
                    boolean hasExact = false;
                    for (String child : children) {
                        if (child.equals(segment)) {
                            hasExact = true;
                            break;
                        }
                    }
                    List<String> candidates = new ArrayList<String>();
                    if (hasExact) {
                        candidates.add(segment);
                    }
                    for (String child : children) {
                        if (!child.equals(segment) && AsciiFold.equalsIgnoreCase(child, segment)) {
                            candidates.add(child);
                        }
                    }
                    if (candidates.isEmpty()) {
                        pending = Result.of(Status.MISSING);
                        remember(frame, pending, memo);
                        stack.remove(stack.size() - 1);
                        break;
                    }
                    if (candidates.size() == 1) {
                        boolean isFolded = !hasExact;
                        Path next = frame.current.resolve(candidates.get(0));
                        if (escapesRoot(next)) {
                            pending = Result.of(Status.ESCAPE);
                            remember(frame, pending, memo);
                            stack.remove(stack.size() - 1);
                            break;
                        }
                        frame.current = next;
                        frame.folded = frame.folded || isFolded;
                        frame.index++;
                        continue;
                    }
                    frame.candidates = candidates;
                    frame.hasExact = hasExact;
                    frame.pos = 0;
                    frame.escaped = false;
                }

                if (frame.pos < frame.candidates.size()) {
                    int candidateIndex = frame.pos++;
                    String candidate = frame.candidates.get(candidateIndex);
                    boolean candidateIsFolded = !frame.hasExact || candidateIndex > 0;
                    Path next = frame.current.resolve(candidate);
                    if (escapesRoot(next)) {
                        frame.escaped = true;
                        continue;
                    }
                    stack.add(new Frame(next, frame.index + 1, frame.folded || candidateIsFolded));
                    break;
                }
                pending = Result.of(frame.escaped ? Status.ESCAPE : Status.MISSING);
                remember(frame, pending, memo);
                stack.remove(stack.size() - 1);
                break;
            }
        }
        return pending;
    }

    /** 只记忆失败（MISSING / ESCAPE）；OK / CASE_MISMATCH / TOO_LARGE 从不在表里。 */
    private static void remember(Frame frame, Result result, java.util.Map<SearchKey, Status> memo) {
        if (frame.key == null) {
            return;
        }
        Status status = result.status();
        if (status == Status.MISSING || status == Status.ESCAPE) {
            memo.put(frame.key, status);
        }
    }

    /** 显式 DFS 的一帧：当前目录、剩余路径起点、折叠标记、记忆键与多候选迭代状态。 */
    private static final class Frame {
        Path current;
        int index;
        boolean folded;
        boolean entered;
        SearchKey key;
        List<String> candidates;
        boolean hasExact;
        int pos;
        boolean escaped;

        Frame(Path current, int index, boolean folded) {
            this.current = current;
            this.index = index;
            this.folded = folded;
        }
    }

    /** 目录身份（fileKey）；不可得时返回 null，此时不记忆、行为与未优化一致。 */
    private static Object directoryKey(Path path) {
        if (needsExtended(path)) {
            // 扩展路径的目录身份不能经 NIO 取得；只是不做记忆，判定行为不变。
            return null;
        }
        try {
            return Files.readAttributes(path, java.nio.file.attribute.BasicFileAttributes.class)
                    .fileKey();
        } catch (NoSuchFileException missing) {
            return null;
        } catch (NotDirectoryException notDirectory) {
            return null;
        } catch (java.nio.file.FileSystemLoopException loop) {
            return null;
        } catch (IOException failure) {
            throw new UncheckedIOException(failure);
        }
    }

    /** 记忆键：目录身份 + 剩余路径起点。 */
    private static final class SearchKey {
        private final Object directory;
        private final int index;
        private final int hash;

        SearchKey(Object directory, int index) {
            this.directory = directory;
            this.index = index;
            this.hash = directory.hashCode() * 31 + index;
        }

        @Override
        public boolean equals(Object other) {
            if (!(other instanceof SearchKey)) {
                return false;
            }
            SearchKey that = (SearchKey) other;
            return index == that.index && directory.equals(that.directory);
        }

        @Override
        public int hashCode() {
            return hash;
        }
    }


    private Result resolveLeaf(Path current, boolean foldedAny, String expectedKind) {
        if (needsExtended(current)) {
            return resolveExtendedLeaf(current, foldedAny, expectedKind);
        }
        // 跟随最后一级链接，但不能用会把权限错误吞成 false 的存在性检查。
        // 真正缺失与宿主属性读取失败必须保留不同的错误类别（§8.4）。
        try {
            if (!Files.readAttributes(current, java.nio.file.attribute.BasicFileAttributes.class)
                    .isRegularFile()) {
                return Result.of(Status.MISSING);
            }
            // (2)(3) 真实路径必须仍在 root 之下（段级比较 + 解析重解析点后再判一次）。
            Path real = current.toRealPath();
            if (!real.startsWith(root)) {
                return Result.of(Status.ESCAPE);
            }
            if (foldedAny) {
                // 整条路径存在、在 root 内、类型也对，只是拼写只能靠大小写折叠对上。
                return Result.of(Status.CASE_MISMATCH);
            }
            // 必须先看大小再读：64 MiB + 1 的源文件在 48 MiB 堆下会先死在 readAllBytes，
            // 规范要求的 PXL002 根本没机会抛（R04）。
            // 但这条上限只属于 **PXL 文档**：PNG 资源不适用（发布态复核 F3）。
            if (Files.size(real) > Validator.MAX_DOC_BYTES) {
                boolean png = looksLikePngFile(real);
                // PNG 资源不受 PXL 文档大小上限约束；当调用方声明 pxl 时，
                // 只返回签名信息，避免为了报 PXL009 先把整张大 PNG 读入内存。
                if ("pxl".equals(expectedKind) && png) {
                    return Result.tooLarge(true);
                }
                // 声明为 png 的大非 PNG 资源也要在读盘前交给调用方报 PXL009。
                if ("png".equals(expectedKind) && !png) {
                    return Result.tooLarge(false);
                }
                if (!png) {
                    return Result.tooLarge(false);
                }
            }
            return Result.ok(Files.readAllBytes(real), real.toString());
        } catch (NoSuchFileException missing) {
            // 悬垂的外链仍必须报 ESCAPE，与其目标存在时相同。
            return Result.of(danglingEscapes(current) ? Status.ESCAPE : Status.MISSING);
        } catch (NotDirectoryException notDirectory) {
            return Result.of(Status.MISSING);
        } catch (java.nio.file.FileSystemLoopException loop) {
            return Result.of(Status.MISSING);
        } catch (IOException failure) {
            // §8.4：权限、锁等宿主读取失败不能变成依赖缺失或文档超限。
            throw new UncheckedIOException(failure);
        }
    }

    /** 悬垂的符号链接是否指向 root 之外（按链接文本做**词法**判断，不需要目标存在）。 */
    private boolean danglingEscapes(Path path) {
        if (needsExtended(path)) {
            // java.io.File 没有 readSymbolicLink；扩展路径的悬垂链接无法按链接文本判定。
            return false;
        }
        try {
            if (!Files.isSymbolicLink(path)) {
                return false;
            }
            Path target = Files.readSymbolicLink(path);
            Path resolved = target.isAbsolute()
                    ? target.normalize() : path.getParent().resolve(target).normalize();
            return !resolved.startsWith(root);
        } catch (NoSuchFileException missing) {
            return false;
        } catch (IOException failure) {
            throw new UncheckedIOException(failure);
        }
    }

    /** 只读前 8 字节判 PNG 签名：PNG 资源不受 PXL 文档字节上限约束。 */
    private static boolean looksLikePngFile(Path file) throws IOException {
        try (java.io.InputStream in = Files.newInputStream(file)) {
            byte[] head = new byte[8];
            int read = 0;
            while (read < head.length) {
                int step = in.read(head, read, head.length - read);
                if (step < 0) {
                    return false;
                }
                read += step;
            }
            byte[] signature = {(byte) 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
            return java.util.Arrays.equals(head, signature);
        }
    }
    /** 只读前 8 字节判 PNG 签名（扩展路径 / java.io.File 版）。 */
    private static boolean looksLikePngFile(File file) throws IOException {
        try (FileInputStream in = new FileInputStream(file)) {
            byte[] head = new byte[8];
            int read = 0;
            while (read < head.length) {
                int step = in.read(head, read, head.length - read);
                if (step < 0) {
                    return false;
                }
                read += step;
            }
            byte[] signature = {(byte) 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
            return java.util.Arrays.equals(head, signature);
        }
    }
    /** 该路径的真实落点是否已经离开 asset root。 */
    private boolean escapesRoot(Path path) {
        if (needsExtended(path)) {
            return !extendedWithinRoot(path);
        }
        try {
            return !path.toRealPath().startsWith(root);
        } catch (IOException missing) {
            return false;
        }
    }
    private static List<String> list(Path directory) {
        if (needsExtended(directory)) {
            List<String> out = new ArrayList<String>();
            String[] names = extendedFile(directory).list();
            if (names != null) {
                for (String name : names) {
                    out.add(name);
                }
            }
            java.util.Collections.sort(out);
            return out;
        }
        List<String> out = new ArrayList<String>();
        DirectoryStream<Path> stream = null;
        try {
            stream = Files.newDirectoryStream(directory);
            for (Path item : stream) {
                out.add(item.getFileName().toString());
            }
        } catch (java.nio.file.DirectoryIteratorException failure) {
            // DirectoryStream 把迭代阶段的 IOException 包在运行时异常中。
            // 不能返回已枚举的部分结果，也不能让它绕过 CLI001 的 I/O 边界。
            throw new UncheckedIOException(failure.getCause());
        } catch (NoSuchFileException missing) {
            return out;
        } catch (NotDirectoryException notDirectory) {
            return out;
        } catch (IOException failure) {
            throw new UncheckedIOException(failure);
        } finally {
            if (stream != null) {
                try {
                    stream.close();
                } catch (IOException ignored) {
                    // 关闭失败不影响判定。
                }
            }
        }
        java.util.Collections.sort(out);
        return out;
    }

    /** 是否是 Windows 默认文件系统（ZipFS 等其它 provider 不走扩展路径）。 */
    private static boolean isWindowsDefault(Path path) {
        return WINDOWS && path.getFileSystem() == java.nio.file.FileSystems.getDefault();
    }

    /**
     * 路径是否需要走 Win32 扩展前缀。
     *
     * <p>JDK 的 {@code WindowsPath} 解析时会丢掉 {@code \\?\} 前缀，而且只在路径长度超过
     * 260 时才给 Win32 调用补前缀、并且要经过 {@code GetFullPathName}——它会把分量末尾的
     * 点削掉。因此只要任一分量以 {@code .}（或空格）结尾，就必须改用 {@code java.io.File}
     * 的 {@code \\?\} 形式访问；普通路径维持 NIO 原路（符号链接、记忆化、深层 DFS 不变）。
     */
    private static boolean needsExtended(Path path) {
        if (!isWindowsDefault(path)) {
            return false;
        }
        String text = path.toString();
        if (text.startsWith(VERBATIM_PREFIX) || text.startsWith("//?/")) {
            return true;
        }
        Path abs = path.isAbsolute() ? path : path.toAbsolutePath();
        String s = abs.toString();
        Path rootPath = abs.getRoot();
        String rootText = rootPath == null ? "" : rootPath.toString();
        String rest = s.startsWith(rootText) ? s.substring(rootText.length()) : s;
        for (String part : rest.split("\\\\")) {
            if (part.isEmpty()) {
                continue;
            }
            if (part.endsWith(".") || part.endsWith(" ")) {
                return true;
            }
        }
        return false;
    }

    /** 给绝对路径加 {@code \\?\} 前缀（UNC 用 {@code \\?\UNC\}）。 */
    private static String extendedText(String absolute) {
        if (absolute.startsWith(VERBATIM_PREFIX)) {
            return absolute;
        }
        if (absolute.startsWith("\\\\")) {
            return "\\\\?\\UNC" + absolute.substring(1);
        }
        return VERBATIM_PREFIX + absolute;
    }

    /** 同一路径的 {@code \\?\} 逐字 File 形式（保留末尾的点）。 */
    private static File extendedFile(Path path) {
        String text = path.toString();
        if (text.startsWith(VERBATIM_PREFIX)) {
            return new File(text);
        }
        Path abs = path.isAbsolute() ? path : path.toAbsolutePath();
        return new File(extendedText(abs.toString()));
    }

    /** 该路径分量是否以点/空格结尾（Win32 普通拼写会把它削掉）。 */
    private static boolean extendedSegmentName(String part) {
        return !part.isEmpty() && (part.endsWith(".") || part.endsWith(" "));
    }

    /**
     * 扩展路径的包含性检查。
     *
     * <p>需要扩展拼写的路径无法用 NIO 取得真实路径：{@code Paths.get("\\\\?\\...")} 会剥掉
     * 前缀，NIO 的 Win32 路径在短路径上直接交给会把分量末尾点/空格削掉的 API、长路径又经过
     * {@code GetFullPathName}，{@code File.getCanonicalPath()} 对所有 verbatim 路径抛
     * {@code Bad pathname}，而 {@code java.io.File} 的属性/列举会跟随重解析点却不暴露其类型。
     * 目录枚举（{@code Files.find}）能从 {@code WIN32_FIND_DATA} 带回一层目录项的
     * {@code isOther()}，但进入尾点目录后的 NIO 访问会落到无点兄弟（实测返回兄弟目录的条目），
     * 且无法覆盖其全部后代。因此 Java 8 公共 API 在当前 Windows provider 下无法对需要
     * verbatim 拼写的目录及其完整后代链做可靠的真实路径和重解析点验证；判定只能保守：
     * <ul>
     *   <li>先按词法确认在 root 之下；</li>
     *   <li>root 本身带尾点/空格（或 verbatim）时，root 的真实路径与其中的重解析点都不可证明，
     *       任何解析都判为不在 root 内（F46-01）——不再退回“最近普通祖先相同”的旧比较；
     *       这是 Java 实现的已知平台限制：合法的尾点 root 与尾点中间目录都被保守拒绝；</li>
     *   <li>root 是普通路径时，非末分量若自身以点/空格结尾，进入那个目录只能靠会跟随重解析点的
     *       {@code java.io.File}，无法区分真实普通目录与 junction，同样保守拒绝（F46-02 受限）；</li>
     *   <li>其余情形（root 与中间目录都是普通路径）末段文件可能带尾点，用父目录的
     *       {@code toRealPath()} 证明目录链在 root 内。</li>
     * </ul>
     */
    private boolean extendedWithinRoot(Path path) {
        Path abs = path.toAbsolutePath();
        if (!abs.startsWith(root)) {
            return false;
        }
        if (needsExtended(root)) {
            // F46-01：root 自身需要扩展拼写时，java.base 既拿不到它的真实路径，也无法枚举
            // 其下是否有指向 root 外的 junction；无法证明时不得返回 OK。
            return false;
        }
        Path relative = root.relativize(abs);
        int count = relative.getNameCount();
        for (int index = 0; index < count - 1; index++) {
            if (extendedSegmentName(relative.getName(index).toString())) {
                // F46-02：尾点中间目录可能是 junction，NIO 无法进入、File 无法判型，保守拒绝。
                return false;
            }
        }
        Path parent = abs.getParent();
        if (parent == null) {
            return false;
        }
        try {
            return parent.toRealPath().startsWith(root.toRealPath());
        } catch (IOException failure) {
            return false;
        }
    }

    /** 读一个末尾带点（Win32 普通 API 会削点）的常规文件；顺序与 NIO 版 resolveLeaf 一致。 */
    private Result resolveExtendedLeaf(Path current, boolean foldedAny, String expectedKind) {
        File file = extendedFile(current);
        try {
            if (!file.exists() || !file.isFile()) {
                return Result.of(Status.MISSING);
            }
            if (!extendedWithinRoot(current)) {
                return Result.of(Status.ESCAPE);
            }
            if (foldedAny) {
                return Result.of(Status.CASE_MISMATCH);
            }
            long length = file.length();
            if (length > Validator.MAX_DOC_BYTES) {
                boolean png = looksLikePngFile(file);
                if ("pxl".equals(expectedKind) && png) {
                    return Result.tooLarge(true);
                }
                if ("png".equals(expectedKind) && !png) {
                    return Result.tooLarge(false);
                }
                if (!png) {
                    return Result.tooLarge(false);
                }
            }
            return Result.ok(readAllBytes(file), file.getPath());
        } catch (java.io.FileNotFoundException missing) {
            if (!file.exists()) {
                return Result.of(Status.MISSING);
            }
            throw new UncheckedIOException(missing);
        } catch (IOException failure) {
            throw new UncheckedIOException(failure);
        }
    }

    private static byte[] readAllBytes(File file) throws IOException {
        long length = file.length();
        int initial = length > 0 && length <= 64L * 1024L * 1024L ? (int) length : 4096;
        java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream(initial);
        try (FileInputStream in = new FileInputStream(file)) {
            byte[] buffer = new byte[8192];
            int step;
            while ((step = in.read(buffer)) >= 0) {
                if (step > 0) {
                    out.write(buffer, 0, step);
                }
            }
        }
        return out.toByteArray();
    }
}
