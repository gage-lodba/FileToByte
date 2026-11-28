#pragma once

#include <cstdint>
#include <mutex>
#include <string>

// Native "open file" / "save file" dialogs. Both block until the dialog
// closes, so the UI runs them on a worker thread (they never touch ImGui or
// GLFW). Windows uses the common item dialogs (comdlg32); other platforms run
// zenity or, failing that, kdialog.

struct FileDialogResult {
  enum class Kind {
    Selected,     // `path` holds the chosen file (UTF-8)
    Cancelled,    // closed without choosing, or cancelled via FileDialogCancel
    Unavailable,  // no dialog could be shown (`path` is empty)
  };
  Kind kind = Kind::Cancelled;
  std::string path;
};

// Lets another thread close a dialog that is still open, e.g. when the app
// quits while the user has not answered it yet. Share one instance between the
// thread showing the dialog and the one that may cancel it (std::shared_ptr),
// and use a fresh instance per dialog: once cancelled it stays cancelled.
class FileDialogCancel {
 public:
  // Closes the dialog if it is open and makes a dialog that has not opened yet
  // return Cancelled immediately. Thread-safe and idempotent. On Windows the
  // dialog's window may not exist yet when this is called, so call it again
  // until the dialog's thread has finished.
  void cancel() noexcept;

 private:
  friend class FileDialogRunner;  // FileDialog.cpp: registers the dialog

  std::mutex mutex_;
  bool cancelled_ = false;
  // The open dialog: its process ID (POSIX) or its thread ID (Windows); 0 when
  // no dialog is open.
  std::int64_t native_ = 0;
};

[[nodiscard]] FileDialogResult ShowOpenFileDialog(FileDialogCancel &cancel);
[[nodiscard]] FileDialogResult ShowSaveFileDialog(FileDialogCancel &cancel);
