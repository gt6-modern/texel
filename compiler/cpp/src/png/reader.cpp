#include "png/reader.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "core/codes.h"
#include "core/doc.h"
#include "core/error.h"
#include "png/inflate.h"

namespace texel {
namespace {

constexpr char kSignature[8] = {static_cast<char>(0x89), 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};

[[noreturn]] void fail_png(std::string detail) { fail(codes::k006, std::move(detail)); }

std::uint8_t byte_at(const std::string& bytes, std::size_t index) {
  return static_cast<std::uint8_t>(bytes[index]);
}

std::uint32_t uint32_at(const std::string& bytes, std::size_t index) {
  return (static_cast<std::uint32_t>(byte_at(bytes, index)) << 24) |
         (static_cast<std::uint32_t>(byte_at(bytes, index + 1)) << 16) |
         (static_cast<std::uint32_t>(byte_at(bytes, index + 2)) << 8) |
         static_cast<std::uint32_t>(byte_at(bytes, index + 3));
}

const std::array<std::uint32_t, 256>& crc_table() {
  static const std::array<std::uint32_t, 256> table = [] {
    std::array<std::uint32_t, 256> built{};
    for (std::uint32_t index = 0; index < 256; ++index) {
      std::uint32_t value = index;
      for (int bit = 0; bit < 8; ++bit) {
        value = (value & 1u) != 0 ? 0xEDB88320u ^ (value >> 1) : (value >> 1);
      }
      built[static_cast<std::size_t>(index)] = value;
    }
    return built;
  }();
  return table;
}

// chunk 类型名：4 个 ASCII 字母，且第三字节的保留位必须为 0（Core §8.5）。不钉住这一点，
// "首字母大小写区分 critical / ancillary" 这个判据就没有定义。
std::string chunk_type_of(const std::string& bytes, std::size_t offset) {
  std::string type(4, '\0');
  for (std::size_t index = 0; index < 4; ++index) {
    const std::uint8_t value = byte_at(bytes, offset + index);
    const bool letter = (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z');
    if (!letter) fail_png("chunk 类型名必须是 4 个 ASCII 字母");
    if (index == 2 && value >= 'a') fail_png("chunk 类型名的第三字节必须是保留位(大写)");
    type[index] = static_cast<char>(value);
  }
  return type;
}

void check_signature(const std::string& bytes) {
  if (bytes.size() < 8) fail_png("文件短于 PNG 签名");
  for (std::size_t index = 0; index < 8; ++index) {
    if (bytes[index] != kSignature[index]) fail_png("PNG 签名不符");
  }
}

// IHDR 的字段级规则。判定顺序与 Java 一致：同一份输入在两个实现里必须命中同一条规则，
// 而不只是同一个码（Core §8.5 / §13.1）。
void check_ihdr(const std::string& bytes, std::size_t data_start) {
  const int width = static_cast<int>(uint32_at(bytes, data_start));
  const int height = static_cast<int>(uint32_at(bytes, data_start + 4));
  const int bit_depth = byte_at(bytes, data_start + 8);
  const int color_type = byte_at(bytes, data_start + 9);
  const int compression = byte_at(bytes, data_start + 10);
  const int filter = byte_at(bytes, data_start + 11);
  const int interlace = byte_at(bytes, data_start + 12);
  if (compression != 0) fail_png("压缩方法必须为 0");
  if (filter != 0) fail_png("过滤方法必须为 0");
  if (interlace != 0) fail_png("不接受交错(interlace=" + std::to_string(interlace) + ")");
  if (bit_depth != 8) fail_png("只接受 8 bit 通道，实际 " + std::to_string(bit_depth));
  if (color_type != 0 && color_type != 2 && color_type != 3 && color_type != 4 &&
      color_type != 6) {
    fail_png("不支持的色彩类型 " + std::to_string(color_type));
  }
  if (width < 1 || height < 1) fail_png("宽高必须 >= 1");
  if (width > kMaxDimension || height > kMaxDimension) {
    fail_png("宽高超过 " + std::to_string(kMaxDimension));
  }
  if (static_cast<std::int64_t>(width) * static_cast<std::int64_t>(height) > kMaxArea) {
    fail_png("像素面积超过 2^22");
  }
}

int channels_of(int color_type) {
  switch (color_type) {
    case 0:
    case 3:
      return 1;
    case 2:
      return 3;
    case 4:
      return 2;
    default:
      return 4;
  }
}

int paeth(int left, int up, int up_left) {
  const int estimate = left + up - up_left;
  const int dist_left = estimate > left ? estimate - left : left - estimate;
  const int dist_up = estimate > up ? estimate - up : up - estimate;
  const int dist_up_left = estimate > up_left ? estimate - up_left : up_left - estimate;
  if (dist_left <= dist_up && dist_left <= dist_up_left) return left;
  return dist_up <= dist_up_left ? up : up_left;
}

void write_row(PngImage& image, const std::vector<std::uint8_t>& row, int y, int width,
               int color_type, int channels, const std::string& plte, const std::string& trns,
               bool has_trns, int trns_length) {
  for (int x = 0; x < width; ++x) {
    const std::size_t base = static_cast<std::size_t>(x) * static_cast<std::size_t>(channels);
    const std::size_t out = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                             static_cast<std::size_t>(x)) * 4;
    switch (color_type) {
      case 0: {
        const std::uint8_t gray = row[base];
        std::uint8_t alpha = 255;
        if (has_trns && trns_length == 2) {
          const int key = (static_cast<int>(byte_at(trns, 0)) << 8) |
                          static_cast<int>(byte_at(trns, 1));
          if ((key & 0xFF) == gray) alpha = 0;
        }
        image.rgba[out] = gray;
        image.rgba[out + 1] = gray;
        image.rgba[out + 2] = gray;
        image.rgba[out + 3] = alpha;
        break;
      }
      case 2: {
        const std::uint8_t red = row[base];
        const std::uint8_t green = row[base + 1];
        const std::uint8_t blue = row[base + 2];
        std::uint8_t alpha = 255;
        if (has_trns && trns_length == 6) {
          const int key_red = ((static_cast<int>(byte_at(trns, 0)) << 8) |
                               static_cast<int>(byte_at(trns, 1))) & 0xFF;
          const int key_green = ((static_cast<int>(byte_at(trns, 2)) << 8) |
                                 static_cast<int>(byte_at(trns, 3))) & 0xFF;
          const int key_blue = ((static_cast<int>(byte_at(trns, 4)) << 8) |
                                static_cast<int>(byte_at(trns, 5))) & 0xFF;
          if (key_red == red && key_green == green && key_blue == blue) alpha = 0;
        }
        image.rgba[out] = red;
        image.rgba[out + 1] = green;
        image.rgba[out + 2] = blue;
        image.rgba[out + 3] = alpha;
        break;
      }
      case 3: {
        const std::size_t index = row[base];
        const std::size_t entries = plte.size() / 3;
        if (index >= entries) {
          fail_png("调色板索引 " + std::to_string(index) + " 越过 PLTE 项数 " +
                   std::to_string(entries));
        }
        std::uint8_t alpha = 255;
        if (has_trns && index < static_cast<std::size_t>(trns_length)) {
          alpha = byte_at(trns, index);
        }
        image.rgba[out] = byte_at(plte, index * 3);
        image.rgba[out + 1] = byte_at(plte, index * 3 + 1);
        image.rgba[out + 2] = byte_at(plte, index * 3 + 2);
        image.rgba[out + 3] = alpha;
        break;
      }
      case 4: {
        const std::uint8_t gray = row[base];
        image.rgba[out] = gray;
        image.rgba[out + 1] = gray;
        image.rgba[out + 2] = gray;
        image.rgba[out + 3] = row[base + 1];
        break;
      }
      default: {
        image.rgba[out] = row[base];
        image.rgba[out + 1] = row[base + 1];
        image.rgba[out + 2] = row[base + 2];
        image.rgba[out + 3] = row[base + 3];
        break;
      }
    }
  }
}

PngImage unfilter(const std::vector<std::uint8_t>& raw, int width, int height, int color_type,
                  int channels, const std::string& plte, const std::string& trns, bool has_trns,
                  int trns_length) {
  const std::size_t stride = static_cast<std::size_t>(width) * static_cast<std::size_t>(channels);
  const std::size_t channel = static_cast<std::size_t>(channels);
  std::vector<std::uint8_t> previous(stride, 0);
  std::vector<std::uint8_t> current(stride, 0);
  PngImage image;
  image.width = width;
  image.height = height;
  image.rgba.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4, 0);
  std::size_t offset = 0;
  for (int row = 0; row < height; ++row) {
    const int filter = raw[offset++];
    if (filter > 4) {
      fail_png("行过滤器字节必须是 0..4，实际 " + std::to_string(filter));
    }
    std::copy(raw.begin() + static_cast<std::ptrdiff_t>(offset),
              raw.begin() + static_cast<std::ptrdiff_t>(offset + stride), current.begin());
    offset += stride;
    for (std::size_t index = 0; index < stride; ++index) {
      const int left = index >= channel ? current[index - channel] : 0;
      const int up = previous[index];
      const int up_left = index >= channel ? previous[index - channel] : 0;
      int value = current[index];
      switch (filter) {
        case 1:
          value += left;
          break;
        case 2:
          value += up;
          break;
        case 3:
          value += (left + up) / 2;
          break;
        case 4:
          value += paeth(left, up, up_left);
          break;
        default:
          break;
      }
      current[index] = static_cast<std::uint8_t>(value & 0xFF);
    }
    write_row(image, current, row, width, color_type, channels, plte, trns, has_trns, trns_length);
    previous.swap(current);
  }
  return image;
}

}  // namespace

bool has_png_signature(const std::string& bytes) {
  if (bytes.size() < 8) return false;
  for (std::size_t index = 0; index < 8; ++index) {
    if (bytes[index] != kSignature[index]) return false;
  }
  return true;
}

std::uint32_t png_crc32(const std::string& bytes, std::size_t offset, std::size_t length) {
  std::uint32_t crc = 0xFFFFFFFFu;
  for (std::size_t index = 0; index < length; ++index) {
    crc = crc_table()[(crc ^ byte_at(bytes, offset + index)) & 0xFFu] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

PngHeader read_png_header(const std::string& bytes) {
  check_signature(bytes);
  const std::size_t ihdr_start = 8 + 8;
  // 顺序：够读类型 → 类型确实是 IHDR → 才查这个 chunk 自己的长度与完整性。
  // 反过来的话，一份只有签名加一个零长度辅助块的文件（已有 20 字节，足够读类型）会被报成
  // "IHDR 被截断"，而真正的问题是首块不是 IHDR——完整解码路径给的正是后者。
  // 依赖某个 chunk 的取值检查，必须先确认该 chunk 已经出现。
  if (bytes.size() < 8 + 8 + 4) fail_png("IHDR 被截断");
  if (chunk_type_of(bytes, 8 + 4) != "IHDR") fail_png("IHDR 必须唯一且排第一");
  // 完整性按**块自己声明的长度**判，而不是按 IHDR 应有的 13：一份声明长度为 5 但数据与 CRC
  // 都齐全的 IHDR 是"长度非法"，不是"被截断"。按 13 判会把后者说成前者，而完整解码路径
  // 对同一份字节报的正是长度错。
  const std::uint32_t declared = uint32_at(bytes, 8);
  if (declared > 0x7FFFFFFFu) fail_png("chunk 长度最高位为 1");
  // 用"剩余字节"比较，不用 `start + declared + 4`：declared 是 uint32，最大到 4 GiB，
  // 而在 32 位 size_t 上这个加法会回绕成一个小值，把明显截断的输入判成完整。
  // 余量只做一次 size_t 减法（bytes.size() >= ihdr_start 这里恒成立）。
  const std::size_t remaining = bytes.size() - ihdr_start;
  if (declared > remaining || remaining - declared < 4) fail_png("IHDR 被截断");
  const std::size_t declared_size = static_cast<std::size_t>(declared);
  if (uint32_at(bytes, ihdr_start + declared_size)
      != png_crc32(bytes, 8 + 4, declared_size + 4)) {
    fail_png("chunk IHDR 的 CRC 不符");
  }
  if (declared != 13) fail_png("IHDR 长度必须是 13");
  check_ihdr(bytes, ihdr_start);
  PngHeader header;
  header.width = static_cast<int>(uint32_at(bytes, ihdr_start));
  header.height = static_cast<int>(uint32_at(bytes, ihdr_start + 4));
  return header;
}

PngImage decode_png(const std::string& bytes) {
  check_signature(bytes);
  std::size_t offset = 8;
  bool saw_ihdr = false;
  bool saw_iend = false;
  bool saw_plte = false;
  bool saw_trns = false;
  bool saw_idat = false;
  bool idat_started = false;
  bool idat_ended = false;
  int width = 0;
  int height = 0;
  int color_type = 0;
  bool has_trns = false;
  int trns_length = -1;
  std::string trns;
  std::string plte;
  std::string idat;
  while (offset < bytes.size()) {
    if (offset + 8 > bytes.size()) fail_png("chunk 头被截断");
    const std::size_t length = uint32_at(bytes, offset);
    if (length > 0x7FFFFFFFu) fail_png("chunk 长度最高位为 1");
    // 用「剩余字节」比较而不是 offset+8+length+4：后者在 32 位 size_t 上会回绕，
    // 一个 0x7FFFFFFF 的声明长度就能把边界检查整段吃掉。
    const std::size_t remaining = bytes.size() - offset;
    if (remaining < 12 || length > remaining - 12) fail_png("chunk 声明长度越过文件尾");
    const std::string type = chunk_type_of(bytes, offset + 4);
    const std::size_t data_start = offset + 8;
    const std::size_t data_end = data_start + length;
    if (uint32_at(bytes, data_end) != png_crc32(bytes, offset + 4, length + 4)) {
      fail_png("chunk " + type + " 的 CRC 不符");
    }
    const bool critical = type[0] >= 'A' && type[0] <= 'Z';
    // IHDR 之后的每个块都依赖它给出的色彩类型；IHDR 之前出现任何别的块时，"按色彩类型
    // 判 PLTE/tRNS"用的是尚未定义的值（初值 0），会报出与真实原因无关的长度错。
    // 规范只允许 IHDR 排第一，所以这里直接按顺序错误拒绝。
    if (!saw_ihdr && type != "IHDR") {
      fail_png("IHDR 必须唯一且排第一");
    }
    if (type == "IHDR") {
      if (saw_ihdr || offset != 8) fail_png("IHDR 必须唯一且排第一");
      if (length != 13) fail_png("IHDR 长度必须是 13");
      saw_ihdr = true;
      check_ihdr(bytes, data_start);
      width = static_cast<int>(uint32_at(bytes, data_start));
      height = static_cast<int>(uint32_at(bytes, data_start + 4));
      color_type = byte_at(bytes, data_start + 9);
    } else if (type == "PLTE") {
      if (saw_plte) fail_png("PLTE 至多一个");
      if (idat_started) fail_png("PLTE 必须早于第一个 IDAT");
      if (saw_trns) fail_png("tRNS 存在时 PLTE 必须更早");
      if (color_type == 0 || color_type == 4) {
        fail_png("色彩类型 " + std::to_string(color_type) + " 不得有 PLTE");
      }
      if (length % 3 != 0 || length < 3 || length > 768) {
        fail_png("PLTE 长度必须是 3 的倍数且项数 1..256");
      }
      saw_plte = true;
      plte = bytes.substr(data_start, length);
    } else if (type == "tRNS") {
      if (saw_trns) fail_png("tRNS 至多一个");
      if (idat_started) fail_png("tRNS 必须早于第一个 IDAT");
      if (color_type == 4 || color_type == 6) {
        fail_png("色彩类型 " + std::to_string(color_type) + " 不得有 tRNS");
      }
      if (color_type == 3) {
        // PLTE 还没出现时"长度是否超过 PLTE 项数"没有定义：该报的是顺序错，不是长度错。
        if (!saw_plte) fail_png("tRNS 存在时 PLTE 必须更早");
        const std::size_t entries = plte.size() / 3;
        if (length > entries) fail_png("tRNS 长度超过 PLTE 项数");
      } else if (color_type == 0) {
        if (length != 2) fail_png("色彩类型 0 的 tRNS 必须恰为 2 字节");
      } else if (color_type == 2) {
        if (length != 6) fail_png("色彩类型 2 的 tRNS 必须恰为 6 字节");
      }
      saw_trns = true;
      has_trns = true;
      trns_length = static_cast<int>(length);
      trns = bytes.substr(data_start, length);
    } else if (type == "IDAT") {
      if (idat_ended) fail_png("IDAT 必须连续出现");
      idat_started = true;
      saw_idat = true;
      // An indexed image without a palette cannot decode. Keep scanning for
      // structural and CRC errors, including a PLTE that appears after IDAT.
      if (color_type != 3 || saw_plte) idat.append(bytes, data_start, length);
    } else if (type == "IEND") {
      // 不可达：见到 IEND 的分支在下面直接 break。保留这句只为与 Java PngReader.java:263-265
    // 的判定一一对应（对齐留痕，不是活代码）。
    if (saw_iend) fail_png("IEND 至多一个");
      if (length != 0) fail_png("IEND 的长度必须为 0");
      saw_iend = true;
      if (data_end + 4 != bytes.size()) fail_png("IEND 之后不得有任何字节");
      break;
    } else if (critical) {
      fail_png("未知的 critical chunk: " + type);
    }
    if (idat_started && type != "IDAT" && type != "IEND") idat_ended = true;
    offset = data_end + 4;
  }
  if (!saw_ihdr) fail_png("缺少 IHDR");
  if (!saw_iend) fail_png("缺少 IEND");
  if (!saw_idat) fail_png("缺少 IDAT");
  if (color_type == 3 && !saw_plte) fail_png("色彩类型 3 必须有 PLTE");
  const int channels = channels_of(color_type);
  const std::size_t expected = static_cast<std::size_t>(height) *
                               (1 + static_cast<std::size_t>(width) * static_cast<std::size_t>(channels));
  const std::vector<std::uint8_t> inflated = inflate_zlib_exact(idat, expected);
  return unfilter(inflated, width, height, color_type, channels, plte, trns, has_trns, trns_length);
}

}  // namespace texel
