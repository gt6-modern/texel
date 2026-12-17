#include "core/num.h"

#include <cstddef>

namespace texel {
namespace {

bool is_digit(char ch) { return ch >= '0' && ch <= '9'; }

constexpr std::int64_t kMax = INT64_MAX;
constexpr std::int64_t kMin = INT64_MIN;

NumInfo not_integral() { return NumInfo{false, false, 0}; }

NumInfo out_of_range() { return NumInfo{true, false, 0}; }

}  // namespace

NumInfo analyze_number(const std::string& lexeme) {
  const std::size_t length = lexeme.size();
  std::size_t index = 0;
  bool negative = false;
  if (index < length && lexeme[index] == '-') {
    negative = true;
    ++index;
  }

  std::string digits;
  digits.reserve(length);
  std::size_t integer_digits = 0;
  while (index < length && is_digit(lexeme[index])) {
    digits.push_back(lexeme[index]);
    ++integer_digits;
    ++index;
  }
  std::size_t fraction_digits = 0;
  if (index < length && lexeme[index] == '.') {
    ++index;
    while (index < length && is_digit(lexeme[index])) {
      digits.push_back(lexeme[index]);
      ++fraction_digits;
      ++index;
    }
  }

  std::int64_t exponent = 0;
  if (index < length && (lexeme[index] == 'e' || lexeme[index] == 'E')) {
    ++index;
    bool negative_exponent = false;
    if (index < length && (lexeme[index] == '+' || lexeme[index] == '-')) {
      negative_exponent = lexeme[index] == '-';
      ++index;
    }
    std::int64_t magnitude = 0;
    while (index < length && is_digit(lexeme[index])) {
      // 指数本身可以长得离谱；决定性的比较只用到有限量，故饱和即可。
      if (magnitude < 100000000LL) magnitude = magnitude * 10 + (lexeme[index] - '0');
      ++index;
    }
    exponent = negative_exponent ? -magnitude : magnitude;
  }
  if (integer_digits == 0) return not_integral();

  std::size_t first_significant = 0;
  while (first_significant < digits.size() && digits[first_significant] == '0') {
    ++first_significant;
  }
  if (first_significant == digits.size()) {
    // 全部数字都是 0：值与符号无关，恒为整数 0（含 -0、0.0、0e5）。
    return NumInfo{true, true, 0};
  }

  const std::string significant = digits.substr(first_significant);
  const std::int64_t scale =
      exponent - static_cast<std::int64_t>(fraction_digits);

  std::string magnitude_digits;
  if (scale >= 0) {
    magnitude_digits = significant;
  } else {
    const std::int64_t drop = -scale;
    if (drop > static_cast<std::int64_t>(significant.size())) {
      // 绝对值 < 1 且不为 0，不可能是整数。
      return not_integral();
    }
    const std::size_t cut = static_cast<std::size_t>(drop);
    for (std::size_t position = significant.size() - cut; position < significant.size();
         ++position) {
      if (significant[position] != '0') return not_integral();
    }
    magnitude_digits = significant.substr(0, significant.size() - cut);
    if (magnitude_digits.empty()) return NumInfo{true, true, 0};
  }

  const std::int64_t total_digits =
      static_cast<std::int64_t>(magnitude_digits.size()) + (scale > 0 ? scale : 0);
  if (total_digits > 19) return out_of_range();

  std::int64_t value = 0;
  bool overflow = false;
  for (const char digit : magnitude_digits) {
    const std::int64_t add = digit - '0';
    if (value > (kMax - add) / 10) {
      overflow = true;
      break;
    }
    value = value * 10 + add;
  }
  if (!overflow) {
    for (std::int64_t step = 0; step < scale; ++step) {
      if (value > kMax / 10) {
        overflow = true;
        break;
      }
      value = value * 10;
    }
  }
  if (overflow) {
    // 下界的唯一特例：-9223372036854775808 的幅值超出 long 正半轴，但它本身合法。
    // scale < 0 的分支已经把小数末尾的零裁掉，magnitude_digits 就是最终幅值，
    // 所以 -9223372036854775808.0 / .00 与整数写法等价。scale > 0 额外乘 10^scale，
    // 幅值只会更大，仍须拒绝。
    if (negative && scale <= 0 && magnitude_digits == "9223372036854775808") {
      return NumInfo{true, true, kMin};
    }
    return out_of_range();
  }
  if (negative) value = -value;
  return NumInfo{true, true, value};
}

}  // namespace texel
