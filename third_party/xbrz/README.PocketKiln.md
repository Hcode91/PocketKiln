# xBRZ

Zenju's xBRZ pixel-art scaler (from HqMAME), as PPSSPP ships it: `xbrz.cpp`, `xbrz.h` and `config.h` of
https://github.com/hrydgard/ppsspp/tree/master/ext/xbrz. Changed: `xbrz.h` no longer includes PPSSPP's
`ppsspp_config.h` (it includes `<cstdint>` directly). GNU GPL v3 (with the HqMAME MAME linking exception stated in its
headers; licenses/GPL-3.0.txt). Used for the J2ME runtime's xBRZ filter (`app/src/main/cpp/scale_jni.cpp`) and the
iPhone player's texture upscaling.
