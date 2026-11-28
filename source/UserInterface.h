#pragma once

#include <future>
#include <memory>
#include <optional>
#include <string>

#include "FTB.h"
#include "FileDialog.h"

// FileToByte's main window. Owns all UI state (no file-scope mutables) so
// render() may update it and the class is safe to instantiate more than once.
//
// Conversions and file dialogs run on worker threads (std::async); render()
// polls them each frame, so the window keeps drawing while they run. The
// destructor closes a Browse dialog that is still open, then waits for any
// worker that is still running (a conversion finishes within about a second).
class UserInterface {
 public:
  UserInterface() = default;
  ~UserInterface();

  UserInterface(const UserInterface &) = delete;
  UserInterface &operator=(const UserInterface &) = delete;

  void render();

  // Files dropped onto the window (GLFW drop callback; main thread, between
  // frames). The first path becomes the input file.
  void onFilesDropped(int count, const char **paths);

 private:
  // The inputs a conversion runs with. Copied to the worker thread, so the
  // user can keep editing the fields while it runs.
  struct Request {
    std::string file_path;
    std::string array_name;
    Encoding encoding = Encoding::U8;
  };

  enum class BrowseTarget { Input, Output };

  void renderMainWindow();
  void renderOverwritePopup();

  void requestConversion(Request request);
  void pollConversion();
  void applyResult(const Request &request, ConvertResult result);

  void startBrowse(BrowseTarget target);
  void pollBrowse();

  void setFilePath(std::string path);
  void onFilePathChanged();
  void save(bool overwrite);
  void setStatus(std::string text, bool is_error);

  [[nodiscard]] bool converting() const { return pending_.valid(); }

  // User inputs.
  std::string array_name_;
  std::string file_path_;
  std::string output_path_;
  Encoding encoding_ = Encoding::U8;
  // The name last derived from file_path_. While array_name_ still equals it
  // (i.e. the user has not typed their own), it follows the file path.
  std::string auto_array_name_;

  // Conversion in flight, and the one to start when it finishes (latest wins).
  std::future<ConvertResult> pending_;
  Request pending_request_;
  std::optional<Request> queued_;

  // Latest output and the exact inputs it was generated from. `output_` only
  // ever holds generated source: failures are reported through `status_`.
  std::string output_;
  // Truncated copy of output_ for display when output_ is very large (empty
  // otherwise). Copy/Save always use the full output_.
  std::string preview_;
  Request converted_;
  bool has_output_ = false;

  // File dialog in flight.
  std::future<FileDialogResult> browse_;
  // Shared with the dialog's worker thread so the destructor can close it.
  std::shared_ptr<FileDialogCancel> browse_cancel_;
  BrowseTarget browse_target_ = BrowseTarget::Input;

  std::string status_;
  bool status_is_error_ = false;
  bool open_overwrite_popup_ = false;
};
