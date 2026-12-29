// Leveled logging. The only global mutable state allowed in Windhover is the log
// sink (Doc 11 §11.3). Output is UTF-8; the platform layer installs a sink
// that writes to the Windows console correctly.
#pragma once

#include <cstdint>
#include <format>
#include <functional>
#include <string>
#include <string_view>

namespace windhover::diag {

enum class Level : std::uint8_t { Error = 0, Warning, Info, Verbose, Debug, Trace };

enum class Stream : std::uint8_t { Out, Err };

// A sink receives fully formatted UTF-8 text (including the trailing newline).
using Sink = std::function<void(Stream, std::string_view)>;

void setSink(Sink sink);
void setLevel(Level level) noexcept;
[[nodiscard]] Level level() noexcept;
[[nodiscard]] bool enabled(Level l) noexcept;

// Writes raw text to the sink (no prefix, no newline added).
void write(Stream s, std::string_view text);

void logLine(Level l, std::string_view text);

template <class... Args>
void info(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(Level::Info)) logLine(Level::Info, std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args>
void verbose(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(Level::Verbose))
        logLine(Level::Verbose, std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args>
void debug(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(Level::Debug)) logLine(Level::Debug, std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args>
void warn(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(Level::Warning))
        logLine(Level::Warning, std::format(fmt, std::forward<Args>(args)...));
}

}  // namespace windhover::diag
