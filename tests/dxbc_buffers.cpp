// DXBC buffer addressing smoke test. Run with EGL_PLATFORM=surfaceless on Mesa.
// c++ -std=c++17 -Ikiln/runtime64 tests/dxbc_buffers.cpp kiln/runtime64/k64_dxbc.cpp -lEGL -lGLESv2
// SPDX-License-Identifier: MIT
#include "k64_dxbc.h"
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <cstdio>
#include <cstdlib>

static void check(bool ok) {
    if (!ok) std::abort();
}

static GLuint compile(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(shader, sizeof log, nullptr, log);
        std::fprintf(stderr, "%s\n%s\n", source, log);
        std::abort();
    }
    return shader;
}

int main() {
    auto display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    check(eglInitialize(display, nullptr, nullptr));
    EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig config;
    EGLint n;
    check(eglChooseConfig(display, attrs, &config, 1, &n) && n);
    EGLint size[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    auto surface = eglCreatePbufferSurface(display, config, size);
    auto context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
    check(eglMakeCurrent(display, surface, surface, context));

    // Read xy from typed element 1 and zw from structured record 1.
    uint32_t code[] = {
        0x43425844, 0,0,0,0, 1,0,2,40,80, 0x4e47534f,32,1,8,32,0,64,3,0,15, 0x58454853,0,
        0x50,0, 0x02000068,1,
        0x04000858,0x107000,0,0x5555,
        0x040000a2,0x107000,1,16,
        0x0700002d,0x102032,0,0x4001,1,0x107e46,0,
        0x090000a7,0x1020c2,0,0x4001,1,0x4001,0,0x107e46,1,
        0x0100003e
    };
    code[6] = sizeof code;
    code[21] = sizeof code - 88;
    code[23] = code[21] / 4;
    k64::DxbcShader ps;
    check(k64::dxbc_translate((uint8_t*)code, sizeof code, ps));
    GLuint program = glCreateProgram();
    glAttachShader(program, compile(GL_FRAGMENT_SHADER, ps.glsl.c_str()));
    glAttachShader(program, compile(GL_VERTEX_SHADER,
        "#version 300 es\nvoid main(){gl_Position=vec4(0.,0.,0.,1.);gl_PointSize=1.;}"));
    glLinkProgram(program);
    glUseProgram(program);

    GLuint textures[2];
    glGenTextures(2, textures);
    float data[] = {0,0,0,0, .25f,.5f,.75f,1.f};
    for (int i = 0; i < 2; ++i) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, textures[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, i ? GL_R32UI : GL_RGBA32F, i ? 4 : 1, 2, 0,
                     i ? GL_RED_INTEGER : GL_RGBA, i ? GL_UNSIGNED_INT : GL_FLOAT, data);
        glUniform1i(glGetUniformLocation(program, i ? "p_t1_s0" : "p_t0_s0"), i);
    }
    glDrawArrays(GL_POINTS, 0, 1);
    unsigned char rgba[4] = {};
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    std::printf("%d %d %d %d\n", rgba[0], rgba[1], rgba[2], rgba[3]);
    check(!glGetError() && rgba[0] == 64 && rgba[1] == 128 && rgba[2] == 191 && rgba[3] == 255);
}
