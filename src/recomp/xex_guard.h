#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace n3 {

inline constexpr std::string_view kSupportedXexSha256 =
    "0fe8973b6ff45d3f8bd03a51a8c0d8cdf278b3d43e793497777e075f4e94a804";

// Accept only an existing, bounded regular file with the expected SHA-256.
bool VerifyFileSha256(const std::filesystem::path& path, std::string_view expected,
                      std::string& error);

// The recompiled code and the hook addresses belong to <root>/default.xex, so
// nothing may stand in for it or patch it: another title.entry, an overlay laid
// over game:, or a default.xexp beside it, which the SDK applies on load.
bool VerifyGameExecutable(const std::filesystem::path& root, std::string_view entry,
                          const std::filesystem::path& overlay, std::string_view expected,
                          std::string& error);

}  // namespace n3
