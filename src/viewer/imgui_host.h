// ImGui + Win32 host shared by fvm_viewer and fbx_viewer.
//
// Both viewers own their frame loop, create the ImGui context on an existing
// OSG-created Win32 window, hook the window proc so ImGui consumes input
// before OSG, and pump the Win32 queue manually. The implementation used to
// exist twice, with subtly different message filtering; it now lives here.
#pragma once

#include <osg/GraphicsContext>

#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace viewer {

// Creates the ImGui context, loads `fontPath` (when non-empty and readable)
// with CJK glyph ranges, initializes the Win32/OpenGL3 backends, and installs
// the input-first window proc. Returns false and fills *error when the
// backends cannot be initialized.
bool initImGuiHost(HWND hwnd, const std::string& fontPath, float fontSize,
                   std::string* error);
bool fontLoaded();
void shutdownImGuiHost();

// ImGui_Impl*_NewFrame + ImGui::NewFrame. No-op without a context.
void beginImGuiFrame();

// Drains the Win32 message queue. Returns true when WM_QUIT was dispatched.
bool pumpWin32Messages();

// GL 4.6 core-profile traits for the OSG window (pbuffer when `offscreen`).
osg::ref_ptr<osg::GraphicsContext::Traits> makeViewerTraits(int width, int height,
                                                            bool offscreen);

} // namespace viewer
