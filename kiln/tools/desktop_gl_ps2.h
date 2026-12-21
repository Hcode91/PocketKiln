// A GL ES context without a window (EGL's surfaceless platform), for the desktop tools: frames go to the frame callback.
// SPDX-License-Identifier: MIT
#pragma once
#include <EGL/egl.h>

inline bool desktop_gl_init() {
    auto get = (EGLDisplay(*)(EGLenum, void*, const EGLAttrib*))eglGetProcAddress("eglGetPlatformDisplay");
    EGLDisplay d = get ? get(0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */, nullptr, nullptr) : EGL_NO_DISPLAY;
    if (d == EGL_NO_DISPLAY || !eglInitialize(d, nullptr, nullptr)) return false;
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint a[] = {EGL_RENDERABLE_TYPE, 0x40 /* ES3 */, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig c;
    EGLint n = 0;
    if (!eglChooseConfig(d, a, &c, 1, &n) || !n) return false;
    const EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext x = eglCreateContext(d, c, EGL_NO_CONTEXT, ca);
    return x != EGL_NO_CONTEXT && eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, x);
}
