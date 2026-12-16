// PocketKiln - DXVK's window system for PocketKiln: the game's one window is PocketKiln's surface (an Android
// window on the phone, a headless surface on the desktop test runner). PocketKiln hands DXVK the size, the instance
// extensions and how to make the Vulkan surface (dxvk_kiln_set_wsi). Monitors: one, at the window's size, 60 Hz.
// SPDX-License-Identifier: Zlib
#include "../../third_party/dxvk/src/wsi/wsi_platform.h"   // first: it sets up Vulkan's Win32 types
#include "dxvk_kiln.h"
#include "../../third_party/dxvk/src/util/util_error.h"
#include "../../third_party/dxvk/src/util/util_string.h"

static DxvkKilnWsi g_wsi{};

extern "C" DXVK_KILN_EXPORT void dxvk_kiln_set_wsi(const DxvkKilnWsi* wsi) { g_wsi = *wsi; }
const DxvkKilnWsi* dxvk_kiln_wsi() { return &g_wsi; }

namespace dxvk::wsi {

  static const HMONITOR KilnMonitor = reinterpret_cast<HMONITOR>(1);

  class KilnWsiDriver : public WsiDriver {
  public:
    std::vector<const char *> getInstanceExtensions() override {
      std::vector<const char *> names;
      for (uint32_t i = 0; i < g_wsi.extension_count; ++i) names.push_back(g_wsi.extensions[i]);
      return names;
    }

    HMONITOR getDefaultMonitor() override { return KilnMonitor; }
    HMONITOR enumMonitors(uint32_t index) override { return index == 0 ? KilnMonitor : nullptr; }
    HMONITOR enumMonitors(const LUID *[], uint32_t, uint32_t index) override { return enumMonitors(index); }

    bool getDisplayName(HMONITOR hMonitor, WCHAR (&Name)[32]) override {
      if (hMonitor != KilnMonitor) return false;
      const char* n = "\\\\.\\DISPLAY1";
      for (int i = 0; i < 32; ++i) { Name[i] = n[i]; if (!n[i]) break; }
      return true;
    }

    bool getDesktopCoordinates(HMONITOR hMonitor, RECT* pRect) override {
      if (hMonitor != KilnMonitor) return false;
      uint32_t w = 0, h = 0;
      size(&w, &h);
      *pRect = { 0, 0, LONG(w), LONG(h) };
      return true;
    }

    bool getDisplayMode(HMONITOR hMonitor, uint32_t modeNumber, WsiMode* pMode) override {
      if (hMonitor != KilnMonitor || modeNumber != 0) return false;
      return getCurrentDisplayMode(hMonitor, pMode);
    }
    bool getCurrentDisplayMode(HMONITOR hMonitor, WsiMode* pMode) override {
      if (hMonitor != KilnMonitor) return false;
      uint32_t w = 0, h = 0;
      size(&w, &h);
      pMode->width = w;
      pMode->height = h;
      pMode->refreshRate = WsiRational{ 60, 1 };
      pMode->bitsPerPixel = 32;
      pMode->interlaced = false;
      return true;
    }
    bool getDesktopDisplayMode(HMONITOR hMonitor, WsiMode* pMode) override { return getCurrentDisplayMode(hMonitor, pMode); }
    WsiEdidData getMonitorEdid(HMONITOR) override { return {}; }

    void getWindowSize(HWND, uint32_t* pWidth, uint32_t* pHeight) override {
      uint32_t w = 0, h = 0;
      size(&w, &h);
      if (pWidth) *pWidth = w;
      if (pHeight) *pHeight = h;
    }
    void resizeWindow(HWND, DxvkWindowState*, uint32_t, uint32_t) override { }
    void saveWindowState(HWND, DxvkWindowState*, bool) override { }
    void restoreWindowState(HWND, DxvkWindowState*, bool) override { }
    bool setWindowMode(HMONITOR, HWND, DxvkWindowState*, const WsiMode&) override { return true; }
    bool enterFullscreenMode(HMONITOR, HWND, DxvkWindowState*, bool) override { return true; }
    bool leaveFullscreenMode(HWND, DxvkWindowState*) override { return true; }
    bool restoreDisplayMode() override { return true; }
    HMONITOR getWindowMonitor(HWND) override { return KilnMonitor; }
    bool isWindow(HWND) override { return true; }
    bool isMinimized(HWND) override { return false; }
    bool isOccluded(HWND) override { return false; }
    void updateFullscreenWindow(HMONITOR, HWND, bool) override { }

    VkResult createSurface(HWND hWindow, PFN_vkGetInstanceProcAddr pfnVkGetInstanceProcAddr, VkInstance instance,
                           VkSurfaceKHR* pSurface) override {
      if (!g_wsi.create_surface) return VK_ERROR_INITIALIZATION_FAILED;
      return g_wsi.create_surface(g_wsi.user, reinterpret_cast<void*>(hWindow), pfnVkGetInstanceProcAddr, instance, pSurface);
    }

  private:
    static void size(uint32_t* w, uint32_t* h) {
      if (g_wsi.window_size) g_wsi.window_size(g_wsi.user, w, h);
      if (!*w || !*h) { *w = 1280; *h = 720; }
    }
  };

  static bool createKilnWsiDriver(WsiDriver **driver) {
    if (!g_wsi.create_surface) return false;
    *driver = new KilnWsiDriver();
    return true;
  }

  WsiBootstrap KilnWSI = { "Kiln", createKilnWsiDriver };

}

// the WSI's monitor and window helpers that DXVK calls directly (wsi_monitor.h / wsi_window.h free functions are
// forwarded to the driver by wsi_platform.cpp)
