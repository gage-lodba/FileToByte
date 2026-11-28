#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

// File-system helpers shared by the converter, the UI and the tests. Nothing
// here depends on ImGui, so it is unit-testable on its own.

// Interprets `utf8` as UTF-8 and builds a native path. std::filesystem converts
// to the wide native string on Windows, so opening the returned path makes the
// CRT use the wide API and non-ASCII file names work. Returns std::nullopt when
// the bytes cannot be represented as a native path (e.g. invalid UTF-8 on
// Windows) instead of throwing. An empty input yields an empty path.
[[nodiscard]] std::optional<std::filesystem::path> PathFromUtf8(
    std::string_view utf8) noexcept;

// Derives a valid C identifier ([A-Za-z][A-Za-z0-9_]*) from the file-name stem
// of a UTF-8 path: "assets/My Font-Bold.ttf" -> "My_Font_Bold". Runs of
// characters that are not allowed collapse into one '_'; a stem that does not
// start with a letter is prefixed with "file_"; an empty stem gives "data".
[[nodiscard]] std::string ArrayNameFromPath(std::string_view utf8_path);

enum class SaveStatus {
  Ok,
  EmptyPath,     // no output path given
  InvalidPath,   // the path bytes are not representable on this platform
  IsDirectory,   // the output path names a directory
  SameAsInput,   // the output path is the file the output was generated from
  Exists,        // the file exists and `overwrite` was false (ask the user)
  OpenFailed,    // could not create the temporary file next to the target
  WriteFailed,   // writing or flushing the temporary file failed
  RenameFailed,  // could not move the temporary file over the target
};

// Human-readable, static-lifetime message for `status`. Never nullptr.
[[nodiscard]] const char *SaveStatusMessage(SaveStatus status) noexcept;

// Writes `data` to `output_utf8` atomically: the bytes go to a temporary file
// in the same directory, which then replaces the target, so a failed write
// never leaves a truncated file behind. Refuses to write over `input_utf8` (the
// file the output was generated from; may be empty to skip the check). An
// existing target is only replaced when `overwrite` is true; otherwise
// SaveStatus::Exists is returned so the caller can ask first.
[[nodiscard]] SaveStatus SaveOutput(std::string_view output_utf8,
                                    std::string_view data,
                                    std::string_view input_utf8,
                                    bool overwrite) noexcept;
