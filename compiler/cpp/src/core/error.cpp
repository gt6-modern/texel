#include "core/error.h"

namespace texel {

void fail(const char* code, std::string detail) {
  throw PxlException{PxlError{code, std::move(detail)}};
}

std::string format_error(const PxlError& error) {
  return error.code + ": " + error.detail;
}

}  // namespace texel