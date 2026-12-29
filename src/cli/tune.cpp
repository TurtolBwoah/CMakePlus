// `wind tune [-c <config>] [--apply]`: which speed settings make full
// builds of this project faster. Each one is built and timed next to the
// settings so far, in out/tune/<config>, and stays when it wins.
#include "cli.hpp"

#include <windhover/diag/log.hpp>
#include <windhover/model/model.hpp>
#include <windhover/platform/fs.hpp>
#include <windhover/platform/process.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <map>

namespace windhover::cli {

namespace fs = std::filesystem;

namespace {

// Smaller differences are noise.
constexpr double kMinGain = 0.03;

using Settings = std::map<std::string, std::string>;  // "std_pch" -> "true"

constexpr std::array<std::string_view, 6> kStandards{"c++11", "c++14", "c++17", "c++20", "c++23", "c++26"};

Settings settingsOf(const manifest::Manifest& m, const std::string& config) {
    const auto on = [](const auto& v) { return v && v->value ? "true" : "false"; };
    Settings s{{"std_pch", on(m.defaults.stdPch)}, {"project_pch", on(m.defaults.projectPch)}};
    if (const auto c = model::resolveConfig(m, config)) s["unity"] = c->unity ? "true" : "false";
    if (m.project.cxxStd) s["cxx_std"] = kStandards.at(static_cast<std::size_t>(m.project.cxxStd->value));
    return s;
}

std::string shown(const std::string& key, const std::string& value) {
    return key == "unity" ? std::format("unity = {{ enabled = {} }}", value) : key == "cxx_std" ? std::format("cxx_std = \"{}\"", value) : key + " = " + value;
}

// The [table] of a setting.
std::string tableOf(const std::string& key, const std::string& config) {
    return key == "unity" ? "configs." + config : key == "cxx_std" ? "project" : "defaults";
}

// Seconds of a full build with these settings; nullopt when it fails.
std::optional<double> timeBuild(const Session& s, const std::string& config, const Settings& settings, unsigned jobs) {
    std::error_code ec;
    fs::remove_all(s.root / "out" / "tune" / config, ec);
    fs::remove_all(s.root / ".windhover" / "tune" / config, ec);
    platform::ProcessSpec spec;
    const auto self = platform::executablePath();
    if (!self) return std::nullopt;
    spec.exe = *self;
    spec.args = {"-C", platform::toUtf8(s.root), "__tune", config, std::to_string(jobs)};
    for (const auto& [key, value] : settings) spec.args.push_back(key + "=" + value);
    spec.captureOutput = true;
    const auto start = std::chrono::steady_clock::now();
    const auto r = platform::runProcess(spec);
    if (!r || r->exitCode != 0) {
        diag::verbose("{}", r ? r->output : r.error().message);
        return std::nullopt;
    }
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

std::string setInTable(std::string_view text, const std::string& table, const std::string& key, const std::string& line) {
    std::string out;
    std::size_t header = std::string::npos;  // where the table's first line goes
    bool inside = false, done = false;
    for (std::string_view rest = text; !rest.empty();) {
        const auto nl = rest.find('\n');
        const std::string_view was = rest.substr(0, nl == std::string_view::npos ? nl : nl + 1);
        rest.remove_prefix(was.size());
        const std::string t = trim(was.substr(0, was.find_first_of("#\n")));
        if (t.starts_with('[')) inside = t == "[" + table + "]";
        const auto equals = t.find('=');
        if (inside && !done && equals != std::string::npos && trim(std::string_view(t).substr(0, equals)) == key) {
            const auto comment = was.find('#');
            out += line + (comment == std::string_view::npos ? "\n" : "  " + std::string(was.substr(comment)));
            done = true;
            continue;
        }
        out += was;
        if (inside && t.starts_with('[')) {
            if (!out.ends_with('\n')) out += '\n';
            header = out.size();
        }
    }
    if (done) return out;
    if (header != std::string::npos) return out.insert(header, line + "\n");
    if (!out.empty() && !out.ends_with('\n')) out += '\n';
    return out + std::format("\n[{}]\n{}\n", table, line);
}

int buildForTuning(Session& s, const std::string& config, unsigned jobs, const std::vector<std::string>& settings) {
    auto& m = *s.manifest;
    m.cache.reset();  // the compiler shall work
    for (const auto& kv : settings) {
        const auto equals = kv.find('=');
        const std::string key = kv.substr(0, equals), value = kv.substr(std::min(equals, kv.size() - 1) + 1);
        const bool on = value == "true";
        if (key == "std_pch") m.defaults.stdPch = {on, {}};
        else if (key == "project_pch") m.defaults.projectPch = {on, {}};
        else if (key == "cxx_std") m.project.cxxStd = {static_cast<manifest::CxxStd>(std::ranges::find(kStandards, value) - kStandards.begin()), {}};
        else if (key == "unity") {
            auto c = std::ranges::find_if(m.configs, [&](const manifest::Config& x) { return x.name.value == config; });
            if (c == m.configs.end()) {
                c = m.configs.emplace(m.configs.end());
                c->name = {config, {}};
            }
            if (!c->unity) c->unity.emplace();
            c->unity->enabled = {on, {}};
        }
    }
    BuildOptions o;
    o.config = std::format("{}/{}", model::kTunePlatform, config);
    o.jobs = jobs;
    return cmdBuild(s, o);
}

int cmdTune(Session& s, const BuildOptions& o, bool apply) {
    const std::string config = o.config.value_or(model::configNames(*s.manifest).front());
    if (!model::configPlatform(config).empty()) {
        diag::write(diag::Stream::Err, "error: tune builds for this machine only\n");
        return kUsage;
    }
    if (apply && !platform::statFile(s.root / manifest::manifestName(s.root)).exists) {
        diag::write(diag::Stream::Err, std::format("error: --apply edits {}, which this project does not have; run tune without it\n", manifest::kManifestName));
        return kUsage;
    }
    // Every plan writes it for the editor, but those of this command are not for it.
    const fs::path commandsFile = s.root / "compile_commands.json";
    const auto commands = platform::statFile(commandsFile).exists ? std::optional(platform::readFile(commandsFile)) : std::nullopt;
    const auto finish = [&](int rc) {
        std::error_code ec;
        fs::remove_all(s.root / "out" / "tune", ec);
        fs::remove_all(s.root / ".windhover" / "tune", ec);
        if (!commands) fs::remove(commandsFile, ec);
        else if (*commands) (void)platform::atomicWrite(commandsFile, **commands);
        return rc;
    };

    const Settings before = settingsOf(*s.manifest, config);
    Settings best = before;
    diag::info("tune: building '{}' several times to compare settings (without the cache)", config);
    // The first build reads files that later ones find in memory.
    const auto first = timeBuild(s, config, best, o.jobs);
    if (!first) {
        diag::write(diag::Stream::Err, std::format("error: '{}' does not build; run `wind build -c {}` first\n", config, config));
        return finish(kBuildFailed);
    }
    std::string table = std::format("{:>9}  {:>9}  {:>7}  {}\n", "before", "after", "change", "setting");
    std::vector<std::string> hints;
    const auto compare = [&](const std::string& key, const std::string& value) {
        Settings other = best;
        other[key] = value;
        // New, old, old, new: a machine that slowly gets faster or slower favors neither.
        double was[2], is[2];
        const std::array order{std::pair{true, 0}, std::pair{false, 0}, std::pair{false, 1}, std::pair{true, 1}};
        for (const auto& [isNew, i] : order) {
            const auto t = timeBuild(s, config, isNew ? other : best, o.jobs);
            if (!t) {
                table += std::format("{:>9}  {:>9}  {:>7}  {}\n", "", "", "", shown(key, value) + (isNew ? "  (does not build)" : "  (stopped building)"));
                return false;
            }
            (isNew ? is : was)[i] = *t;
            if (!isNew && i == 0 && is[0] > was[0] * 1.2) {  // no need to look twice
                table += std::format("{:>7.2f} s  {:>7.2f} s  {:>+6.1f}%  {}\n", was[0], is[0], (is[0] / was[0] - 1) * 100, shown(key, value));
                return false;
            }
        }
        const double change = (is[0] + is[1]) / (was[0] + was[1]) - 1;
        const bool sure = change <= -kMinGain && std::max(is[0], is[1]) < std::min(was[0], was[1]);
        table += std::format("{:>7.2f} s  {:>7.2f} s  {:>+6.1f}%  {}{}\n", (was[0] + was[1]) / 2, (is[0] + is[1]) / 2, change * 100, shown(key, value),
                             sure ? "  <- faster" : "");
        return sure;
    };
    const auto flipped = [&](const std::string& key) { return best.at(key) == "true" ? "false" : "true"; };
    if (compare("std_pch", flipped("std_pch"))) best["std_pch"] = flipped("std_pch");
    if (best.at("std_pch") == "true" && compare("project_pch", flipped("project_pch"))) best["project_pch"] = flipped("project_pch");
    if (compare("unity", flipped("unity"))) best["unity"] = flipped("unity");
    if (const auto std = best.find("cxx_std"); std != best.end()) {
        const auto at = std::ranges::find(kStandards, std->second);
        if (at > kStandards.begin() + 2 && compare("cxx_std", std::string(*(at - 1))))
            hints.push_back(std::format("The standard headers grow with every C++ version: this project also builds as {}, and faster. "
                                        "That is your choice, so --apply leaves cxx_std alone.", *(at - 1)));
    }
    diag::write(diag::Stream::Out, table);
    std::vector<std::string> changed;
    for (const auto& [key, value] : best)
        if (value != before.at(key)) changed.push_back(key);
    if (changed.empty()) {
        diag::write(diag::Stream::Out, "\nno setting makes full builds clearly faster; keep what you have\n");
    } else if (!apply) {
        diag::write(diag::Stream::Out, "\nset in windhover.toml (or run it again with --apply):\n");
        for (const auto& key : changed) diag::write(diag::Stream::Out, std::format("  [{}]  {}\n", tableOf(key, config), shown(key, best.at(key))));
    } else {
        const fs::path file = s.root / manifest::manifestName(s.root);
        auto text = platform::readFile(file);
        if (!text) {
            s.report(text.error());
            return finish(kUsage);
        }
        for (const auto& key : changed) *text = setInTable(*text, tableOf(key, config), key, shown(key, best.at(key)));
        diag::Diagnostics d;
        if (!manifest::parse(*text, platform::toUtf8(file), d, {.checkReferences = false})) {
            s.report(d);
            diag::write(diag::Stream::Err, "error: the edited manifest does not parse; nothing was changed\n");
            return finish(kInternal);
        }
        if (auto w = platform::atomicWrite(file, *text); !w) {
            s.report(w.error());
            return finish(kInternal);
        }
        for (const auto& key : changed) diag::write(diag::Stream::Out, std::format("set {} in [{}]\n", shown(key, best.at(key)), tableOf(key, config)));
    }
    if (best.at("unity") == "true" && before.at("unity") != "true")
        hints.push_back("A unity build can change what code means: run `wind check --unity` and your tests with it.");
    for (const auto& h : hints) diag::write(diag::Stream::Out, h + "\n");
    return finish(kOk);
}

}  // namespace windhover::cli
