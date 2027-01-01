#include "png/deflate.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace texel {
namespace {

constexpr int kWindow = 32768;
constexpr int kMinMatch = 3;
constexpr int kMaxMatch = 258;
constexpr int kHashBits = 15;
constexpr std::size_t kHashSize = static_cast<std::size_t>(1) << kHashBits;
// 链长上界：不设上界时退化输入（例如整图同色）会退化成平方复杂度，而这里是编译器热路径。
constexpr int kMaxChain = 48;

const std::uint16_t kLengthBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                       31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const std::uint8_t kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                       2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const std::uint16_t kDistanceBase[30] = {1,    2,    3,    4,    5,    7,     9,     13,    17,   25,
                                         33,   49,   65,   97,   129,  193,   257,   385,   513,  769,
                                         1025, 1537, 2049, 3073, 4097, 6145,  8193,  12289, 16385, 24577};
const std::uint8_t kDistanceExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                         6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

// 位打包按 RFC 1951：普通字段低位先出，哈夫曼码高位先出。
class BitWriter {
 public:
  explicit BitWriter(std::string& out) : out_(out) {}

  void write_bits(std::uint32_t value, int count) {
    for (int index = 0; index < count; ++index) {
      push(static_cast<std::uint32_t>((value >> index) & 1u));
    }
  }

  void write_code(std::uint32_t code, int count) {
    for (int index = count - 1; index >= 0; --index) {
      push(static_cast<std::uint32_t>((code >> index) & 1u));
    }
  }

  void align_to_byte() {
    if (bit_count_ != 0) {
      out_.push_back(static_cast<char>(pending_));
      pending_ = 0;
      bit_count_ = 0;
    }
  }

 private:
  void push(std::uint32_t bit) {
    pending_ |= bit << bit_count_;
    if (++bit_count_ == 8) {
      out_.push_back(static_cast<char>(pending_));
      pending_ = 0;
      bit_count_ = 0;
    }
  }

  std::string& out_;
  std::uint32_t pending_ = 0;
  int bit_count_ = 0;
};

// RFC 1951 §3.2.6 的固定码表：0..143 → 8 位，144..255 → 9 位，256..279 → 7 位，280..287 → 8 位。
void write_symbol(BitWriter& out, int symbol) {
  if (symbol < 144) {
    out.write_code(static_cast<std::uint32_t>(0x30 + symbol), 8);
  } else if (symbol < 256) {
    out.write_code(static_cast<std::uint32_t>(0x190 + symbol - 144), 9);
  } else if (symbol < 280) {
    out.write_code(static_cast<std::uint32_t>(symbol - 256), 7);
  } else {
    out.write_code(static_cast<std::uint32_t>(0xC0 + symbol - 280), 8);
  }
}

void write_match(BitWriter& out, int length, std::size_t distance) {
  int code = 0;
  while (code < 28 && static_cast<int>(kLengthBase[code + 1]) <= length) ++code;
  write_symbol(out, 257 + code);
  out.write_bits(static_cast<std::uint32_t>(length - kLengthBase[code]), kLengthExtra[code]);
  int distance_code = 0;
  while (distance_code < 29 && static_cast<std::size_t>(kDistanceBase[distance_code + 1]) <= distance) {
    ++distance_code;
  }
  out.write_code(static_cast<std::uint32_t>(distance_code), 5);
  out.write_bits(static_cast<std::uint32_t>(distance - kDistanceBase[distance_code]),
                 kDistanceExtra[distance_code]);
}

std::uint32_t hash_at(const std::string& input, std::size_t position) {
  const std::uint32_t first = static_cast<std::uint8_t>(input[position]);
  const std::uint32_t second = static_cast<std::uint8_t>(input[position + 1]);
  const std::uint32_t third = static_cast<std::uint8_t>(input[position + 2]);
  return (((first << 10) ^ (second << 5) ^ third) * 2654435761u) >> (32 - kHashBits);
}

void insert_position(const std::string& input, std::size_t position, std::vector<std::int32_t>& head,
                     std::vector<std::int32_t>& previous) {
  if (position + kMinMatch > input.size()) return;
  const std::uint32_t bucket = hash_at(input, position);
  std::int32_t& slot = previous[position & (kWindow - 1)];
  const std::int32_t inserted = static_cast<std::int32_t>(position);
  slot = head[bucket];
  head[bucket] = inserted;
}

std::uint32_t adler32_of(const std::string& data) {
  std::uint32_t first = 1;
  std::uint32_t second = 0;
  for (const char raw : data) {
    first = (first + static_cast<std::uint8_t>(raw)) % 65521u;
    second = (second + first) % 65521u;
  }
  return (second << 16) | first;
}

}  // namespace

std::string zlib_deflate(const std::string& input) {
  std::string out;
  out.push_back(static_cast<char>(0x78));  // CM=8（deflate）、CINFO=7（32 KiB 窗口）
  out.push_back(static_cast<char>(0x9C));  // FCHECK 使 (CMF<<8|FLG) % 31 == 0，且 FDICT=0
  BitWriter writer(out);
  writer.write_bits(1, 1);  // BFINAL：整个图只用一块
  writer.write_bits(1, 2);  // BTYPE=01：固定哈夫曼（不写动态码表，输出就与输入无关地表里固定）

  std::vector<std::int32_t> head(kHashSize, -1);
  std::vector<std::int32_t> previous(kWindow, -1);
  const std::size_t size = input.size();
  std::size_t position = 0;
  while (position < size) {
    int best_length = 0;
    std::size_t best_distance = 0;
    if (position + kMinMatch <= size) {
      std::int32_t candidate = head[hash_at(input, position)];
      int chain = 0;
      while (candidate >= 0 && chain < kMaxChain) {
        const std::size_t match_at = static_cast<std::size_t>(candidate);
        if (match_at >= position) break;
        const std::size_t distance = position - match_at;
        if (distance > static_cast<std::size_t>(kWindow)) break;
        std::size_t limit = size - position;
        if (limit > static_cast<std::size_t>(kMaxMatch)) limit = static_cast<std::size_t>(kMaxMatch);
        std::size_t length = 0;
        while (length < limit && input[match_at + length] == input[position + length]) ++length;
        if (static_cast<int>(length) > best_length) {
          best_length = static_cast<int>(length);
          best_distance = distance;
          if (length == limit) break;
        }
        const std::int32_t next = previous[match_at & (kWindow - 1)];
        if (next >= candidate) break;  // 槽位可能已被更新的位置覆盖：只允许严格回退，保证终止
        candidate = next;
        ++chain;
      }
    }
    if (best_length >= kMinMatch) {
      write_match(writer, best_length, best_distance);
      for (std::size_t index = position;
           index < position + static_cast<std::size_t>(best_length); ++index) {
        insert_position(input, index, head, previous);
      }
      position += static_cast<std::size_t>(best_length);
    } else {
      write_symbol(writer, static_cast<int>(static_cast<std::uint8_t>(input[position])));
      insert_position(input, position, head, previous);
      ++position;
    }
  }
  write_symbol(writer, 256);  // 块结束
  writer.align_to_byte();
  const std::uint32_t check = adler32_of(input);
  out.push_back(static_cast<char>((check >> 24) & 0xFFu));
  out.push_back(static_cast<char>((check >> 16) & 0xFFu));
  out.push_back(static_cast<char>((check >> 8) & 0xFFu));
  out.push_back(static_cast<char>(check & 0xFFu));
  return out;
}

}  // namespace texel
