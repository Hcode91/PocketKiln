// PocketKiln's stand-in for cubeb in the 989snd sources: no sound device is opened; the host calls Player::Tick
#pragma once
struct cubeb;
struct cubeb_stream;
enum cubeb_state { CUBEB_STATE_STARTED };
enum { CUBEB_OK = 0, CUBEB_SAMPLE_S16LE = 0, CUBEB_LAYOUT_STEREO = 0, CUBEB_STREAM_PREF_NONE = 0 };
struct cubeb_stream_params { int channels, format, rate, layout, prefs; };
typedef long (*cubeb_data_callback)(cubeb_stream*, void*, const void*, void*, long);
typedef void (*cubeb_state_callback)(cubeb_stream*, void*, cubeb_state);
inline int cubeb_init(cubeb**, const char*, const char*) { return CUBEB_OK; }
inline int cubeb_get_min_latency(cubeb*, cubeb_stream_params*, unsigned*) { return 1; }   // (so no stream is made)
inline int cubeb_stream_init(cubeb*, cubeb_stream**, const char*, void*, void*, void*, cubeb_stream_params*, unsigned,
                             cubeb_data_callback, cubeb_state_callback, void*) { return 1; }
inline int cubeb_stream_start(cubeb_stream*) { return 1; }
inline int cubeb_stream_stop(cubeb_stream*) { return CUBEB_OK; }
inline void cubeb_stream_destroy(cubeb_stream*) {}
inline void cubeb_destroy(cubeb*) {}
