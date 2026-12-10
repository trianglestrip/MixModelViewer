#include "fbx_bake.h"

#include <ufbx.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

#include "ufbx_mesh_util.h"

namespace viewer {

bool bakeFbx(const std::string& path, size_t requestedInstances,
             BakedScene* out, std::string* error)
{
    std::vector<float>& interleaved = out->interleaved;
    std::vector<DrawArraysIndirectCommand>& commands = out->commands;
    float (&boundsMin)[3] = out->boundsMin;
    float (&boundsMax)[3] = out->boundsMax;
    size_t& bakedVertices = out->vertices;
    bool& hasTransparency = out->hasTransparency;

    // ---------------------------------------------------------------------------
    // Phase 1: parse. Single thread, no ufbx thread pool - the naive path.
    // ---------------------------------------------------------------------------
    const auto t0 = std::chrono::high_resolution_clock::now();
    ufbx_load_opts opts = {};
    opts.generate_missing_normals = true;
    opts.ignore_animation = true;
    opts.ignore_embedded = true;
    opts.ignore_missing_external_files = true;
    ufbx_error ufbxError;
    ufbx_scene* scene = ufbx_load_file(path.c_str(), &opts, &ufbxError);
    if (!scene)
    {
        if (error)
            *error = std::string("FBX load failed: ") +
                     (ufbxError.description.data ? ufbxError.description.data : "unknown");
        return false;
    }
    const auto t1 = std::chrono::high_resolution_clock::now();
    out->parseMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // ---------------------------------------------------------------------------
    // Phase 2: extract + world bake.
    // ---------------------------------------------------------------------------
    // Reload hygiene: drop the previous model's baked data and bounds before
    // filling fresh ones (parse already succeeded, so a failure above leaves
    // the old GPU buffers untouched and still drawable).
    interleaved.clear();
    commands.clear();
    hasTransparency = false;
    boundsMin[0] = boundsMin[1] = boundsMin[2] = 1e30f;
    boundsMax[0] = boundsMax[1] = boundsMax[2] = -1e30f;
    bakedVertices = 0;
    std::vector<const ufbx_node*> meshNodes;
    meshNodes.reserve(scene->nodes.count);
    for (size_t n = 0; n < scene->nodes.count; ++n)
    {
        const ufbx_node* node = scene->nodes[n];
        if (node->mesh && node->mesh->num_indices > 0) meshNodes.push_back(node);
    }
    const size_t sourceCount = meshNodes.size();
    if (sourceCount == 0)
    {
        if (error) *error = "no meshes found in " + path;
        ufbx_free_scene(scene);
        return false;
    }
    // --instances replicates the source nodes in order, cycling like the
    // converter's instance stage does, so synthetic stress scenes stay
    // comparable across the two executables.
    const size_t instanceTotal = requestedInstances > 0 ? requestedInstances : sourceCount;

    // Pre-count triangle corners per source to reserve the interleaved array
    // once (310k instances x 36 corners would otherwise realloc ~28 times).
    std::vector<uint32_t> sourceCorners(sourceCount);
    for (size_t s = 0; s < sourceCount; ++s)
    {
        const ufbx_mesh* mesh = meshNodes[s]->mesh;
        uint32_t triangles = 0;
        for (size_t f = 0; f < mesh->faces.count; ++f)
            if (mesh->faces[f].num_indices >= 3)
                triangles += mesh->faces[f].num_indices - 2;
        sourceCorners[s] = triangles * 3;
    }
    size_t reserveCorners = 0;
    for (size_t s = 0; s < sourceCount; ++s)
        reserveCorners += size_t(sourceCorners[s]) * (instanceTotal / sourceCount + 1);
    interleaved.reserve(reserveCorners * 12);

    commands.reserve(instanceTotal);

    // Scene bounds come from baked vertex positions (expanded per corner).
    // This used to fold only node translations, which degenerates to radius 0
    // for single-instance models (ferrari: every part at the origin) and
    // parked the camera inside the geometry - black frame. Vertex bounds
    // match the converter's expanded-AABB framing intent.

    std::vector<uint32_t> triScratch(256);
    for (size_t i = 0; i < instanceTotal; ++i)
    {
        const ufbx_node* node = meshNodes[i % sourceCount];
        const ufbx_mesh* mesh = node->mesh;
        const ufbx_matrix m = node->geometry_to_world;

        const uint32_t firstVertex = static_cast<uint32_t>(interleaved.size() / 12);
        for (size_t f = 0; f < mesh->faces.count; ++f)
        {
            const ufbx_face face = mesh->faces[f];
            if (face.num_indices < 3) continue;
            // Per-face base color from the face's material (same source the
            // converter packs into triColors: PBR base color, else FBX
            // diffuse). The fallback is the baseline viewer's neutral gray;
            // alpha is clamped for the blend test - the baseline has no
            // sorting, only a single sorted-instance-order blend pass.
            fvm::MaterialSample sample =
                fvm::sampleMaterial(nullptr, fvm::MaterialSample{0.62f, 0.70f, 0.80f, 1.0f});
            float rough = 0.45f, metal = 0.05f;
            const ufbx_material* faceMat = nullptr;
            if (mesh->face_material.count > f)
            {
                const int32_t mi = mesh->face_material[f];
                if (mi >= 0 && static_cast<size_t>(mi) < mesh->materials.count)
                    faceMat = mesh->materials[mi];
            }
            else if (mesh->materials.count > 0)
            {
                faceMat = mesh->materials[0];
            }
            if (faceMat)
            {
                sample = fvm::sampleMaterial(faceMat, sample);
                if (faceMat->pbr.roughness.has_value)
                    rough = std::clamp(static_cast<float>(faceMat->pbr.roughness.value_real), 0.0f, 1.0f);
                if (faceMat->pbr.metalness.has_value)
                    metal = std::clamp(static_cast<float>(faceMat->pbr.metalness.value_real), 0.0f, 1.0f);
            }
            const float cr = sample.r, cg = sample.g, cb = sample.b;
            const float alpha = std::clamp(sample.a, 0.0f, 1.0f);
            if (alpha < 0.999f) hasTransparency = true;
            const uint32_t emitted = fvm::triangulateFace(mesh, face, triScratch);
            const uint32_t used = emitted * 3;
            for (uint32_t t = 0; t + 2 < used; t += 3)
            {
                for (int k = 0; k < 3; ++k)
                {
                    const uint32_t corner = triScratch[t + k];
                    const ufbx_vec3 p = fvm::meshPosition(mesh, corner);
                    const ufbx_vec3 n = fvm::meshNormal(mesh, corner);

                    // Full geometry-to-world transform for the position.
                    const float wx = static_cast<float>(m.cols[0].x * p.x + m.cols[1].x * p.y + m.cols[2].x * p.z + m.cols[3].x);
                    const float wy = static_cast<float>(m.cols[0].y * p.x + m.cols[1].y * p.y + m.cols[2].y * p.z + m.cols[3].y);
                    const float wz = static_cast<float>(m.cols[0].z * p.x + m.cols[1].z * p.y + m.cols[2].z * p.z + m.cols[3].z);
                    boundsMin[0] = std::min(boundsMin[0], wx);
                    boundsMin[1] = std::min(boundsMin[1], wy);
                    boundsMin[2] = std::min(boundsMin[2], wz);
                    boundsMax[0] = std::max(boundsMax[0], wx);
                    boundsMax[1] = std::max(boundsMax[1], wy);
                    boundsMax[2] = std::max(boundsMax[2], wz);

                    // Rotation part only for the normal, then renormalize -
                    // the same treatment the FVM shader applies via its
                    // instance quaternion + uniform scale.
                    float nx = static_cast<float>(m.cols[0].x * n.x + m.cols[1].x * n.y + m.cols[2].x * n.z);
                    float ny = static_cast<float>(m.cols[0].y * n.x + m.cols[1].y * n.y + m.cols[2].y * n.z);
                    float nz = static_cast<float>(m.cols[0].z * n.x + m.cols[1].z * n.y + m.cols[2].z * n.z);
                    const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
                    if (nl > 1e-8f) { nx /= nl; ny /= nl; nz /= nl; }
                    else { nx = 0.0f; ny = 1.0f; nz = 0.0f; }

                    interleaved.push_back(wx);
                    interleaved.push_back(wy);
                    interleaved.push_back(wz);
                    interleaved.push_back(nx);
                    interleaved.push_back(ny);
                    interleaved.push_back(nz);
                    interleaved.push_back(cr);
                    interleaved.push_back(cg);
                    interleaved.push_back(cb);
                    interleaved.push_back(alpha);
                    interleaved.push_back(rough);
                    interleaved.push_back(metal);
                }
            }
        }
        const uint32_t vertexCount =
            static_cast<uint32_t>(interleaved.size() / 12) - firstVertex;
        commands.push_back({vertexCount, 1u, firstVertex, 0u});
    }
    ufbx_free_scene(scene);
    bakedVertices = interleaved.size() / 12;
    const auto t2 = std::chrono::high_resolution_clock::now();
    out->bakeMs = std::chrono::duration<double, std::milli>(t2 - t1).count();
    return true;
}

} // namespace viewer
