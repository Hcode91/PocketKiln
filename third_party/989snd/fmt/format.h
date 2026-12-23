// PocketKiln's stand-in for {fmt} in the 989snd sources: messages are not formatted or printed
#pragma once
#include <string>
namespace fmt {
template <class... A> std::string format(const char* f, A&&...) { return f; }
template <class... A> void print(A&&...) {}
}  // namespace fmt
