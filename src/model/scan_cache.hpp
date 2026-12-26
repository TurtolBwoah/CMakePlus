#pragma once
// What project_pch read in the headers of the system, kept for all projects of
// the user: there are hundreds of them, and they change only with the toolchain.

#include <cmakeplus/model/project_pch.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cmakeplus::model {

class ScanCache {
public:
    // What a scan depended on besides the text.
    struct Asked {
        std::uint8_t mode = 0;               // the settings that are the same for all files
        std::vector<std::uint64_t> macros{}; // those it looked up, sorted
    };
    using Answer = std::function<std::uint8_t(std::uint64_t)>;  // what a scan now would hear about a macro

    // Missing or damaged: starts empty.
    explicit ScanCache(std::filesystem::path file);
    // Of the file as it is now, if nothing the scan depended on differs. For several threads.
    [[nodiscard]] std::optional<HeaderScan> find(const std::string& path, const platform::FileStat& st, std::uint8_t mode, const Answer& answer) const;
    [[nodiscard]] static std::string encode(const platform::FileStat& st, const Asked& asked, const Answer& answer, const HeaderScan& scan);
    void put(const std::string& path, std::uint8_t mode, std::string encoded);
    // Writes the file when there is something new.
    void store();

private:
    static std::string keyOf(const std::string& path, std::uint8_t mode) { return std::string(1, static_cast<char>(mode)) + path; }

    std::filesystem::path file_;
    std::string text_;
    std::unordered_map<std::string, std::string_view> old_;  // into text_
    std::unordered_map<std::string, std::string> new_;
};

}  // namespace cmakeplus::model
