// ufbx mesh/material helpers shared by the converter and the baseline viewer.
//
// Index-space note (the source of the historical scrambled-face bug): ufbx
// attribute `indices[]` are indexed in CORNER space (up to mesh->num_indices),
// so these helpers take the per-corner index directly.
#pragma once

#include <ufbx.h>

#include <cstdint>
#include <vector>

namespace fvm {

inline ufbx_vec3 meshPosition(const ufbx_mesh* mesh, uint32_t corner)
{
    if (mesh->vertex_position.exists && mesh->vertex_position.indices.count > corner)
        return mesh->vertex_position.values[mesh->vertex_position.indices[corner]];
    if (mesh->vertex_indices.count > corner)
        return mesh->vertices[mesh->vertex_indices[corner]];
    return ufbx_vec3{0, 0, 0};
}

inline ufbx_vec3 meshNormal(const ufbx_mesh* mesh, uint32_t corner)
{
    if (mesh->vertex_normal.exists && mesh->vertex_normal.indices.count > corner)
        return mesh->vertex_normal.values[mesh->vertex_normal.indices[corner]];
    return ufbx_vec3{0, 1, 0};
}

// Triangulates one face into `scratch` (resized as needed) and returns the
// number of TRIANGLES written; each triangle is 3 corner-space indices.
//
// ufbx_triangulate_face already returns a triangle count, not an index count;
// the fan fallback stays in the same corner space so the caller can
// dereference every index through meshPosition/meshNormal.
inline uint32_t triangulateFace(const ufbx_mesh* mesh, ufbx_face face,
                                std::vector<uint32_t>& scratch)
{
    const size_t needed = (face.num_indices - 2) * 3;
    if (scratch.size() < needed) scratch.resize(needed);
    uint32_t emitted = ufbx_triangulate_face(scratch.data(), scratch.size(), mesh, face);
    if (emitted == 0)
    {
        const uint32_t fanTris = face.num_indices - 2;
        for (uint32_t k = 0; k < fanTris; ++k)
        {
            scratch[(k + 0) * 3 + 0] = face.index_begin + 0;
            scratch[(k + 0) * 3 + 1] = face.index_begin + k + 1;
            scratch[(k + 0) * 3 + 2] = face.index_begin + k + 2;
        }
        emitted = fanTris;
    }
    return emitted;
}

struct MaterialSample
{
    float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
};

// PBR base color with FBX diffuse as fallback, alpha from PBR opacity or the
// inverted legacy transparency factor. No clamping: callers decide whether
// to clamp for their target storage.
inline MaterialSample sampleMaterial(const ufbx_material* mat, MaterialSample fallback)
{
    if (!mat) return fallback;
    MaterialSample out = fallback;
    if (mat->pbr.base_color.has_value)
    {
        out.r = static_cast<float>(mat->pbr.base_color.value_vec4.x);
        out.g = static_cast<float>(mat->pbr.base_color.value_vec4.y);
        out.b = static_cast<float>(mat->pbr.base_color.value_vec4.z);
    }
    else if (mat->fbx.diffuse_color.has_value)
    {
        out.r = static_cast<float>(mat->fbx.diffuse_color.value_vec4.x);
        out.g = static_cast<float>(mat->fbx.diffuse_color.value_vec4.y);
        out.b = static_cast<float>(mat->fbx.diffuse_color.value_vec4.z);
    }
    if (mat->pbr.opacity.has_value)
        out.a = static_cast<float>(mat->pbr.opacity.value_real);
    else if (mat->fbx.transparency_factor.has_value)
        out.a = 1.0f - static_cast<float>(mat->fbx.transparency_factor.value_real);
    return out;
}

} // namespace fvm
