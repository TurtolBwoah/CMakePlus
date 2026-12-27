// Fuzz target: a cmakeplus.build script must never crash or hang, whatever the bytes.
#include <cmakeplus/manifest/manifest.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace cmakeplus;
    static const auto dir = [] {
        auto d = std::filesystem::temp_directory_path() / "cmakeplus-script-fuzz";
        std::filesystem::create_directories(d);
        return d;
    }();
    std::ofstream(dir / manifest::kScriptName, std::ios::binary).write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    manifest::ScriptInputs in;
    in.quiet = true;  // run() starts nothing
    in.maxSteps = 100'000;
    diag::Diagnostics d;
    std::vector<manifest::LoadedFile> files;
    if (auto m = manifest::loadWorkspace(dir, d, files, in)) {
        manifest::CfgContext ctx{"windows", "x86_64", "debug", "msvc", true};
        for (const auto& t : m->targets) (void)manifest::applyWhens(t, ctx);
    }
    return 0;
}
