#include <GLFW/glfw3.h>
#include <imgui.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string>

#include "Application.h"
#include "Fonts.h"
#include "UserInterface.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

// Converts an sRGB byte colour to ImGui's float representation. ImColor is
// marked obsolete in ImGui 1.92, so build explicit ImVec4 values instead.
[[nodiscard]] constexpr ImVec4 rgba(int r, int g, int b, int a = 255) {
  return {static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f,
          static_cast<float>(b) / 255.0f, static_cast<float>(a) / 255.0f};
}

// FileToByte's dark theme at 1.0 scale. Replaces VulkanWindow's built-in
// default via Application::setStyleCallback; DpiScaler scales it afterwards.
void applyStyle() {
  const ImVec4 Dim = rgba(32, 32, 32);
  const ImVec4 Faint = rgba(40, 40, 40);
  const ImVec4 Pale = rgba(48, 48, 48);
  const ImVec4 Soft = rgba(56, 56, 56);

  ImGui::StyleColorsDark();

  ImGuiStyle *style = &ImGui::GetStyle();
  style->Colors[ImGuiCol_WindowBg] = rgba(24, 24, 24);
  style->Colors[ImGuiCol_Text] = rgba(255, 255, 255);
  style->Colors[ImGuiCol_TextSelectedBg] = rgba(0, 127, 255, 127);
  style->Colors[ImGuiCol_TextDisabled] = rgba(127, 127, 127);
  style->Colors[ImGuiCol_FrameBg] = Dim;
  style->Colors[ImGuiCol_FrameBgHovered] = Faint;
  style->Colors[ImGuiCol_FrameBgActive] = Pale;
  style->Colors[ImGuiCol_ScrollbarBg] = Dim;
  style->Colors[ImGuiCol_ScrollbarGrab] = Faint;
  style->Colors[ImGuiCol_ScrollbarGrabHovered] = Pale;
  style->Colors[ImGuiCol_ScrollbarGrabActive] = Soft;
  style->Colors[ImGuiCol_Button] = Dim;
  style->Colors[ImGuiCol_ButtonHovered] = Faint;
  style->Colors[ImGuiCol_ButtonActive] = Pale;

  style->WindowRounding = 0.0f;
  style->FrameRounding = 0.0f;
  style->WindowBorderSize = 0.0f;
  style->WindowPadding = ImVec2(10, 10);
  style->FramePadding = ImVec2(5, 5);
  style->ItemSpacing = ImVec2(5, 10);
  // Colours are authored as plain sRGB values; VulkanWindow's default Unorm
  // swap-chain presents them verbatim, so no gamma conversion is needed.
}

// The window's DPI scale (1.0 at 96 DPI). Same rules as
// ImGui_ImplGlfw_GetContentScaleForWindow, which cannot be used here: it reads
// the ImGui GLFW backend's data, and the style callback runs before that
// backend is initialised. Apple platforms and Wayland scale the framebuffer
// themselves (ImGui works in logical units there), so they report 1.0.
float ContentScale(GLFWwindow *window) {
#ifdef __APPLE__
  (void)window;
  return 1.0f;
#else
  if (glfwGetPlatform() == GLFW_PLATFORM_WAYLAND) return 1.0f;
  float x_scale = 1.0f;
  float y_scale = 1.0f;
  glfwGetWindowContentScale(window, &x_scale, &y_scale);
  return x_scale;
#endif
}

// Keeps the ImGui style matched to the window's DPI scale. The unscaled style
// is captured once and every change re-scales from that copy, so moving the
// window between monitors with different scaling never compounds rounding.
// FontScaleDpi makes ImGui 1.92 rasterize fonts at the scaled size instead of
// stretching the 14 px glyphs.
class DpiScaler {
 public:
  explicit DpiScaler(GLFWwindow *window)
      : window_(window), base_style_(ImGui::GetStyle()) {
    update();
  }

  // Cheap enough to call every frame: one GLFW query unless the scale moved.
  void update() {
    const float scale = ContentScale(window_);
    // A scale of 0 is reported for some virtual (accessibility) monitors.
    if (scale <= 0.0f || scale == scale_) return;
    ImGuiStyle &style = ImGui::GetStyle();
    style = base_style_;
    if (scale != 1.0f) style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
    scale_ = scale;
  }

  [[nodiscard]] float scale() const { return scale_; }

 private:
  GLFWwindow *window_;
  ImGuiStyle base_style_;
  float scale_ = 1.0f;
};

enum class Phase { Startup, Running };

// Reports a fatal error. stderr is invisible in the GUI-subsystem build when
// the app is launched from Explorer, so on Windows also show a dialog.
void reportFatalError(Phase phase, const char *detail) {
  std::cerr << (phase == Phase::Startup ? "Failed to start: " : "Fatal error: ")
            << detail << std::endl;
#ifdef _WIN32
  std::wstring message = phase == Phase::Startup
                             ? L"File To Byte failed to start."
                             : L"File To Byte hit an unexpected error and "
                               L"has to close.";
  const int length = MultiByteToWideChar(CP_UTF8, 0, detail, -1, nullptr, 0);
  if (length > 0) {
    // The returned length includes the terminating NUL, so drop it after the
    // conversion.
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, detail, -1, wide.data(), length);
    wide.resize(static_cast<std::size_t>(length) - 1u);
    message += L"\n\n";
    message += wide;
  }
  MessageBoxW(nullptr, message.c_str(), L"File To Byte", MB_OK | MB_ICONERROR);
#endif
}

// Puts the most common start-up failure in terms a user can act on. A machine
// without a usable Vulkan driver makes VulkanWindow fail with "Failed to query
// required GLFW instance extensions", which says nothing about the fix. Runs
// only after the Application is gone (GLFW terminated), so initialising GLFW
// here briefly cannot interfere with it. Falls back to `detail` unchanged when
// Vulkan is available or GLFW itself cannot start (e.g. no display).
std::string describeStartupFailure(const char *detail) {
  try {
    bool vulkan_missing = false;
    if (glfwInit() == GLFW_TRUE) {
      // glfwVulkanSupported() only proves the loader exists; the surface
      // extensions come from a driver, so ask for those (exactly what failed).
      std::uint32_t count = 0;
      vulkan_missing = glfwVulkanSupported() == GLFW_FALSE ||
                       glfwGetRequiredInstanceExtensions(&count) == nullptr;
      glfwTerminate();
    }
    if (!vulkan_missing) return detail;
    return std::string(
               "No Vulkan driver was found. File To Byte draws its window with "
               "Vulkan, so it needs a graphics driver with Vulkan support: "
               "install or update the driver for your GPU.\n\nDetails: ") +
           detail;
  } catch (...) {
    return detail;
  }
}

// GLFW drop callback: forwards to the UserInterface stored as the window's
// user pointer (which VulkanWindow leaves to the application). VulkanWindow
// does not install a drop callback, so setting one replaces nothing.
void onDrop(GLFWwindow *window, int count, const char **paths) {
  if (auto *ui = static_cast<UserInterface *>(glfwGetWindowUserPointer(window)))
    ui->onFilesDropped(count, paths);
}

}  // namespace

int main() {
  Phase phase = Phase::Startup;
  try {
    // Declared before `app` so it outlives the window and every callback that
    // refers to it; its destructor closes an open Browse dialog and waits for
    // its workers.
    UserInterface ui;

    constexpr int kWidth = 800;
    constexpr int kHeight = 600;
    Application app(kWidth, kHeight, true, "File To Byte");
    GLFWwindow *window = app.getWindow();

    app.setFontCallback(LoadFonts);
    app.setStyleCallback(applyStyle);

    DpiScaler dpi(window);
    // Where window sizes are in physical pixels (Windows, X11), grow the window
    // with the UI so a scaled-up layout is not squeezed into 800x600 pixels.
    if (dpi.scale() > 1.0f) {
      glfwSetWindowSize(
          window, static_cast<int>(static_cast<float>(kWidth) * dpi.scale()),
          static_cast<int>(static_cast<float>(kHeight) * dpi.scale()));
    }

    app.setUICallback([&ui, &dpi] {
      dpi.update();
      ui.render();
    });

    glfwSetWindowUserPointer(window, &ui);
    glfwSetDropCallback(window, onDrop);

    phase = Phase::Running;
    app.run();

    // Stop routing drops to `ui` before it is destroyed.
    glfwSetDropCallback(window, nullptr);
    glfwSetWindowUserPointer(window, nullptr);
  } catch (const std::exception &e) {
    reportFatalError(phase, phase == Phase::Startup
                                ? describeStartupFailure(e.what()).c_str()
                                : e.what());
    return 1;
  } catch (...) {
    reportFatalError(phase, "Unknown fatal error");
    return 1;
  }

  return 0;
}
