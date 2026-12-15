// tests/png_probe.cpp：PNG 模块的独立探针（不进库，只给门禁用）。
//
//   png_probe decode <file>              打印 "W H" 与解码后 RGBA 的 SHA-256（小写 hex）
//   png_probe header <file>              打印 "W H"（只读 IHDR，不解 IDAT）
//   png_probe roundtrip <src> <out>      解码再编码，写出 out 并打印 "W H" 与 out 的 SHA-256
//
// 失败时把 "<CODE>: <detail>" 打到 stderr 并退 1：负例门禁要靠它区分"以哪个理由拒绝"。

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "core/error.h"
#include "png/reader.h"
#include "png/writer.h"

namespace {

constexpr std::uint32_t kRoundConstants[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u};

std::uint32_t rotate_right(std::uint32_t value, int count) {
  return (value >> count) | (value << (32 - count));
}

class Sha256 {
 public:
  void update(const std::uint8_t* data, std::size_t size) {
    total_ += size;
    while (size > 0) {
      const std::size_t take = size < 64 - buffered_ ? size : 64 - buffered_;
      std::memcpy(buffer_ + buffered_, data, take);
      buffered_ += take;
      data += take;
      size -= take;
      if (buffered_ == 64) {
        compress(buffer_);
        buffered_ = 0;
      }
    }
  }

  std::array<std::uint8_t, 32> finish() {
    const std::uint64_t bits = total_ * 8;
    std::uint8_t pad = 0x80;
    update(&pad, 1);
    pad = 0;
    while (buffered_ != 56) update(&pad, 1);
    std::uint8_t length[8] = {};
    for (int index = 0; index < 8; ++index) {
      length[index] = static_cast<std::uint8_t>((bits >> (56 - 8 * index)) & 0xFFu);
    }
    update(length, 8);
    std::array<std::uint8_t, 32> digest{};
    for (int word = 0; word < 8; ++word) {
      for (int byte = 0; byte < 4; ++byte) {
        digest[static_cast<std::size_t>(word * 4 + byte)] =
            static_cast<std::uint8_t>((state_[word] >> (24 - 8 * byte)) & 0xFFu);
      }
    }
    return digest;
  }

 private:
  void compress(const std::uint8_t* chunk) {
    std::uint32_t schedule[64] = {};
    for (int index = 0; index < 16; ++index) {
      schedule[index] = (static_cast<std::uint32_t>(chunk[index * 4]) << 24) |
                        (static_cast<std::uint32_t>(chunk[index * 4 + 1]) << 16) |
                        (static_cast<std::uint32_t>(chunk[index * 4 + 2]) << 8) |
                        static_cast<std::uint32_t>(chunk[index * 4 + 3]);
    }
    for (int index = 16; index < 64; ++index) {
      const std::uint32_t previous = schedule[index - 15];
      const std::uint32_t recent = schedule[index - 2];
      const std::uint32_t first = rotate_right(previous, 7) ^ rotate_right(previous, 18) ^ (previous >> 3);
      const std::uint32_t second = rotate_right(recent, 17) ^ rotate_right(recent, 19) ^ (recent >> 10);
      schedule[index] = schedule[index - 16] + first + schedule[index - 7] + second;
    }
    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];
    for (int index = 0; index < 64; ++index) {
      const std::uint32_t sum1 = rotate_right(e, 6) ^ rotate_right(e, 11) ^ rotate_right(e, 25);
      const std::uint32_t choice = (e & f) ^ (~e & g);
      const std::uint32_t temp1 = h + sum1 + choice + kRoundConstants[index] + schedule[index];
      const std::uint32_t sum0 = rotate_right(a, 2) ^ rotate_right(a, 13) ^ rotate_right(a, 22);
      const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = sum0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
  }

  std::uint32_t state_[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                             0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  std::uint8_t buffer_[64] = {};
  std::size_t buffered_ = 0;
  std::uint64_t total_ = 0;
};

std::string hex_of(const std::uint8_t* bytes, std::size_t size) {
  const char digits[] = "0123456789abcdef";
  std::string text;
  text.reserve(size * 2);
  for (std::size_t index = 0; index < size; ++index) {
    text.push_back(digits[bytes[index] >> 4]);
    text.push_back(digits[bytes[index] & 0x0F]);
  }
  return text;
}

std::string sha256_hex(const std::string& bytes) {
  Sha256 hash;
  hash.update(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
  const std::array<std::uint8_t, 32> digest = hash.finish();
  return hex_of(digest.data(), digest.size());
}

std::string decimal(int value) {
  char buffer[16] = {};
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  return std::string(buffer, result.ptr);
}

void print_line(const std::string& text) {
  std::fwrite(text.data(), 1, text.size(), stdout);
  std::fwrite("\n", 1, 1, stdout);
}

bool read_file(const char* path, std::string& bytes) {
  std::FILE* file = std::fopen(path, "rb");
  if (file == nullptr) return false;
  char buffer[65536];
  for (;;) {
    const std::size_t read = std::fread(buffer, 1, sizeof(buffer), file);
    bytes.append(buffer, read);
    if (read < sizeof(buffer)) break;
  }
  const bool ok = std::ferror(file) == 0;
  std::fclose(file);
  return ok;
}

bool write_file(const char* path, const std::string& bytes) {
  std::FILE* file = std::fopen(path, "wb");
  if (file == nullptr) return false;
  const std::size_t written = std::fwrite(bytes.data(), 1, bytes.size(), file);
  // fclose 会刷新缓冲：只在它成功时才认为字节真的落了盘，否则"写成功但关闭时刷盘失败"
  // 会被静默当成成功。无论如何都要调用 fclose（释放句柄）。
  const bool closed = std::fclose(file) == 0;
  return written == bytes.size() && closed;
}

std::string digest_of_image(const texel::PngImage& image) {
  const std::string pixels(reinterpret_cast<const char*>(image.rgba.data()), image.rgba.size());
  return sha256_hex(pixels);
}

int run(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: png_probe decode <file> | header <file> | roundtrip <src> <out>\n");
    return 2;
  }
  const std::string command = argv[1];
  std::string bytes;
  if (!read_file(argv[2], bytes)) {
    std::fprintf(stderr, "cannot read %s\n", argv[2]);
    return 2;
  }
  if (command == "decode") {
    const texel::PngImage image = texel::decode_png(bytes);
    print_line(decimal(image.width) + " " + decimal(image.height));
    print_line(digest_of_image(image));
    return 0;
  }
  if (command == "header") {
    const texel::PngHeader header = texel::read_png_header(bytes);
    print_line(decimal(header.width) + " " + decimal(header.height));
    return 0;
  }
  if (command == "roundtrip") {
    if (argc < 4) {
      std::fprintf(stderr, "usage: png_probe roundtrip <src> <out>\n");
      return 2;
    }
    const texel::PngImage image = texel::decode_png(bytes);
    const std::string encoded = texel::encode_png(image.width, image.height, image.rgba.data());
    if (!write_file(argv[3], encoded)) {
      std::fprintf(stderr, "cannot write %s\n", argv[3]);
      return 2;
    }
    print_line(decimal(image.width) + " " + decimal(image.height));
    print_line(sha256_hex(encoded));
    return 0;
  }
  std::fprintf(stderr, "unknown command: %s\n", command.c_str());
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(argc, argv);
  } catch (const texel::PxlException& failure) {
    const std::string line = texel::format_error(failure.error);
    std::fwrite(line.data(), 1, line.size(), stderr);
    std::fwrite("\n", 1, 1, stderr);
    return 1;
  } catch (const std::exception& failure) {
    std::fprintf(stderr, "error: %s\n", failure.what());
    return 2;
  }
}
