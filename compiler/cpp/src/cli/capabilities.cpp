#include "cli/capabilities.h"

namespace texel {

std::string capabilities_json() {
  return std::string("{\n")
      + "  \"capabilities_version\": 1,\n"
      + "  \"compiler_id\": \"io.github.texel.compiler.cpp\",\n"
      + "  \"compiler_version\": \"0.1.0\",\n"
      + "  \"conformance_profile\": \"pxl-v1\",\n"
      + "  \"language_versions\": [\n"
      + "    1\n"
      + "  ],\n"
      + "  \"error_code_ranges\": {\n"
      + "    \"1\": {\n"
      + "      \"min\": \"PXL001\",\n"
      + "      \"max\": \"PXL012\"\n"
      + "    }\n"
      + "  },\n"
      + "  \"png_input_profile\": \"pxl-png\"\n"
      + "}\n";
}

}  // namespace texel