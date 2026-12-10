#include "viewer_app.h"

namespace viewer {

void ViewerApp::selectInstance(uint32_t id, bool additive) {
    if (id >= model.instanceCount()) return;
    if (selectionMask.size() != model.instanceCount())
        selectionMask.assign(model.instanceCount(), 0);
    if (!additive)
    {
        if (selectionCount > 0)
            std::fill(selectionMask.begin(), selectionMask.end(), 0u);
        selectionMask[id] = 1u;
        selectionCount = 1;
    }
    else if (selectionMask[id] != 0u)
    {
        selectionMask[id] = 0u;
        if (selectionCount > 0) --selectionCount;
    }
    else
    {
        selectionMask[id] = 1u;
        ++selectionCount;
    }
    selectedId = id;
    if (pipeline)
        pipeline->uploadSelection(g, selectionMask.data(), selectionMask.size());
    std::printf("[select] instance %u %s, selected=%zu%s\n", id,
                additive ? "toggled" : "replaced", selectionCount,
                isolateMode ? " (isolate on)" : "");
}

std::map<std::string, std::vector<uint32_t>> ViewerApp::buildNameGroups(int /*depth*/) {
    std::map<std::string, std::vector<uint32_t>> groups;
    const auto* inst = model.instanceData();
    for (size_t i = 0; i < model.instanceCount(); ++i)
    {
        std::string path(model.properties().name(inst[i].propertyId));
        std::string_view p;
        if (model.properties().find(inst[i].propertyId, "node_path", &p) && !p.empty())
            path.assign(p.data(), p.size());
        std::string key;
        for (size_t k = 0; k < path.size(); ++k) { if (path[k] == '/' || path[k] == '\\') break; key.push_back(path[k]); }
        if (key.empty()) key = "(unnamed)";
        groups[key].push_back(static_cast<uint32_t>(i));
    }
    return groups;
}

HNode ViewerApp::buildHierarchy() {
    HNode root;
    const auto* inst = model.instanceData();
    for (size_t i = 0; i < model.instanceCount(); ++i)
    {
        std::string path(model.properties().name(inst[i].propertyId));
        std::string_view p;
        if (model.properties().find(inst[i].propertyId, "node_path", &p) && !p.empty())
            path.assign(p.data(), p.size());
        HNode* cur = &root;
        std::string seg;
        for (size_t k = 0; k <= path.size(); ++k)
        {
            const bool end = (k == path.size() || path[k] == '/' || path[k] == '\\');
            if (!end) { seg.push_back(path[k]); continue; }
            if (!seg.empty()) { cur = &cur->kids[seg]; cur->ids.push_back(static_cast<uint32_t>(i)); }
            seg.clear();
        }
        if (path.empty()) root.ids.push_back(static_cast<uint32_t>(i));
    }
    return root;
}

SceneGraph ViewerApp::buildSceneGraph(std::vector<int>* outInstToNode) {
    SceneGraph g;
    g.root = 0;
    g.nodes.push_back(SceneNode{ -1, "(root)", "", {}, {} });
    if (outInstToNode) outInstToNode->assign(model.instanceCount(), -1);
    std::map<std::string, int> pathToId;
    pathToId[""] = g.root;
    const auto* inst = model.instanceData();
    for (size_t i = 0; i < model.instanceCount(); ++i)
    {
        std::string full(model.properties().name(inst[i].propertyId));
        std::string_view p;
        if (model.properties().find(inst[i].propertyId, "node_path", &p) && !p.empty())
            full.assign(p.data(), p.size());
        std::string curPath;
        std::string seg;
        int parent = g.root;
        for (size_t k = 0; k <= full.size(); ++k)
        {
            const bool end = (k == full.size() || full[k] == '/' || full[k] == '\\');
            if (!end) { seg.push_back(full[k]); continue; }
            if (!seg.empty()) {
                if (!curPath.empty()) curPath.push_back('/');
                curPath += seg;
                auto it = pathToId.find(curPath);
                if (it == pathToId.end()) {
                    int id = static_cast<int>(g.nodes.size());
                    g.nodes.push_back(SceneNode{parent, seg, curPath, {}, {}});
                    g.nodes[parent].children.push_back(id);
                    pathToId[curPath] = id;
                    parent = id;
                } else {
                    parent = it->second;
                }
                seg.clear();
            }
        }
        const int leaf = (parent >= 0) ? parent : g.root;
        g.nodes[leaf].instanceIds.push_back(static_cast<uint32_t>(i));
        if (outInstToNode && i < outInstToNode->size()) (*outInstToNode)[i] = leaf;
        // also add to ancestors for subtree ops
        for (int a = leaf; a >= 0; a = g.nodes[a].parent) {
            if (a != leaf) g.nodes[a].instanceIds.push_back(static_cast<uint32_t>(i));
        }
    }
    // dedupe ancestor instance lists (built by pushing per-instance)
    for (auto& n : g.nodes) {
        std::sort(n.instanceIds.begin(), n.instanceIds.end());
        n.instanceIds.erase(std::unique(n.instanceIds.begin(), n.instanceIds.end()), n.instanceIds.end());
    }
    return g;
}

size_t ViewerApp::selectByName(const std::string& needle, bool additive) {
    if (needle.empty() || !pipeline || model.instanceCount() == 0) return 0;
    if (selectionMask.size() != model.instanceCount()) selectionMask.assign(model.instanceCount(), 0);
    if (!additive && selectionCount > 0) { std::fill(selectionMask.begin(), selectionMask.end(), 0u); selectionCount = 0; }
    std::string lowerNeedle = needle;
    for (auto& c : lowerNeedle) c = (char)std::tolower((unsigned char)c);
    const auto* inst = model.instanceData();
    size_t hits = 0;
    for (size_t i = 0; i < model.instanceCount(); ++i)
    {
        std::string name(model.properties().name(inst[i].propertyId));
        std::string lower = name;
        for (auto& c : lower) c = (char)std::tolower((unsigned char)c);
        bool match = lower.find(lowerNeedle) != std::string::npos;
        if (!match)
        {
            // Subtree selection: also match node_path property (exported by converter).
            std::string_view path;
            if (model.properties().find(inst[i].propertyId, "node_path", &path))
            {
                std::string lp(path);
                for (auto& c : lp) c = (char)std::tolower((unsigned char)c);
                match = lp.find(lowerNeedle) != std::string::npos;
            }
        }
        if (!match) continue;
        if (selectionMask[i] == 0u) { selectionMask[i] = 1u; ++selectionCount; ++hits; selectedId = (uint32_t)i; }
    }
    pipeline->uploadSelection(g, selectionMask.data(), selectionMask.size());
    std::printf("[select] name='%s' hits=%zu selected=%zu\n", needle.c_str(), hits, selectionCount);
    return hits;
}

} // namespace viewer
