#include <cmakeplus/platform/process.hpp>

#include <thread>

namespace cmakeplus::platform {

std::string quoteArgWindows(std::string_view arg) {
    // Rules of CommandLineToArgvW / the MSVC CRT: backslashes are literal unless
    // they precede a double quote; 2n backslashes + quote -> n backslashes and a
    // string delimiter; 2n+1 backslashes + quote -> n backslashes + literal quote.
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string_view::npos) return std::string(arg);
    std::string out = "\"";
    std::size_t backslashes = 0;
    for (char c : arg) {
        if (c == '\\') {
            ++backslashes;
            continue;
        }
        if (c == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out += '"';
        } else {
            out.append(backslashes, '\\');
            out += c;
        }
        backslashes = 0;
    }
    out.append(backslashes * 2, '\\');
    out += '"';
    return out;
}

std::string quoteArgPosix(std::string_view arg) {
    if (!arg.empty() &&
        arg.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
                              "_-+=./:,@%^") == std::string_view::npos)
        return std::string(arg);
    std::string out = "'";
    for (char c : arg) {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += '\'';
    return out;
}

std::string quoteArg(std::string_view arg) {
#ifdef _WIN32
    return quoteArgWindows(arg);
#else
    return quoteArgPosix(arg);
#endif
}

std::string joinCommandLine(const std::vector<std::string>& argv) {
    std::string out;
    for (const auto& a : argv) {
        if (!out.empty()) out += ' ';
        out += quoteArg(a);
    }
    return out;
}

unsigned hardwareConcurrency() noexcept {
    const unsigned n = std::thread::hardware_concurrency();
    return n == 0 ? 1 : n;
}

}  // namespace cmakeplus::platform
