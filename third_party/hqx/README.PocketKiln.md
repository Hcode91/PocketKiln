# hqx

Maxim Stepin's hq2x / hq3x / hq4x scalers, as Cameron Zemek's C library: `src/` of https://github.com/grom358/hqx at
commit a1c7d415f4bb7b947c4c2e47faf220b0148f4bac. GNU LGPL v2.1 (`COPYING`). Changed: the RGB to YUV conversion is worked
out per pixel (`common.h`) instead of from a 64 MB lookup table filled by `hqxInit` (now empty). Used for the J2ME
runtime's HQx filter (`app/src/main/cpp/scale_jni.cpp`).
