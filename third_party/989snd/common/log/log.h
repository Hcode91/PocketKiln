// PocketKiln's stand-in for jak-project's log.h: nothing is logged
#pragma once
namespace lg {
template <class... A> void info(A&&...) {}
template <class... A> void warn(A&&...) {}
template <class... A> void error(A&&...) {}
template <class... A> void debug(A&&...) {}
}  // namespace lg
