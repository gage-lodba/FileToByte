#include "UserInterface.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <chrono>
#include <exception>
#include <future>
#include <memory>
#include <new>
#include <string>
#include <utility>

#include "FileOps.h"
#include "Fonts.h"

namespace {

// Output larger than this is shown truncated: Dear ImGui's multi-line box
// rescans its whole buffer every frame, which gets slow for the ~100 MB a
// 16 MiB input produces. Copy/Save still use the full output.
constexpr std::size_t kPreviewLimit = 1024u * 1024u;

// Status line colours: red for errors, green for successes, amber for the
// "output is out of date" note.
constexpr ImVec4 kErrorColor = ImVec4(1.0f, 0.35f, 0.35f, 1.0f);
constexpr ImVec4 kSuccessColor = ImVec4(0.45f, 0.85f, 0.55f, 1.0f);
constexpr ImVec4 kWarningColor = ImVec4(1.0f, 0.75f, 0.3f, 1.0f);

constexpr const char *kOverwritePopup = "Overwrite file?";

template <typename T>
bool IsReady(const std::future<T> &future) {
  return future.valid() &&
         future.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

// Width of a button with `label`, so an input can leave room for it on the
// same line. Derived from the font and style, so it follows DPI scaling.
float ButtonWidth(const char *label) {
  return ImGui::CalcTextSize(label, nullptr, true).x +
         2.0f * ImGui::GetStyle().FramePadding.x;
}

// A full-width text input with a "Browse..." button to its right. Returns
// true when the text was edited; sets `browse_clicked` when the button was
// pressed.
bool InputWithBrowse(const char *id, std::string *text, bool browse_disabled,
                     bool &browse_clicked) {
  ImGui::PushID(id);
  const float button_width = ButtonWidth("Browse...");
  ImGui::SetNextItemWidth(-(button_width + ImGui::GetStyle().ItemSpacing.x));
  const bool edited = ImGui::InputText("##text", text);
  ImGui::SameLine();
  ImGui::BeginDisabled(browse_disabled);
  browse_clicked = ImGui::Button("Browse...");
  ImGui::EndDisabled();
  ImGui::PopID();
  return edited;
}

}  // namespace

UserInterface::~UserInterface() {
  // Quitting must not wait for the user to answer a Browse dialog: close it,
  // then let the future's destructor join the (now finishing) worker. cancel()
  // is repeated because on Windows the dialog's window may not exist yet the
  // first time; the bound keeps a wedged dialog from hanging shutdown forever.
  if (!browse_.valid() || !browse_cancel_) return;
  for (int attempt = 0; attempt < 100; ++attempt) {
    browse_cancel_->cancel();
    if (browse_.wait_for(std::chrono::milliseconds(50)) ==
        std::future_status::ready) {
      break;
    }
  }
}

void UserInterface::render() {
  pollConversion();
  pollBrowse();
  renderMainWindow();
}

void UserInterface::onFilesDropped(int count, const char **paths) {
  if (count < 1 || paths == nullptr || paths[0] == nullptr) return;
  setFilePath(paths[0]);
  if (count > 1) {
    setStatus("Only one file can be converted at a time; using the first",
              false);
  }
}

void UserInterface::renderMainWindow() {
  const ImGuiViewport *viewport = ImGui::GetMainViewport();

  ImGui::SetNextWindowPos(viewport->WorkPos);
  ImGui::SetNextWindowSize(viewport->WorkSize);

  constexpr ImGuiWindowFlags window_flags =
      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove |
      ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoTitleBar;

  // No p_open: the window has no title bar and cannot be closed by the user.
  if (!ImGui::Begin("File To Byte", nullptr, window_flags)) {
    ImGui::End();
    return;
  }

  const ImGuiStyle &style = ImGui::GetStyle();
  const float button_height = ImGui::GetFrameHeight();
  const bool browsing = browse_.valid();

  // Two equal columns laid out by hand: labels on one line, inputs on the next.
  // Each line holds only labels or only frames, so both columns share a text
  // baseline, and the vertical gaps are the normal ItemSpacing used by the
  // Output Path row below. (A table would add its own cell padding instead,
  // and the legacy Columns API is deprecated.)
  const float column_width =
      (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x) * 0.5f;
  const float second_column_x =
      ImGui::GetCursorPosX() + column_width + style.ItemSpacing.x;

  ImGui::TextUnformatted("Array Name");
  ImGui::SameLine(second_column_x);
  ImGui::TextUnformatted("File Path");

  ImGui::SetNextItemWidth(column_width);
  ImGui::InputText("##Array Name", &array_name_);
  ImGui::SameLine(second_column_x);
  bool browse_input = false;
  if (InputWithBrowse("File Path", &file_path_, browsing, browse_input)) {
    onFilePathChanged();
  }
  if (browse_input) startBrowse(BrowseTarget::Input);

  ImGui::TextUnformatted("Encoding");
  const Encoding previous_encoding = encoding_;
  const float radio_spacing = 1.75f * ImGui::GetFontSize();
  if (ImGui::RadioButton("U8", encoding_ == Encoding::U8)) {
    encoding_ = Encoding::U8;
  }
  ImGui::SameLine(0.0f, radio_spacing);
  if (ImGui::RadioButton("U32", encoding_ == Encoding::U32)) {
    encoding_ = Encoding::U32;
  }
  ImGui::SameLine(0.0f, radio_spacing);
  if (ImGui::RadioButton("Base85", encoding_ == Encoding::Base85)) {
    encoding_ = Encoding::Base85;
  }

  // Convert spans the full window width. Require both a symbol and a path: an
  // empty Array Name is not a valid C identifier, and an empty path cannot be
  // opened. "###Convert" keeps the ID stable while the label changes.
  const bool can_convert =
      !array_name_.empty() && !file_path_.empty() && !converting();
  ImGui::BeginDisabled(!can_convert);
  if (ImGui::Button(
          converting() ? "Converting...###Convert" : "Convert###Convert",
          ImVec2(-1.0f, button_height))) {
    requestConversion({.file_path = file_path_,
                       .array_name = array_name_,
                       .encoding = encoding_});
  }
  ImGui::EndDisabled();

  // Switching encoding re-encodes the *same* file and name the current output
  // came from (or the one being converted), not whatever is in the fields
  // now, so the output never silently changes to a different input.
  if (encoding_ != previous_encoding) {
    if (converting()) {
      Request request = pending_request_;
      request.encoding = encoding_;
      requestConversion(std::move(request));
    } else if (has_output_) {
      Request request = converted_;
      request.encoding = encoding_;
      requestConversion(std::move(request));
    }
  }

  // Errors and confirmations live here, never in the read-only output box.
  if (!status_.empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text,
                          status_is_error_ ? kErrorColor : kSuccessColor);
    ImGui::TextWrapped("%s", status_.c_str());
    ImGui::PopStyleColor();
  }

  const bool stale = has_output_ && (file_path_ != converted_.file_path ||
                                     array_name_ != converted_.array_name);
  if (stale) {
    ImGui::PushStyleColor(ImGuiCol_Text, kWarningColor);
    ImGui::TextWrapped(
        "The inputs changed since the last conversion; the output below is "
        "for \"%s\" as \"%s\". Press Convert to update it.",
        converted_.file_path.c_str(), converted_.array_name.c_str());
    ImGui::PopStyleColor();
  }

  ImGui::TextUnformatted("Output Path");
  bool browse_output = false;
  InputWithBrowse("Output Path", &output_path_, browsing, browse_output);
  if (browse_output) startBrowse(BrowseTarget::Output);

  // The result box comes last, so a negative height means "the rest of the
  // window minus this footer" (ImGui::CalcItemSize). Reserve the Copy and Save
  // rows plus the spacing between them so neither is pushed off-screen.
  const float footer_height = 2.0f * (button_height + style.ItemSpacing.y);

  // Read-only: the box is a display for generated output, so a stray keystroke
  // cannot edit what Copy/Save then use.
  std::string *shown = preview_.empty() ? &output_ : &preview_;
  ImGui::PushFont(Mono, Mono ? Mono->LegacySize : 0.0f);
  ImGui::InputTextMultiline("##Result", shown, ImVec2(-1.0f, -footer_height),
                            ImGuiInputTextFlags_ReadOnly);
  ImGui::PopFont();

  ImGui::BeginDisabled(!has_output_);
  if (ImGui::Button("Copy to clipboard", ImVec2(-1.0f, button_height))) {
    ImGui::SetClipboardText(output_.c_str());
    setStatus(
        "Copied " + std::to_string(output_.size()) + " bytes to the clipboard",
        false);
  }
  ImGui::EndDisabled();

  // Saving also needs a destination path; empty paths are rejected here rather
  // than surfacing a file error.
  ImGui::BeginDisabled(!has_output_ || output_path_.empty());
  if (ImGui::Button("Save to file", ImVec2(-1.0f, button_height))) save(false);
  ImGui::EndDisabled();

  renderOverwritePopup();

  ImGui::End();
}

void UserInterface::renderOverwritePopup() {
  if (open_overwrite_popup_) {
    ImGui::OpenPopup(kOverwritePopup);
    open_overwrite_popup_ = false;
  }

  const ImGuiViewport *viewport = ImGui::GetMainViewport();
  ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Appearing,
                          ImVec2(0.5f, 0.5f));
  if (!ImGui::BeginPopupModal(kOverwritePopup, nullptr,
                              ImGuiWindowFlags_AlwaysAutoResize)) {
    return;
  }

  ImGui::Text("\"%s\" already exists.", output_path_.c_str());
  ImGui::TextUnformatted("Do you want to replace it?");

  if (ImGui::Button("Replace")) {
    ImGui::CloseCurrentPopup();
    save(true);
  }
  ImGui::SameLine();
  if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
    ImGui::CloseCurrentPopup();
    setStatus("Save cancelled", false);
  }
  ImGui::EndPopup();
}

void UserInterface::requestConversion(Request request) {
  if (converting()) {
    // Start it once the current one finishes; a newer request replaces an
    // older queued one.
    queued_ = std::move(request);
    return;
  }

  pending_request_ = std::move(request);
  try {
    // Copies, not references: the worker must not read the UI's strings.
    pending_ =
        std::async(std::launch::async, [path = pending_request_.file_path,
                                        name = pending_request_.array_name,
                                        encoding = pending_request_.encoding] {
          return Convert(path, name, encoding);
        });
  } catch (const std::exception &) {
    // Could not start a thread: fall back to converting on this one.
    applyResult(pending_request_,
                Convert(pending_request_.file_path, pending_request_.array_name,
                        pending_request_.encoding));
  }
}

void UserInterface::pollConversion() {
  if (!IsReady(pending_)) return;

  ConvertResult result;
  try {
    result = pending_.get();
  } catch (const std::bad_alloc &) {
    result.error = ConvertError::OutOfMemory;
  } catch (const std::exception &) {
    result.error = ConvertError::Compress;
  }
  applyResult(pending_request_, std::move(result));

  if (queued_) {
    Request next = std::move(*queued_);
    queued_.reset();
    requestConversion(std::move(next));
  }
}

void UserInterface::applyResult(const Request &request, ConvertResult result) {
  if (!result.ok()) {
    // Clear any previous output so a failure can never leave stale source that
    // Copy/Save would happily use.
    output_.clear();
    preview_.clear();
    has_output_ = false;
    setStatus(result.message(), true);
    return;
  }

  output_ = std::move(result.source);
  converted_ = request;
  has_output_ = true;

  preview_.clear();
  std::string note;
  if (output_.size() > kPreviewLimit) {
    // Cut at a line boundary so the preview does not end mid-token.
    std::size_t cut = output_.rfind('\n', kPreviewLimit);
    if (cut == std::string::npos) cut = kPreviewLimit;
    preview_.assign(output_, 0, cut);
    preview_ += "\n\n/* ... preview truncated: showing " + std::to_string(cut) +
                " of " + std::to_string(output_.size()) +
                " bytes. Copy to clipboard and Save to file use the full "
                "output. */\n";
    note = " (preview truncated)";
  }
  setStatus(
      "Converted " + std::to_string(output_.size()) + " bytes of source" + note,
      false);
}

void UserInterface::startBrowse(BrowseTarget target) {
  if (browse_.valid()) return;
  browse_target_ = target;
  try {
    // A fresh token per dialog: a cancelled token stays cancelled. The worker
    // holds its own reference, so the token outlives whichever side ends last.
    browse_cancel_ = std::make_shared<FileDialogCancel>();
    browse_ = std::async(
        std::launch::async,
        [cancel = browse_cancel_, open = target == BrowseTarget::Input] {
          return open ? ShowOpenFileDialog(*cancel)
                      : ShowSaveFileDialog(*cancel);
        });
  } catch (const std::exception &) {
    setStatus("Could not open a file dialog; type the path instead", true);
  }
}

void UserInterface::pollBrowse() {
  if (!IsReady(browse_)) return;

  FileDialogResult result;
  try {
    result = browse_.get();
  } catch (const std::exception &) {
    result.kind = FileDialogResult::Kind::Unavailable;
  }

  switch (result.kind) {
    case FileDialogResult::Kind::Selected:
      if (browse_target_ == BrowseTarget::Input) {
        setFilePath(std::move(result.path));
      } else {
        output_path_ = std::move(result.path);
      }
      break;
    case FileDialogResult::Kind::Cancelled:
      break;
    case FileDialogResult::Kind::Unavailable:
#ifdef _WIN32
      setStatus("Could not open a file dialog; type the path instead", true);
#else
      setStatus(
          "Could not open a file dialog (install zenity or kdialog); type "
          "the path instead",
          true);
#endif
      break;
  }
}

void UserInterface::setFilePath(std::string path) {
  file_path_ = std::move(path);
  onFilePathChanged();
}

void UserInterface::onFilePathChanged() {
  // Follow the file name only while the user has not chosen their own name.
  if (array_name_.empty() || array_name_ == auto_array_name_) {
    auto_array_name_ =
        file_path_.empty() ? std::string() : ArrayNameFromPath(file_path_);
    array_name_ = auto_array_name_;
  }
}

void UserInterface::save(bool overwrite) {
  if (!has_output_) return;

  const SaveStatus status =
      SaveOutput(output_path_, output_, converted_.file_path, overwrite);
  if (status == SaveStatus::Exists) {
    open_overwrite_popup_ = true;
    return;
  }
  if (status != SaveStatus::Ok) {
    setStatus(SaveStatusMessage(status), true);
    return;
  }
  setStatus(
      "Saved " + std::to_string(output_.size()) + " bytes to " + output_path_,
      false);
}

void UserInterface::setStatus(std::string text, bool is_error) {
  status_ = std::move(text);
  status_is_error_ = is_error;
}
