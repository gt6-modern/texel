#include "png/inflate.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/codes.h"
#include "core/error.h"

namespace texel {
namespace {

constexpr int kMaxBits = 15;
constexpr int kLengthCodeCount = 288;
constexpr int kDistanceCodeCount = 30;
constexpr int kCodeLengthCodeCount = 19;

// "输入耗尽" 与 "数据非法" 是两种不同的拒绝，分开报：前者对应 Java 的 needsInput
// （IDAT 解压后字节数不足），后者对应 DataFormatException。合流会让同一份输入的拒绝理由与 Java 分叉，
// 而 §13.1 要求"同码同因"。
[[noreturn]] void fail_short() { fail(codes::k006, "IDAT 解压后字节数不足"); }

// 位读取在符号中间耗尽时不直接决定诊断：究竟报哪一句取决于**输出是否已经填满**。
// Java 的判断顺序是"先把输出填满，再检查流是否结束"（PngReader.java:334-345）：输出满而
// 流没结束报「不是恰好一个完整 zlib 流」，输出没满就没输入了才报「字节数不足」。
struct ShortInput {};

[[noreturn]] void fail_zlib(const char* reason) {
  fail(codes::k006, std::string("zlib 数据非法(含 Adler-32 校验): ") + reason);
}

// 位序按 RFC 1951：字节内低位先出，哈夫曼码本身高位先出（由 build/decode 的规范码表保证）。
struct BitReader {
  const std::string& data;
  // 游标拆成「字节下标 + 字节内位偏移」：直接用总位数会在 size_t 上做 size * 8，一个足够大的
  // 压缩流（或 32 位宿主上的 512 MiB）就会回绕，把 exhausted() 判成 false 后继续读越界。
  // 拆开之后两个字段都只增到各自的上限，没有乘法，也没有回绕。
  std::size_t bytepos = 0;
  int bitoff = 0;

  BitReader(const std::string& bytes, std::size_t start_bit)
      : data(bytes), bytepos(start_bit / 8), bitoff(static_cast<int>(start_bit % 8)) {}

  bool exhausted() const { return bytepos >= data.size(); }

  int bit() {
    if (exhausted()) throw ShortInput{};
    const int value = (static_cast<std::uint8_t>(data[bytepos]) >> bitoff) & 1;
    if (++bitoff == 8) {
      bitoff = 0;
      ++bytepos;
    }
    return value;
  }

  std::uint32_t bits(int count) {
    std::uint32_t value = 0;
    for (int index = 0; index < count; ++index) {
      value |= static_cast<std::uint32_t>(bit()) << index;
    }
    return value;
  }

  void align_to_byte() {
    if (bitoff != 0) {
      bitoff = 0;
      ++bytepos;
    }
  }

  // 当前字节位置（对齐后即"已消费的整字节数"），供需要按字节继续读的调用方使用。
  std::size_t byte_position() const { return bytepos; }
};

struct Huffman {
  std::array<std::int16_t, kMaxBits + 1> count{};
  std::vector<std::int16_t> symbol;
  int total = 0;  // 非零长度的符号总数:用于在不可能再匹配时立即判非法码
};

// 规范哈夫曼构造（RFC 1951 §3.2.2）。返回未分配的码数：0 表示完整码，<0 表示过订阅，
// >0 表示不完整码（只允许"单个长度为 1 的码"这一种，由调用方判定）。
int build(Huffman& tree, const std::int16_t* lengths, int count) {
  tree.count.fill(0);
  for (int index = 0; index < count; ++index) {
    ++tree.count[static_cast<std::size_t>(lengths[index])];
  }
  tree.total = count - tree.count[0];
  if (tree.count[0] == count) {
    tree.symbol.assign(static_cast<std::size_t>(count), 0);
    return 0;
  }
  int left = 1;
  for (int length = 1; length <= kMaxBits; ++length) {
    left <<= 1;
    left -= tree.count[static_cast<std::size_t>(length)];
    if (left < 0) {
      return left;
    }
  }
  std::array<std::int16_t, kMaxBits + 2> offsets{};
  for (int length = 1; length < kMaxBits; ++length) {
    offsets[static_cast<std::size_t>(length) + 1] =
        static_cast<std::int16_t>(offsets[static_cast<std::size_t>(length)] +
                                  tree.count[static_cast<std::size_t>(length)]);
  }
  tree.symbol.assign(static_cast<std::size_t>(count), 0);
  for (int index = 0; index < count; ++index) {
    const std::int16_t length = lengths[index];
    if (length != 0) {
      tree.symbol[static_cast<std::size_t>(offsets[static_cast<std::size_t>(length)]++)] =
          static_cast<std::int16_t>(index);
    }
  }
  return left;
}

int decode_symbol(BitReader& in, const Huffman& tree) {
  int code = 0;
  int first = 0;
  int index = 0;
  for (int length = 1; length <= kMaxBits; ++length) {
    code |= in.bit();
    const int count = tree.count[static_cast<std::size_t>(length)];
    if (code - count < first) {
      return tree.symbol[static_cast<std::size_t>(index + (code - first))];
    }
    index += count;
    // 不完整码表:已没有更长的码时,这个前缀不可能再匹配任何符号,立即判非法
    // (与 zlib/Java Inflater 同判,不再继续读位直到输入耗尽)。
    if (index >= tree.total) return -1;
    first += count;
    first <<= 1;
    code <<= 1;
  }
  return -1;
}

[[noreturn]] void fail_too_long() { fail(codes::k006, "IDAT 不是恰好一个完整 zlib 流"); }

void put_byte(std::vector<std::uint8_t>& out, std::size_t expected, std::uint8_t value) {
  if (out.size() >= expected) fail_too_long();
  out.push_back(value);
}

const std::uint16_t kLengthBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                       31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const std::uint8_t kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                       2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const std::uint16_t kDistanceBase[30] = {1,    2,    3,    4,    5,    7,     9,     13,    17,   25,
                                         33,   49,   65,   97,   129,  193,   257,   385,   513,  769,
                                         1025, 1537, 2049, 3073, 4097, 6145,  8193,  12289, 16385, 24577};
const std::uint8_t kDistanceExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                         6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

const int kCodeLengthOrder[kCodeLengthCodeCount] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                                    11, 4,  12, 3, 13, 2, 14, 1, 15};

const Huffman& fixed_literal_tree() {
  static const Huffman tree = [] {
    std::vector<std::int16_t> lengths(kLengthCodeCount, 0);
    for (int symbol = 0; symbol < 144; ++symbol) lengths[static_cast<std::size_t>(symbol)] = 8;
    for (int symbol = 144; symbol < 256; ++symbol) lengths[static_cast<std::size_t>(symbol)] = 9;
    for (int symbol = 256; symbol < 280; ++symbol) lengths[static_cast<std::size_t>(symbol)] = 7;
    for (int symbol = 280; symbol < 288; ++symbol) lengths[static_cast<std::size_t>(symbol)] = 8;
    Huffman built;
    build(built, lengths.data(), kLengthCodeCount);
    return built;
  }();
  return tree;
}

const Huffman& fixed_distance_tree() {
  static const Huffman tree = [] {
    // 固定距离码表有 32 个 5 位码(0..31);30/31 是非法距离码,必须能解出来再报
    // "invalid distance code",而不是掉出表外继续读位直到输入耗尽(Java 的 Inflater 同判)。
    std::vector<std::int16_t> lengths(32, 5);
    Huffman built;
    build(built, lengths.data(), 32);
    return built;
  }();
  return tree;
}

void read_codes(BitReader& in, const Huffman& literal, const Huffman& distance,
                std::vector<std::uint8_t>& out, std::size_t expected) {
  for (;;) {
    int symbol = decode_symbol(in, literal);
    if (symbol < 0) fail_zlib("invalid literal/length code");
    if (symbol < 256) {
      put_byte(out, expected, static_cast<std::uint8_t>(symbol));
      continue;
    }
    if (symbol == 256) return;
    symbol -= 257;
    if (symbol >= 29) fail_zlib("invalid literal/length code");
    const int length = static_cast<int>(kLengthBase[symbol]) +
                       static_cast<int>(in.bits(kLengthExtra[symbol]));
    const int distance_symbol = decode_symbol(in, distance);
    if (distance_symbol < 0 || distance_symbol >= 30) fail_zlib("invalid distance code");
    // 名字不能叫 distance：那会遮蔽参数 distance（Huffman 表），MSVC /W4 的 C4457 会报。
    const std::size_t back = static_cast<std::size_t>(kDistanceBase[distance_symbol]) +
                             static_cast<std::size_t>(in.bits(kDistanceExtra[distance_symbol]));
    // 只查「回溯距离不超过已解压数据」，**不**用头部的 CINFO 声明当上限。
    // 参照实现的窗口是固定的 32K（java.util.zip.Inflater 的 wbits=15、importer 的
    // decompressobj(wbits=15)），与流头部声明无关；若我们按声明（最小 256）设限，只会
    // 比它们多拒一类合法流——同一份 PNG 于是三种实现三种结论。zlib 自己的距离判据
    // 也是 whave/wsize，不是 CINFO。
    if (back == 0 || back > out.size()) fail_zlib("invalid distance too far back");
    if (out.size() + static_cast<std::size_t>(length) > expected) fail_too_long();
    const std::size_t source = out.size() - back;
    for (int copied = 0; copied < length; ++copied) {
      out.push_back(out[source + static_cast<std::size_t>(copied)]);
    }
  }
}

void read_stored(BitReader& in, std::vector<std::uint8_t>& out, std::size_t expected) {
  in.align_to_byte();
  const std::uint32_t declared = in.bits(16);
  const std::uint32_t complement = in.bits(16);
  if (declared != ((~complement) & 0xFFFFu)) fail_zlib("invalid stored block lengths");
  for (std::uint32_t index = 0; index < declared; ++index) {
    put_byte(out, expected, static_cast<std::uint8_t>(in.bits(8)));
  }
}

void read_dynamic(BitReader& in, Huffman& literal, Huffman& distance) {
  const int literal_count = static_cast<int>(in.bits(5)) + 257;
  const int distance_count = static_cast<int>(in.bits(5)) + 1;
  const int code_length_count = static_cast<int>(in.bits(4)) + 4;
  if (literal_count > 286 || distance_count > kDistanceCodeCount) {
    fail_zlib("too many length or distance symbols");
  }
  std::vector<std::int16_t> code_lengths(kCodeLengthCodeCount, 0);
  for (int index = 0; index < code_length_count; ++index) {
    code_lengths[static_cast<std::size_t>(kCodeLengthOrder[index])] =
        static_cast<std::int16_t>(in.bits(3));
  }
  Huffman code_length_tree;
  if (build(code_length_tree, code_lengths.data(), kCodeLengthCodeCount) != 0) {
    fail_zlib("invalid code lengths set");
  }
  const int total = literal_count + distance_count;
  if (code_length_tree.count[0] == kCodeLengthCodeCount) {
    // zlib 对全零码长表的行为:每个 1 位读作一个长度 0 的符号,直到填满 total 个;
    // 输入不够按 needsInput(字节数不足)报,填满后因缺 end-of-block 报 invalid code -- missing end-of-block。
    for (int index = 0; index < total; ++index) {
      (void)in.bit();
    }
    fail_zlib("invalid code -- missing end-of-block");
  }
  std::vector<std::int16_t> lengths(static_cast<std::size_t>(total), 0);
  int index = 0;
  while (index < total) {
    const int symbol = decode_symbol(in, code_length_tree);
    if (symbol < 0) fail_zlib("invalid code lengths set");
    if (symbol < 16) {
      lengths[static_cast<std::size_t>(index++)] = static_cast<std::int16_t>(symbol);
      continue;
    }
    std::int16_t repeated = 0;
    int repeat = 0;
    if (symbol == 16) {
      if (index == 0) fail_zlib("invalid bit length repeat");
      repeated = lengths[static_cast<std::size_t>(index - 1)];
      repeat = 3 + static_cast<int>(in.bits(2));
    } else if (symbol == 17) {
      repeat = 3 + static_cast<int>(in.bits(3));
    } else {
      repeat = 11 + static_cast<int>(in.bits(7));
    }
    if (index + repeat > total) fail_zlib("invalid bit length repeat");
    while (repeat-- > 0) {
      lengths[static_cast<std::size_t>(index++)] = repeated;
    }
  }
  if (lengths[256] == 0) fail_zlib("invalid code -- missing end-of-block");
  // 不完整码只允许"单个长度为 1 的码"，与 RFC 1951 相符；其它不完整码一律拒绝。
  const int literal_left = build(literal, lengths.data(), literal_count);
  if (literal_left != 0 &&
      (literal_left < 0 ||
       literal_count != literal.count[0] + literal.count[1])) {
    fail_zlib("invalid literal/lengths set");
  }
  const int distance_left = build(distance, lengths.data() + literal_count, distance_count);
  if (distance_left != 0 &&
      (distance_left < 0 ||
       distance_count != distance.count[0] + distance.count[1])) {
    fail_zlib("invalid distances set");
  }
}

std::uint32_t adler32_of(const std::vector<std::uint8_t>& data) {
  std::uint32_t first = 1;
  std::uint32_t second = 0;
  for (const std::uint8_t value : data) {
    first = (first + value) % 65521u;
    second = (second + first) % 65521u;
  }
  return (second << 16) | first;
}

}  // namespace

std::vector<std::uint8_t> inflate_zlib_exact(const std::string& compressed, std::size_t expected) {
  // 头部都不足两字节就是流被截断：Java 的 Inflater 在这里报 needsInput（字节数不足），
  // 不是 DataFormatException，所以不能落到 "数据非法" 上。
  if (compressed.size() < 2) fail_short();
  const auto method = static_cast<std::uint8_t>(compressed[0]);
  const auto flags = static_cast<std::uint8_t>(compressed[1]);
  // 与 zlib inflate.c 的 HEAD 分支同序：先 FCHECK（%31），再压缩方法，再窗口大小。
  // 顺序反了会让「方法字节非法且 FCHECK 也不对」的流报出与 Java Inflater 不同的消息。
  if (((static_cast<std::uint32_t>(method) << 8) | flags) % 31 != 0) {
    fail_zlib("incorrect header check");
  }
  if ((method & 0x0F) != 8) fail_zlib("unknown compression method");
  if ((method >> 4) > 7) fail_zlib("invalid window size");
  // Java 的 Inflater 对 FDICT 返回 needsDictionary()（不是 DataFormatException），
  // PngReader 把它归到「IDAT 解压后字节数不足」；这里必须走同一条诊断。
  if ((flags & 0x20) != 0) fail_short();
  BitReader in(compressed, 16);
  std::vector<std::uint8_t> out;
  out.reserve(expected);
  bool last = false;
  try {
    while (!last) {
      last = in.bit() != 0;
      const int type = static_cast<int>(in.bits(2));
      if (type == 0) {
        read_stored(in, out, expected);
      } else if (type == 1) {
        read_codes(in, fixed_literal_tree(), fixed_distance_tree(), out, expected);
      } else if (type == 2) {
        Huffman literal;
        Huffman distance;
        read_dynamic(in, literal, distance);
        read_codes(in, literal, distance, out, expected);
      } else {
        fail_zlib("invalid block type");
      }
    }
  } catch (const ShortInput&) {
    // 输入在符号中间就没了：Java 是先填满输出再判"流是否结束"，所以这里也要按同一口径
    // 分流——输出已满却还在读下一个符号，等于"不是恰好一个完整 zlib 流"。
    if (out.size() == expected) fail_too_long();
    fail_short();
  }
  in.align_to_byte();
  const std::size_t trailer = in.byte_position();
  if (trailer + 4 > compressed.size()) {
    // 与 Java 同序：缓冲区已满时"流没结束"先于"字节数不足"报。
    if (out.size() == expected) fail_too_long();
    fail_short();
  }
  const std::uint32_t declared_adler =
      (static_cast<std::uint32_t>(static_cast<std::uint8_t>(compressed[trailer])) << 24) |
      (static_cast<std::uint32_t>(static_cast<std::uint8_t>(compressed[trailer + 1])) << 16) |
      (static_cast<std::uint32_t>(static_cast<std::uint8_t>(compressed[trailer + 2])) << 8) |
      static_cast<std::uint32_t>(static_cast<std::uint8_t>(compressed[trailer + 3]));
  if (declared_adler != adler32_of(out)) fail_zlib("incorrect data check");
  // 与 Java 同序:流已结束但输出没填满先报「字节数不足」,再看尾部是否还有剩余字节。
  if (out.size() < expected) fail_short();
  if (trailer + 4 != compressed.size()) fail(codes::k006, "zlib 流之后还有剩余字节");
  return out;
}

}  // namespace texel
