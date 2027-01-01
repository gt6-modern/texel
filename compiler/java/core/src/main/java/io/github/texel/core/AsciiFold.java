package io.github.texel.core;

/**
 * 仅 ASCII 的大小写折叠（规范 Extension §8.2）。
 *
 * <p>「大小写折叠」只指 ASCII {@code A}–{@code Z} 与 {@code a}–{@code z} 的互换；
 * 逻辑路径段只含 ASCII（Extension §7），磁盘上非 ASCII 的名字（例如 U+212A KELVIN SIGN）
 * 与任何 ASCII 段都不构成折叠相等。因此这里不使用 locale、Unicode 大小写表或宿主语言的
 * Unicode 折叠原语（{@link String#equalsIgnoreCase} / {@link String#toLowerCase()}）。
 */
final class AsciiFold {

    private AsciiFold() {
    }

    /** 仅把 ASCII {@code A}–{@code Z} 折成小写，其余字符原样保留。 */
    static String toLowerAscii(String text) {
        int length = text.length();
        int first = -1;
        for (int i = 0; i < length; ++i) {
            char c = text.charAt(i);
            if (c >= 'A' && c <= 'Z') {
                first = i;
                break;
            }
        }
        if (first < 0) {
            return text;
        }
        char[] out = text.toCharArray();
        for (int i = first; i < length; ++i) {
            char c = out[i];
            if (c >= 'A' && c <= 'Z') {
                out[i] = (char) (c + ('a' - 'A'));
            }
        }
        return new String(out);
    }

    /** 仅按 ASCII 折叠判断两个字符串是否相等（Unicode 字符不折叠）。 */
    static boolean equalsIgnoreCase(String left, String right) {
        if (left == null || right == null) {
            return left == right;
        }
        int length = left.length();
        if (length != right.length()) {
            return false;
        }
        for (int i = 0; i < length; ++i) {
            char a = left.charAt(i);
            char b = right.charAt(i);
            if (a == b) {
                continue;
            }
            char foldedA = (a >= 'A' && a <= 'Z') ? (char) (a + ('a' - 'A')) : a;
            char foldedB = (b >= 'A' && b <= 'Z') ? (char) (b + ('a' - 'A')) : b;
            if (foldedA != foldedB) {
                return false;
            }
        }
        return true;
    }
}
