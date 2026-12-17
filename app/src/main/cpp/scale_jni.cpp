// PocketKiln - pixel-art scalers for the J2ME runtime (j2me/Scaler.java): xBRZ (third_party/xbrz, GPL-3.0) and
// hq2x / hq3x / hq4x (third_party/hqx, LGPL-2.1), on ARGB pixels as Java ints.
// SPDX-License-Identifier: MIT
#include <jni.h>
#include <cstdint>
#include <vector>
#include "xbrz.h"
extern "C" {
#include "hqx.h"
}

static void hq(int f, const uint32_t* s, uint32_t* d, int w, int h) {
    if (f == 2) hq2x_32(s, d, w, h);
    else if (f == 3) hq3x_32(s, d, w, h);
    else hq4x_32(s, d, w, h);
}

// mode 1: xBRZ, 2: hqx. Returns null for a scale the filter can't make.
extern "C" JNIEXPORT jintArray JNICALL Java_com_hcode91_pocketkiln_j2me_Scaler_nativeScale(JNIEnv* env, jclass, jintArray src, jint w, jint h, jint s, jint mode) {
    if (w <= 0 || h <= 0 || s < 2 || s > 6) return nullptr;
    std::vector<uint32_t> in((size_t)w * h);
    env->GetIntArrayRegion(src, 0, w * h, (jint*)in.data());
    std::vector<uint32_t> out((size_t)w * s * h * s);
    if (mode == 1) {
        xbrz::scale((size_t)s, in.data(), out.data(), w, h, xbrz::ColorFormat::ARGB);
    } else if (mode == 2) {
        if (s == 5) return nullptr;
        if (s == 6) {   // hq2x, then hq3x on that
            std::vector<uint32_t> mid((size_t)w * 2 * h * 2);
            hq(2, in.data(), mid.data(), w, h);
            hq(3, mid.data(), out.data(), w * 2, h * 2);
        } else {
            hq(s, in.data(), out.data(), w, h);
        }
    } else {
        return nullptr;
    }
    jintArray r = env->NewIntArray((jsize)out.size());
    if (r) env->SetIntArrayRegion(r, 0, (jsize)out.size(), (const jint*)out.data());
    return r;
}
