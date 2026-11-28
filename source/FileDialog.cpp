#include "FileDialog.h"

#include <cstdint>
#include <mutex>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h first: commdlg.h and objbase.h depend on its declarations.
#include <commdlg.h>
#include <objbase.h>

#include <vector>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <utility>

extern char **environ;  // POSIX global, passed to posix_spawnp
#endif

// Gives FileDialog.cpp access to FileDialogCancel's state without exposing it
// in the header's public interface.
class FileDialogRunner {
 public:
  static std::mutex &Mutex(FileDialogCancel &c) { return c.mutex_; }
  static bool &Cancelled(FileDialogCancel &c) { return c.cancelled_; }
  static std::int64_t &Native(FileDialogCancel &c) { return c.native_; }
};

namespace {

#ifdef _WIN32

// Closing a common dialog's window behaves exactly like pressing Cancel. Only
// visible windows are touched: COM keeps hidden helper windows on the thread.
BOOL CALLBACK CloseVisibleWindow(HWND window, LPARAM) {
  if (IsWindowVisible(window)) PostMessageW(window, WM_CLOSE, 0, 0);
  return TRUE;
}

std::string WideToUtf8(const wchar_t *wide) {
  const int length =
      WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
  if (length <= 1) return {};
  std::string utf8(static_cast<std::size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8.data(), length, nullptr,
                      nullptr);
  utf8.resize(static_cast<std::size_t>(length) - 1u);  // drop the NUL
  return utf8;
}

// The dialogs run on a worker thread, which needs its own (single-threaded)
// COM apartment for the shell parts of the dialog.
class ComApartment {
 public:
  ComApartment()
      : ok_(SUCCEEDED(CoInitializeEx(
            nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) {}
  ~ComApartment() {
    if (ok_) CoUninitialize();
  }
  ComApartment(const ComApartment &) = delete;
  ComApartment &operator=(const ComApartment &) = delete;

 private:
  bool ok_;
};

FileDialogResult RunDialog(FileDialogCancel &cancel, bool save) {
  const ComApartment com;

  // Register this thread so cancel() can find the dialog's window.
  {
    const std::scoped_lock lock(FileDialogRunner::Mutex(cancel));
    if (FileDialogRunner::Cancelled(cancel)) return {};
    FileDialogRunner::Native(cancel) = GetCurrentThreadId();
  }

  // Long enough for extended-length paths.
  std::vector<wchar_t> buffer(32768, L'\0');

  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = nullptr;  // worker thread: no cross-thread owner window
  ofn.lpstrFile = buffer.data();
  ofn.nMaxFile = static_cast<DWORD>(buffer.size());
  ofn.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST;

  BOOL chosen = FALSE;
  if (save) {
    // Overwrite confirmation is done by the app itself (SaveOutput), so the
    // dialog's own prompt is left off to avoid asking twice.
    ofn.lpstrFilter = L"C/C++ header (*.h)\0*.h\0All files (*.*)\0*.*\0";
    ofn.lpstrDefExt = L"h";
    chosen = GetSaveFileNameW(&ofn);
  } else {
    ofn.lpstrFilter = L"All files (*.*)\0*.*\0";
    ofn.Flags |= OFN_FILEMUSTEXIST;
    chosen = GetOpenFileNameW(&ofn);
  }
  const DWORD dialog_error = chosen ? 0 : CommDlgExtendedError();

  bool cancelled = false;
  {
    const std::scoped_lock lock(FileDialogRunner::Mutex(cancel));
    FileDialogRunner::Native(cancel) = 0;
    cancelled = FileDialogRunner::Cancelled(cancel);
  }

  if (chosen && !cancelled) {
    return {.kind = FileDialogResult::Kind::Selected,
            .path = WideToUtf8(buffer.data())};
  }
  // CommDlgExtendedError() is 0 when the user (or cancel()) closed it.
  return {.kind = cancelled || dialog_error == 0
                      ? FileDialogResult::Kind::Cancelled
                      : FileDialogResult::Kind::Unavailable,
          .path = {}};
}

#else

// RunTool() outcomes other than the tool's own exit status (0..255).
constexpr int kToolMissing = -1;    // could not be started (not installed)
constexpr int kToolFailed = -2;     // pipe/spawn/wait error or killed
constexpr int kToolCancelled = -3;  // stopped by FileDialogCancel::cancel()

// Runs `argv` directly (no shell) with its stdout captured into `output` and
// stderr discarded. The child's PID is registered with `cancel` while it runs,
// so cancel() can terminate it. Returns the exit status or one of the kTool*
// values above.
int RunTool(FileDialogCancel &cancel, const char *const *argv,
            std::string &output) {
  int fds[2];
  if (pipe(fds) != 0) return kToolFailed;
  // Close-on-exec so neither end leaks into this or any other child; the
  // dup2() onto the child's stdout below is not affected by the flag.
  fcntl(fds[0], F_SETFD, FD_CLOEXEC);
  fcntl(fds[1], F_SETFD, FD_CLOEXEC);

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                   O_WRONLY, 0);

  pid_t pid = 0;
  int spawn_error = 0;
  {
    // Spawn under the lock so cancel() either sees the PID or has already
    // marked the token cancelled (and the tool is never started).
    const std::scoped_lock lock(FileDialogRunner::Mutex(cancel));
    if (FileDialogRunner::Cancelled(cancel)) {
      spawn_error = ECANCELED;
    } else {
      // posix_spawnp does not modify argv; the cast only adapts to its C
      // signature.
      spawn_error = posix_spawnp(&pid, argv[0], &actions, nullptr,
                                 const_cast<char *const *>(argv), environ);
      if (spawn_error == 0) FileDialogRunner::Native(cancel) = pid;
    }
  }
  posix_spawn_file_actions_destroy(&actions);
  close(fds[1]);

  if (spawn_error != 0) {
    close(fds[0]);
    return spawn_error == ECANCELED ? kToolCancelled : kToolMissing;
  }

  char chunk[4096];
  for (;;) {
    const ssize_t got = read(fds[0], chunk, sizeof(chunk));
    if (got > 0) {
      output.append(chunk, static_cast<std::size_t>(got));
    } else if (got == 0 || errno != EINTR) {
      break;
    }
  }
  close(fds[0]);

  // Unregister before reaping: until waitpid() returns the PID belongs to our
  // (at worst zombie) child, so a concurrent kill() can never hit an unrelated
  // process that reused it.
  bool cancelled = false;
  {
    const std::scoped_lock lock(FileDialogRunner::Mutex(cancel));
    FileDialogRunner::Native(cancel) = 0;
    cancelled = FileDialogRunner::Cancelled(cancel);
  }

  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) return kToolFailed;
  }
  if (cancelled) return kToolCancelled;
  return WIFEXITED(status) ? WEXITSTATUS(status) : kToolFailed;
}

FileDialogResult RunDialog(FileDialogCancel &cancel, bool save) {
  static constexpr const char *kZenityOpen[] = {
      "zenity", "--file-selection", "--title=Choose a file", nullptr};
  static constexpr const char *kZenitySave[] = {
      "zenity", "--file-selection", "--save", "--title=Save header", nullptr};
  static constexpr const char *kKdialogOpen[] = {"kdialog", "--getopenfilename",
                                                 ".", nullptr};
  static constexpr const char *kKdialogSave[] = {"kdialog", "--getsavefilename",
                                                 ".", nullptr};

  // Each tool's exit status: 0 = chosen, 1 = cancelled. Anything else (not
  // installed, no display, ...) falls through to the next tool.
  const char *const *const tools[] = {save ? kZenitySave : kZenityOpen,
                                      save ? kKdialogSave : kKdialogOpen};
  for (const char *const *argv : tools) {
    std::string output;
    const int status = RunTool(cancel, argv, output);
    if (status == kToolCancelled || status == 1) return {};
    if (status == 0) {
      while (!output.empty() &&
             (output.back() == '\n' || output.back() == '\r')) {
        output.pop_back();
      }
      if (output.empty()) return {};  // nothing chosen: treat as cancel
      return {.kind = FileDialogResult::Kind::Selected,
              .path = std::move(output)};
    }
  }
  return {.kind = FileDialogResult::Kind::Unavailable, .path = {}};
}

#endif

}  // namespace

void FileDialogCancel::cancel() noexcept {
  const std::scoped_lock lock(mutex_);
  cancelled_ = true;
  if (native_ == 0) return;
#ifdef _WIN32
  EnumThreadWindows(static_cast<DWORD>(native_), CloseVisibleWindow, 0);
#else
  kill(static_cast<pid_t>(native_), SIGTERM);
#endif
}

FileDialogResult ShowOpenFileDialog(FileDialogCancel &cancel) {
  try {
    return RunDialog(cancel, false);
  } catch (...) {
    return {.kind = FileDialogResult::Kind::Unavailable, .path = {}};
  }
}

FileDialogResult ShowSaveFileDialog(FileDialogCancel &cancel) {
  try {
    return RunDialog(cancel, true);
  } catch (...) {
    return {.kind = FileDialogResult::Kind::Unavailable, .path = {}};
  }
}
