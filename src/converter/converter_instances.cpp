#include "converter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

#include "profile.h"
#include "taskflow/taskflow.hpp"

namespace {

// Extract a unit quaternion from a column-major 3x3 rotation matrix
// (columns already normalized, right-handed) and round-trip check it against
// the source matrix. glm::quat_cast does the Shepperd-method extraction;
// glm::mat3_cast rebuilds the 3x3 for the error metric. Column-major
// indexing: m[3*c + r] = M(r, c).
bool matrixToQuaternion(const float m[9], float outQ[4], double* maxError)
{
    const glm::mat3 src = glm::make_mat3(m);
    const glm::quat q = glm::quat_cast(src);
    const float qlen = glm::length(q);
    if (qlen <= 0.0f || !std::isfinite(qlen)) return false;
    const glm::quat qn = q / qlen;

    // Round-trip: rebuild the 3x3 from the quaternion (column-major, the
    // same layout the GLSL quatToMat3 shader helper uses) and compare.
    const glm::mat3 back = glm::mat3_cast(qn);
    const float* m2 = glm::value_ptr(back);
    double err = 0.0;
    for (int i = 0; i < 9; ++i) err = std::max(err, static_cast<double>(std::fabs(m[i] - m2[i])));
    if (maxError) *maxError = err;

    outQ[0] = qn.x;
    outQ[1] = qn.y;
    outQ[2] = qn.z;
    outQ[3] = qn.w;
    return true;
}

} // namespace

void collectInstanceSources(
    const ufbx_scene* scene,
    const std::map<const ufbx_mesh*, std::vector<uint32_t>>& meshToGeometry,
    const std::map<std::string, std::vector<uint32_t>>& nameToGeometry,
    const std::vector<fvm::GeometryBuild>& geometries,
    bool extractColors, tf::Executor& executor,
    std::vector<InstanceSource>& sources, InstanceSourceStats* stats)
{
    // Chunked parallel node traversal: every task owns a disjoint node-index
    // range and writes into its OWN local vector + counters, so there is no
    // shared mutable state and no locking. Appending the chunk vectors in
    // chunk (== node index) order after the join reproduces the exact element
    // order of the previous serial loop, keeping the output deterministic.
    constexpr size_t kCollectChunkSize = 16384;
    const size_t nodeCount = scene->nodes.count;
    const size_t collectChunkCount =
        (nodeCount + kCollectChunkSize - 1) / kCollectChunkSize;

    struct CollectChunk
    {
        std::vector<InstanceSource> sources;
        size_t nodesWithMesh = 0;
        size_t rotatedNodes = 0;
        size_t mirroredNodes = 0;
        double maxQuatError = 0.0;
    };

    std::vector<CollectChunk> collectChunks(collectChunkCount);
    {
        FVM_SCOPED_TIMER("instance_collect");
        tf::Taskflow stage;
        for (size_t c = 0; c < collectChunkCount; ++c)
        {
            stage.emplace([&, c]() {
                CollectChunk& out = collectChunks[c];
                const size_t begin = c * kCollectChunkSize;
                const size_t end = std::min(begin + kCollectChunkSize, nodeCount);
                for (size_t n = begin; n < end; ++n)
                {
                    const ufbx_node* node = scene->nodes[n];
                    if (!node->mesh) continue;
                    ++out.nodesWithMesh;
                    const std::vector<uint32_t>* gids = nullptr;
                    const auto meshIt = meshToGeometry.find(node->mesh);
                    if (meshIt != meshToGeometry.end())
                    {
                        gids = &meshIt->second;
                    }
                    else
                    {
                        const std::string nodeMeshName(node->mesh->name.data, node->mesh->name.length);
                        const auto nameIt = nameToGeometry.find(nodeMeshName);
                        if (nameIt == nameToGeometry.end()) continue;
                        gids = &nameIt->second;
                    }
                    // Build one instance per geometry piece (split meshes expand).
                    const std::vector<uint32_t>& gidList = *gids;
                    for (size_t gi = 0; gi < gidList.size(); ++gi)
                    {
                        InstanceSource src{};
                        src.geometryId = gidList[gi];
                        if (extractColors && node->materials.count > 0)
                        {
                            const int32_t mi = geometries[src.geometryId].materialIndex;
                            const size_t matIdx = (mi >= 0 && static_cast<size_t>(mi) < node->materials.count)
                                ? static_cast<size_t>(mi) : 0;
                            src.color = materialColor(node->materials.data[matIdx]);
                        }
                        src.name = std::string(node->name.data, node->name.length);
                        if (src.name.empty()) src.name = "node_" + std::to_string(n);
                        {
                            // Walk the source parents once: the chain feeds both
                            // the display path and the explicit scene-graph ids.
                            std::vector<std::string> chain;
                            chain.push_back(src.name);
                            const ufbx_node* p = node->parent;
                            int depth = 0;
                            while (p && p->name.length > 0 && depth < 32)
                            {
                                chain.push_back(std::string(p->name.data, p->name.length));
                                p = p->parent;
                                ++depth;
                            }
                            std::reverse(chain.begin(), chain.end());
                            std::string path;
                            for (const std::string& seg : chain)
                            {
                                if (!path.empty()) path.push_back('/');
                                path += seg;
                            }
                            src.nodePath = path;
                            src.nodeChain = std::move(chain);
                        }
                        src.t[0] = static_cast<float>(node->geometry_to_world.cols[3].x);
                        src.t[1] = static_cast<float>(node->geometry_to_world.cols[3].y);
                        src.t[2] = static_cast<float>(node->geometry_to_world.cols[3].z);

                        // Extract rotation + uniform scale from the 3x3 part. Columns are
                        // the transformed basis vectors; their lengths are the scale along
                        // each original axis.
                        const double cx = std::sqrt(
                            static_cast<double>(node->geometry_to_world.cols[0].x) * node->geometry_to_world.cols[0].x +
                            static_cast<double>(node->geometry_to_world.cols[0].y) * node->geometry_to_world.cols[0].y +
                            static_cast<double>(node->geometry_to_world.cols[0].z) * node->geometry_to_world.cols[0].z);
                        const double cy = std::sqrt(
                            static_cast<double>(node->geometry_to_world.cols[1].x) * node->geometry_to_world.cols[1].x +
                            static_cast<double>(node->geometry_to_world.cols[1].y) * node->geometry_to_world.cols[1].y +
                            static_cast<double>(node->geometry_to_world.cols[1].z) * node->geometry_to_world.cols[1].z);
                        const double cz = std::sqrt(
                            static_cast<double>(node->geometry_to_world.cols[2].x) * node->geometry_to_world.cols[2].x +
                            static_cast<double>(node->geometry_to_world.cols[2].y) * node->geometry_to_world.cols[2].y +
                            static_cast<double>(node->geometry_to_world.cols[2].z) * node->geometry_to_world.cols[2].z);
                        const double avgScale = (cx + cy + cz) / 3.0;
                        const double skew = avgScale > 0.0
                            ? std::max(std::max(std::fabs(cx - avgScale), std::fabs(cy - avgScale)),
                                       std::fabs(cz - avgScale)) / avgScale
                            : 0.0;
                        if (skew > 0.1)
                        {
                            std::fprintf(stderr, "[fbx2fvm] warning: node %zu has non-uniform scale "
                                                 "(%.3f, %.3f, %.3f); rendering as uniform %.4f\n",
                                         n, cx, cy, cz, avgScale);
                        }
                        const double det =
                            static_cast<double>(node->geometry_to_world.cols[0].x) *
                                (static_cast<double>(node->geometry_to_world.cols[1].y) * node->geometry_to_world.cols[2].z -
                                 static_cast<double>(node->geometry_to_world.cols[1].z) * node->geometry_to_world.cols[2].y) -
                            static_cast<double>(node->geometry_to_world.cols[1].x) *
                                (static_cast<double>(node->geometry_to_world.cols[0].y) * node->geometry_to_world.cols[2].z -
                                 static_cast<double>(node->geometry_to_world.cols[0].z) * node->geometry_to_world.cols[2].y) +
                            static_cast<double>(node->geometry_to_world.cols[2].x) *
                                (static_cast<double>(node->geometry_to_world.cols[0].y) * node->geometry_to_world.cols[1].z -
                                 static_cast<double>(node->geometry_to_world.cols[0].z) * node->geometry_to_world.cols[1].y);
                        src.scale = static_cast<float>(avgScale);
                        if (det < 0.0)
                        {
                            ++out.mirroredNodes;
                            // Fold the mirror into a negative scale (see InstanceSource note).
                            src.scale = -src.scale;
                        }

                        // Normalize the columns into a pure rotation matrix, then extract
                        // the quaternion with a round-trip error check.
                        float r[9];
                        if (avgScale > 1e-9)
                        {
                            for (int col = 0; col < 3; ++col)
                            {
                                const ufbx_vec3& colVec = node->geometry_to_world.cols[col];
                                const float inv = static_cast<float>(1.0 / (col == 0 ? cx : (col == 1 ? cy : cz)));
                                r[col * 3 + 0] = static_cast<float>(colVec.x) * inv;
                                r[col * 3 + 1] = static_cast<float>(colVec.y) * inv;
                                r[col * 3 + 2] = static_cast<float>(colVec.z) * inv;
                            }
                            if (det < 0.0)
                            {
                                // Undo the mirror folded into scale: flip one column so the
                                // basis is right-handed again.
                                r[6] = -r[6]; r[7] = -r[7]; r[8] = -r[8];
                            }
                            double err = 0.0;
                            if (matrixToQuaternion(r, src.q, &err))
                                out.maxQuatError = std::max(out.maxQuatError, err);
                        }
                        if (std::fabs(src.q[3] - 1.0f) > 1e-4f) ++out.rotatedNodes;

                        out.sources.push_back(src);
                    }
                }
            });
        }
        executor.run(stage).wait();
    }

    // Ordered merge: chunks in index order reproduce the serial traversal's
    // source order exactly; counters sum, quat error takes the max.
    sources.clear();
    InstanceSourceStats merged;
    for (CollectChunk& chunk : collectChunks)
    {
        sources.insert(sources.end(), chunk.sources.begin(), chunk.sources.end());
        merged.nodesWithMesh += chunk.nodesWithMesh;
        merged.rotatedNodes += chunk.rotatedNodes;
        merged.mirroredNodes += chunk.mirroredNodes;
        merged.maxQuatError = std::max(merged.maxQuatError, chunk.maxQuatError);
    }
    std::printf("[fbx2fvm] nodes with mesh=%zu mapped sources=%zu rotated=%zu mirrored=%zu "
                "maxQuatError=%.2e\n",
                merged.nodesWithMesh, sources.size(), merged.rotatedNodes,
                merged.mirroredNodes, merged.maxQuatError);
    if (sources.empty() && !geometries.empty())
    {
        InstanceSource src{};
        src.geometryId = 0;
        sources.push_back(src);
    }
    if (stats) *stats = merged;
}
