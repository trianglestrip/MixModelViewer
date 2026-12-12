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
    selectionChanged.emit();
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
    if (outInstToNode) outInstToNode->assign(model.instanceCount(), -1);
    // The converter persists the source hierarchy (section kSectionSceneNodes:
    // parent, name, source id, per-instance node id). When present it is
    // authoritative - the path-derived tree below is only the fallback for
    // files converted before the section existed.
    if (model.hasSceneNodes())
    {
        const uint32_t nodeCount = model.sceneNodeCount();
        const fvm::SceneNodeRecord* records = model.sceneNodes();
        const char* names = model.sceneNodeNames();
        const int32_t* instNode = model.instanceNodeIds();
        g.nodes.resize(nodeCount);
        for (uint32_t i = 0; i < nodeCount; ++i)
        {
            SceneNode& n = g.nodes[i];
            n.parent = records[i].parent;
            n.name = names ? std::string(names + records[i].nameOffset, records[i].nameLen)
                           : std::string();
        }
        g.root = 0;
        for (uint32_t i = 0; i < nodeCount; ++i)
        {
            const int parent = g.nodes[i].parent;
            if (parent >= 0 && static_cast<uint32_t>(parent) < nodeCount)
                g.nodes[parent].children.push_back(static_cast<int>(i));
        }
        // Full path labels (parents precede children in the stored order).
        for (uint32_t i = 0; i < nodeCount; ++i)
        {
            const int parent = g.nodes[i].parent;
            const std::string& name = g.nodes[i].name;
            if (parent < 0)
                g.nodes[i].path.clear(); // root: no path prefix in labels
            else if (static_cast<uint32_t>(parent) < nodeCount &&
                     !g.nodes[parent].path.empty())
                g.nodes[i].path = g.nodes[parent].path + "/" + name;
            else
                g.nodes[i].path = name;
        }
        if (instNode)
        {
            // Ancestors receive their whole subtree (subtree select/hide/isolate).
            for (size_t i = 0; i < model.instanceCount(); ++i)
            {
                const int node = instNode[i];
                if (node < 0 || static_cast<uint32_t>(node) >= nodeCount) continue;
                g.nodes[node].instanceIds.push_back(static_cast<uint32_t>(i));
                if (outInstToNode) (*outInstToNode)[i] = node;
                for (int a = g.nodes[node].parent; a >= 0 && static_cast<uint32_t>(a) < nodeCount;
                     a = g.nodes[a].parent)
                    g.nodes[a].instanceIds.push_back(static_cast<uint32_t>(i));
            }
        }
        for (auto& n : g.nodes)
        {
            std::sort(n.instanceIds.begin(), n.instanceIds.end());
            n.instanceIds.erase(std::unique(n.instanceIds.begin(), n.instanceIds.end()),
                                n.instanceIds.end());
        }
        return g;
    }
    g.root = 0;
    g.nodes.push_back(SceneNode{ -1, "(root)", "", {}, {} });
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

void ViewerApp::applyPendingSelection()
{
    if (!pipeline) return;
    // --select-name before the loop (the CLI name test runs after it): lets a
    // benchmark exercise scheduling with a large selection.
    if (!selectName.empty()) { selectByName(selectName, false); return; }
    if (selectNodeId < 0) return;
    std::vector<int> instToNode;
    SceneGraph sg = buildSceneGraph(&instToNode);
    if (static_cast<size_t>(selectNodeId) >= sg.nodes.size()) return;
    const SceneNode& n = sg.nodes[selectNodeId];
    if (selectionMask.size() != model.instanceCount())
        selectionMask.assign(model.instanceCount(), 0);
    std::fill(selectionMask.begin(), selectionMask.end(), 0u);
    selectionCount = 0;
    for (uint32_t id : n.instanceIds)
        if (id < selectionMask.size() && selectionMask[id] == 0)
        {
            selectionMask[id] = 1;
            ++selectionCount;
            selectedId = id;
        }
    selectionChanged.emit();
}

bool ViewerApp::pickRegion(int x0, int y0, int x1, int y1, std::vector<uint32_t>* outIds)
{
    if (!pipeline || !scheduler || !outIds || !g) return false;
    x0 = std::max(0, std::min(x0, width - 1));
    x1 = std::max(0, std::min(x1, width - 1));
    y0 = std::max(0, std::min(y0, height - 1));
    y1 = std::max(0, std::min(y1, height - 1));
    if (x1 < x0) std::swap(x0, x1);
    if (y1 < y0) std::swap(y0, y1);
    const int rw = x1 - x0 + 1;
    const int rh = y1 - y0 + 1;

    // Full-window id buffer, read back only for the rectangle. A rectangle
    // pick cannot reuse the 1x1 skew: scaling the projection by the rect size
    // loses rasterization precision on huge clipped triangles (measured: a
    // 2-pixel rect at the screen centre missed an instance the point pick
    // hit). Rendering the ordinary view and reading the rect is exact.
    std::string error;
    if (!pickTarget.resize(g, width, height, &error))
    {
        std::fprintf(stderr, "[select] pick target resize failed: %s\n", error.c_str());
        return false;
    }
    const float pickNear = std::max(radius * 0.02f, 0.01f);
    const float pickFar = std::max(radius * 20.0f, 100.0f);
    const viewer::mat4 pickViewM = viewer::lookAtRH(
        camera.eye(), camera.focus, viewer::vec3(0, 0, 1));
    const viewer::mat4 pickProjM = viewer::perspectiveZO(
        0.9f, static_cast<float>(width) / height, pickNear, pickFar);
    const viewer::mat4 vp = pickProjM * pickViewM;
    float pickVP[16], pickFrustum[24];
    viewer::flatten(vp, pickVP);
    viewer::buildFrustum(vp, pickFrustum);
    const viewer::vec3 eyePos = camera.eye();
    const float pickEye[3] = {eyePos.x, eyePos.y, eyePos.z};
    // ndc 0/0 => the projection skew is the identity: the target holds the
    // plain view at full resolution.
    pipeline->renderPick(g, pickVP, pickFrustum, &eyePos.x,
                         scheduler->update(pickEye), &pickTarget, 0.0f, 0.0f);

    std::vector<uint32_t> pixels(static_cast<size_t>(rw) * rh, 0);
    // glReadPixels is bottom-up: the rect's bottom row is y1 in top-down coords.
    pickTarget.readSubRegion(g, x0, height - 1 - y1, rw, rh, pixels.data());
    // Restore the 1x1 point-pick target.
    if (!pickTarget.resize(g, 1, 1, &error))
        std::fprintf(stderr, "[select] pick target restore failed: %s\n", error.c_str());

    std::vector<uint32_t> ids;
    ids.reserve(pixels.size());
    for (uint32_t encoded : pixels)
        if (encoded != 0u) ids.push_back(encoded - 1u);
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    *outIds = std::move(ids);
    return true;
}

size_t ViewerApp::selectBox(int x0, int y0, int x1, int y1, bool additive)
{
    if (!pipeline || !scheduler) return 0;
    if (selectionMask.size() != model.instanceCount())
        selectionMask.assign(model.instanceCount(), 0);
    if (!additive && selectionCount > 0)
    {
        std::fill(selectionMask.begin(), selectionMask.end(), 0u);
        selectionCount = 0;
    }
    // Cap the exact id buffer: 512x512 texels is a 1 MB readback, beyond that
    // the projected-center approximation below is used instead.
    const int rw = std::abs(x1 - x0) + 1;
    const int rh = std::abs(y1 - y0) + 1;
    std::vector<uint32_t> ids;
    bool exact = false;
    if (rw * rh <= 512 * 512)
        exact = pickRegion(x0, y0, x1, y1, &ids);

    size_t added = 0;
    if (exact)
    {
        for (uint32_t id : ids)
            if (id < selectionMask.size() && selectionMask[id] == 0u)
            {
                selectionMask[id] = 1u;
                ++selectionCount;
                ++added;
                selectedId = id;
            }
    }
    else
    {
        // Approximation: instances whose transformed AABB center projects
        // inside the rectangle.
        const glm::mat4 bv = viewer::lookAtRH(camera.eye(), camera.focus, glm::vec3(0, 0, 1));
        const float bn = std::max(radius * 0.02f, 0.01f);
        const float bf = std::max(radius * 20.0f, 100.0f);
        const glm::mat4 bp = viewer::perspectiveZO(0.9f, static_cast<float>(width) / std::max(1, height), bn, bf);
        const glm::mat4 bvp = bp * bv;
        const auto* inst = model.instanceData();
        for (size_t i = 0; i < model.instanceCount(); ++i)
        {
            if (inst[i].visible == 0u) continue;
            const auto gv = model.geometry(inst[i].geometryId);
            const glm::vec3 local(gv.min[0] + gv.extent[0] * 0.5f,
                                  gv.min[1] + gv.extent[1] * 0.5f,
                                  gv.min[2] + gv.extent[2] * 0.5f);
            const glm::quat q(inst[i].q[3], inst[i].q[0], inst[i].q[1], inst[i].q[2]); // w,x,y,z
            const glm::vec3 world = q * (local * inst[i].scale) + glm::vec3(inst[i].t[0], inst[i].t[1], inst[i].t[2]);
            const glm::vec4 clip = bvp * glm::vec4(world, 1.0f);
            if (clip.w <= 0.0f) continue;
            const float sx = (clip.x / clip.w * 0.5f + 0.5f) * static_cast<float>(width);
            // Event coordinates are top-left origin (the same convention
            // cursorNdc/pick use), so NDC y flips: pixel = (0.5 - ndcY*0.5) * height.
            const float sy = (0.5f - clip.y / clip.w * 0.5f) * static_cast<float>(height);
            if (sx >= std::min(x0, x1) && sx <= std::max(x0, x1) &&
                sy >= std::min(y0, y1) && sy <= std::max(y0, y1))
            {
                if (selectionMask[i] == 0u)
                {
                    selectionMask[i] = 1u;
                    ++selectionCount;
                    ++added;
                    selectedId = static_cast<uint32_t>(i);
                }
            }
        }
    }
    selectionChanged.emit();
    std::printf("[select] box (%d,%d)-(%d,%d) %s selected=%zu (+%zu)\n",
                x0, y0, x1, y1, exact ? "exact" : "approx", selectionCount, added);
    return added;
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
    selectionChanged.emit();
    std::printf("[select] name='%s' hits=%zu selected=%zu\n", needle.c_str(), hits, selectionCount);
    return hits;
}

} // namespace viewer
