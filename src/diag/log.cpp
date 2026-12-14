#include <cmakeplus/diag/log.hpp>

#include <atomic>
#include <cstdio>
#include <mutex>

namespace cmakeplus::diag {

namespace {

// The log sink is the one allowed piece of global mutable state (Doc 11 §11.3).
struct LogState {
    std::mutex mutex;
    Sink sink;
    std::atomic<Level> level{Level::Info};
};

LogState& state() {
    static LogState s;
    return s;
}

void defaultSink(Stream s, std::string_view text) {
    std::FILE* f = s == Stream::Out ? stdout : stderr;
    std::fwrite(text.data(), 1, text.size(), f);
    std::fflush(f);
}

}  // namespace

void setSink(Sink sink) {
    std::scoped_lock lock(state().mutex);
    state().sink = std::move(sink);
}

void setLevel(Level l) noexcept { state().level.store(l, std::memory_order_relaxed); }

Level level() noexcept { return state().level.load(std::memory_order_relaxed); }

bool enabled(Level l) noexcept { return static_cast<int>(l) <= static_cast<int>(level()); }

void write(Stream s, std::string_view text) {
    auto& st = state();
    std::scoped_lock lock(st.mutex);
    if (st.sink)
        st.sink(s, text);
    else
        defaultSink(s, text);
}

void logLine(Level l, std::string_view text) {
    std::string line;
    switch (l) {
        case Level::Error: line = "error: "; break;
        case Level::Warning: line = "warning: "; break;
        case Level::Debug: line = "debug: "; break;
        case Level::Trace: line = "trace: "; break;
        default: break;
    }
    line += text;
    line += '\n';
    write(l <= Level::Warning ? Stream::Err : Stream::Out, line);
}

}  // namespace cmakeplus::diag
