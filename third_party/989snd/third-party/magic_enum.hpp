// PocketKiln's stand-in for magic_enum in the 989snd sources (names are only used in debug printing)
#pragma once
namespace magic_enum { template <class E> const char* enum_name(E) { return ""; } }
