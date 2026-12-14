#include <cmakeplus/export/export.hpp>

#include <format>
#include <map>
#include <set>

namespace cmakeplus::exporter {

std::string targetGraphDot(const graph::Graph& g) {
    // Map each output artifact to its target, then derive edges from the
    // inputs of every target's actions.
    std::map<std::uint32_t, std::size_t> ownerOf;  // artifact -> target index
    const auto targets = g.targets();
    for (std::size_t i = 0; i < targets.size(); ++i)
        for (auto out : targets[i].outputs) ownerOf[out.v] = i;

    std::set<std::pair<std::size_t, std::size_t>> edges;
    for (const auto& a : g.actions()) {
        if (a.kind != graph::ActionKind::Link && a.kind != graph::ActionKind::Archive) continue;
        // The consuming target is the one owning this action's primary output.
        auto self = ownerOf.find(a.outputs.front().v);
        if (self == ownerOf.end()) continue;
        for (auto in : a.inputs) {
            auto dep = ownerOf.find(in.v);
            if (dep != ownerOf.end() && dep->second != self->second) edges.emplace(self->second, dep->second);
        }
    }

    std::string o = std::format("digraph \"{}\" {{\n  rankdir=LR;\n  node [shape=box, fontname=\"Helvetica\"];\n",
                                jsonEscape(g.meta().projectName));
    for (const auto& t : targets) {
        const char* shape = t.kind == model::TargetKind::Executable ? "box"
                            : t.kind == model::TargetKind::SharedLibrary ? "component"
                                                                         : "folder";
        o += std::format("  \"{}\" [shape={}, label=\"{}\\n({})\"];\n", jsonEscape(t.name), shape,
                         jsonEscape(t.name), model::toString(t.kind));
    }
    for (const auto& [from, to] : edges)
        o += std::format("  \"{}\" -> \"{}\";\n", jsonEscape(targets[from].name), jsonEscape(targets[to].name));
    o += "}\n";
    return o;
}

}  // namespace cmakeplus::exporter
