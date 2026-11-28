#include "FileOps.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>

namespace fs = std::filesystem;

namespace {

constexpr bool IsAsciiAlpha(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

constexpr bool IsIdentifierChar(char c) {
  return IsAsciiAlpha(c) || (c >= '0' && c <= '9') || c == '_';
}

// A sibling of `target` that no other writer is likely to pick: the random
// part guards against other processes, the counter against this one.
fs::path TemporarySibling(const fs::path &target) {
  static std::atomic<std::uint32_t> counter{0};
  std::random_device device;
  const std::uint64_t unique =
      (static_cast<std::uint64_t>(device()) << 32) | counter.fetch_add(1);

  constexpr char kHex[] = "0123456789abcdef";
  std::string suffix = ".ftb-tmp-";
  for (int shift = 60; shift >= 0; shift -= 4) {
    suffix += kHex[(unique >> shift) & 0xfu];
  }

  fs::path temporary = target;
  temporary += suffix;
  return temporary;
}

}  // namespace

std::optional<fs::path> PathFromUtf8(std::string_view utf8) noexcept {
  try {
    if (utf8.empty()) return fs::path{};
    const auto *begin = reinterpret_cast<const char8_t *>(utf8.data());
    return fs::path(std::u8string(begin, begin + utf8.size()));
  } catch (...) {
    // Invalid UTF-8 (Windows converts to UTF-16 and throws) or bad_alloc.
    return std::nullopt;
  }
}

std::string ArrayNameFromPath(std::string_view utf8_path) {
  // Work on the raw bytes rather than std::filesystem so invalid UTF-8 cannot
  // throw. Both separators are accepted on every platform.
  const std::size_t slash = utf8_path.find_last_of("/\\");
  std::string_view stem =
      slash == std::string_view::npos ? utf8_path : utf8_path.substr(slash + 1);
  // Drop the last extension, but keep dot-files such as ".bashrc" intact.
  if (const std::size_t dot = stem.find_last_of('.');
      dot != std::string_view::npos && dot > 0) {
    stem = stem.substr(0, dot);
  }

  std::string name;
  name.reserve(stem.size());
  for (const char c : stem) {
    if (IsIdentifierChar(c)) {
      name += c;
    } else if (!name.empty() && name.back() != '_') {
      name += '_';
    }
  }
  while (!name.empty() && name.back() == '_') name.pop_back();

  if (name.empty()) return "data";
  if (!IsAsciiAlpha(name.front())) name.insert(0, "file_");
  return name;
}

const char *SaveStatusMessage(SaveStatus status) noexcept {
  switch (status) {
    case SaveStatus::Ok:
      return "";
    case SaveStatus::EmptyPath:
      return "Enter an output path first";
    case SaveStatus::InvalidPath:
      return "The output path is not a valid file name";
    case SaveStatus::IsDirectory:
      return "The output path is a directory";
    case SaveStatus::SameAsInput:
      return "The output path is the input file; refusing to overwrite it";
    case SaveStatus::Exists:
      return "The output file already exists";
    case SaveStatus::OpenFailed:
      return "Failed to create the output file";
    case SaveStatus::WriteFailed:
      return "Failed to write the output file";
    case SaveStatus::RenameFailed:
      return "Failed to replace the output file";
  }
  return "";
}

SaveStatus SaveOutput(std::string_view output_utf8, std::string_view data,
                      std::string_view input_utf8, bool overwrite) noexcept {
  if (output_utf8.empty()) return SaveStatus::EmptyPath;
  const std::optional<fs::path> target = PathFromUtf8(output_utf8);
  if (!target) return SaveStatus::InvalidPath;

  try {
    std::error_code error;
    if (fs::is_directory(*target, error)) return SaveStatus::IsDirectory;

    // equivalent() compares the files themselves (device + inode / file ID),
    // so "./in.bin", a symlink or a different case on Windows all match.
    if (!input_utf8.empty()) {
      if (const std::optional<fs::path> input = PathFromUtf8(input_utf8);
          input && fs::equivalent(*input, *target, error) && !error) {
        return SaveStatus::SameAsInput;
      }
    }

    const bool exists = fs::exists(*target, error);
    if (exists && !overwrite) return SaveStatus::Exists;

    const fs::path temporary = TemporarySibling(*target);
    {
      std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
      if (!file.is_open()) return SaveStatus::OpenFailed;
      file.write(data.data(), static_cast<std::streamsize>(data.size()));
      file.close();
      if (!file) {
        fs::remove(temporary, error);
        return SaveStatus::WriteFailed;
      }
    }

    // Keep the replaced file's permission bits (best effort): rename() would
    // otherwise leave the new file with the default creation mode.
    if (exists) {
      const fs::file_status status = fs::status(*target, error);
      if (!error) fs::permissions(temporary, status.permissions(), error);
    }

    // rename() replaces an existing target atomically on POSIX and via
    // MoveFileExW(MOVEFILE_REPLACE_EXISTING) on Windows.
    fs::rename(temporary, *target, error);
    if (error) {
      std::error_code ignored;
      fs::remove(temporary, ignored);
      return SaveStatus::RenameFailed;
    }
    return SaveStatus::Ok;
  } catch (...) {
    // bad_alloc from path manipulation or random_device failure.
    return SaveStatus::WriteFailed;
  }
}
