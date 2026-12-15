// PocketKiln: a stand-in for Vita3K's util/log.h (which uses spdlog): messages go to a callback the runtime sets,
// formatted with fmt. Only warnings and errors are formatted; the rest are dropped.
#pragma once
#include <fmt/format.h>
#include <atomic>
#include <string>

namespace vita3k_log {
extern void (*sink)(int level, const std::string &msg);
// the message's format string only: Vita3K formats some enums with formatters this build doesn't have
template <class... A> inline void emit(int level, const char *f, A &&...) {
    if (sink) sink(level, f);
}
} // namespace vita3k_log

#define LOG_TRACE(...) ((void)0)
#define LOG_DEBUG(...) ((void)0)
#define LOG_INFO(...) ((void)0)
#define LOG_WARN(...) vita3k_log::emit(2, __VA_ARGS__)
#define LOG_ERROR(...) vita3k_log::emit(3, __VA_ARGS__)
#define LOG_CRITICAL(...) vita3k_log::emit(4, __VA_ARGS__)
#define LOG_RAW(...) ((void)0)
#define LOG_IF(log_function, flag, ...) ((flag) ? log_function(__VA_ARGS__) : static_cast<void>(0))
#define LOG_TRACE_IF(flag, ...) ((void)0)
#define LOG_DEBUG_IF(flag, ...) ((void)0)
#define LOG_INFO_IF(flag, ...) ((void)0)
#define LOG_WARN_IF(flag, ...) LOG_IF(LOG_WARN, flag, __VA_ARGS__)
#define LOG_ERROR_IF(flag, ...) LOG_IF(LOG_ERROR, flag, __VA_ARGS__)
#define LOG_CRITICAL_IF(flag, ...) LOG_IF(LOG_CRITICAL, flag, __VA_ARGS__)
#define LOG_ONCE(log_function, ...)        \
    do {                                   \
        static std::atomic_bool done_once; \
        if (!done_once.exchange(true))     \
            log_function(__VA_ARGS__);     \
    } while (0)
#define LOG_TRACE_ONCE(...) ((void)0)
#define LOG_DEBUG_ONCE(...) ((void)0)
#define LOG_INFO_ONCE(...) ((void)0)
#define LOG_WARN_ONCE(...) LOG_ONCE(LOG_WARN, __VA_ARGS__)
#define LOG_ERROR_ONCE(...) LOG_ONCE(LOG_ERROR, __VA_ARGS__)
#define LOG_CRITICAL_ONCE(...) LOG_ONCE(LOG_CRITICAL, __VA_ARGS__)

template <typename T> std::string log_hex(T val) { return fmt::format("0x{:X}", static_cast<unsigned long long>(val)); }
template <typename T> std::string log_hex_full(T val) { return fmt::format("0x{:0{}X}", static_cast<unsigned long long>(val), sizeof(T) * 2); }
