#include <cstdio>
#include <string>

#include "core/sha256.h"

namespace {
int g_failures = 0;
void check(const std::string& actual, const std::string& expected, const std::string& name) {
  if (actual != expected) {
    std::printf("FAIL %s\n  want %s\n  got  %s\n", name.c_str(), expected.c_str(), actual.c_str());
    ++g_failures;
  }
}
}  // namespace

int main() {
  check(texel::sha256_hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256: empty");
  check(texel::sha256_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256: abc");
  check(texel::sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", "sha256: 56 bytes");
  check(texel::sha256_hex(std::string(1000000, 'a')),
        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "sha256: million a");
  if (g_failures != 0) {
    std::printf("%d sha256 checks failed\n", g_failures);
    return 1;
  }
  std::printf("sha256_tests: OK\n");
  return 0;
}
