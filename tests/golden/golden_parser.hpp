#pragma once

#include "golden/golden_types.hpp"

#include <filesystem>
#include <string_view>

namespace astrax::golden {

[[nodiscard]] GoldenParseResult parse_golden_string(
    std::string_view content,
    std::string_view source_name = "<memory>");

[[nodiscard]] GoldenParseResult parse_golden_file(const std::filesystem::path& path);

}  // namespace astrax::golden
