#pragma once

// Small helpers shared by the pipeline translation units (formerly an
// anonymous namespace in pipeline.cpp). Inline so every TU sees one copy
// of the statics.

#include "pipeline.h"

#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace gpu {

inline bool loadFile(const std::string& path, std::string* out)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        if (out) *out = "cannot open shader: " + path;
        return false;
    }
    out->assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return true;
}

// Locates a shader file without relying on the current working directory.
//
// The shaders are copied next to the executable at build time, so the baked
// build directory is the normal location. The source tree is kept as a
// fallback so the viewer also runs straight from a checkout.
inline std::string resolveShaderPath(const char* fileName)
{
    std::vector<std::string> candidates;
#ifdef FVM_SHADER_DIR
    candidates.emplace_back(std::string(FVM_SHADER_DIR) + "/" + fileName);
#endif
#ifdef FVM_EXE_DIR
    candidates.emplace_back(std::string(FVM_EXE_DIR) + "/shaders/" + fileName);
#endif
    candidates.emplace_back(std::string("shaders/") + fileName);

    for (const std::string& path : candidates)
    {
        std::ifstream probe(path, std::ios::binary);
        if (probe) return path;
    }
    return candidates.front();
}

inline int uniformLocation(osg::GLExtensions* g, unsigned int program, const char* name)
{
    return g->glGetUniformLocation(program, name);
}

// Column-major matrix product: out = a * b.
inline void multiply4(const float a[16], const float b[16], float out[16])
{
    for (int c = 0; c < 4; ++c)
    {
        for (int r = 0; r < 4; ++r)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = sum;
        }
    }
}

// Builds the view-projection that renders a single window pixel.
//
// The pixel under the cursor covers 2/W x 2/H of the NDC range. Scaling the
// clip-space x/y by (W, H) and shifting the origin onto the pixel center
// makes that one pixel cover the whole viewport, so the pick pass can render
// into a 1x1 target instead of a full-size id buffer. The z/w components are
// left untouched, so the depth values are identical to the main pass.
inline void makePickViewProj(const float viewProj[16], float ndcX, float ndcY,
                      float out[16])
{
    // Skew the projection so the NDC point under the cursor maps to the
    // centre of the 1x1 pick target. The viewer converts the cursor pixel to
    // NDC (viewer_math cursorNdc), so this stays a pure gpu-layer operation.
    const float zoom[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        -ndcX, -ndcY, 0.0f, 1.0f
    };
    multiply4(zoom, viewProj, out);
}

// True when the world-space box is entirely inside all six frustum planes
// (p-vertex test, same semantics as the tile shader). When it holds, the
// tile pass would mark every tile visible, so it is skipped entirely.
inline bool boxInFrustum(const float frustum[24], const float boxMin[3], const float boxMax[3])
{
    for (int f = 0; f < 6; ++f)
    {
        const float* plane = frustum + f * 4;
        const float px = plane[0] >= 0.0f ? boxMax[0] : boxMin[0];
        const float py = plane[1] >= 0.0f ? boxMax[1] : boxMin[1];
        const float pz = plane[2] >= 0.0f ? boxMax[2] : boxMin[2];
        if (plane[0] * px + plane[1] * py + plane[2] * pz + plane[3] < 0.0f)
            return false;
    }
    return true;
}

// OSG 3.6.5's GLExtensions does not expose glCopyBufferSubData, but the
// tile-mask staging ring needs a GPU-side snapshot copy (a glGetBufferSubData
// on the live buffer would stall on the in-flight compute dispatches). The
// core GL 3.1 entry point is resolved through WGL once per process; the
// resolution is lazy because wglGetProcAddress needs a current GL context,
// which render() guarantees. A null result simply disables the readback.
inline PFNGLCOPYBUFFERSUBDATAPROC copyBufferSubData()
{
    static PFNGLCOPYBUFFERSUBDATAPROC fn = reinterpret_cast<PFNGLCOPYBUFFERSUBDATAPROC>(
        wglGetProcAddress("glCopyBufferSubData"));
    return fn;
}

// MRT (TAA/normal) renders three color attachments: color, normal, velocity.
// A global glBlendFunc would alpha-blend the normal and velocity buffers too,
// corrupting TAA motion vectors for transparent surfaces. With indexed
// blending (GL 4.0+) blend only attachment 0 and leave 1/2 unblended.
// Non-MRT keeps the original global blend byte-for-byte.
inline void sceneBlendFunc(bool mrtIndexedBlend, GLenum src, GLenum dst)
{
    using BlendFunciProc = void (APIENTRY *)(GLuint, GLenum, GLenum);
    static auto blendFunci = reinterpret_cast<BlendFunciProc>(
        wglGetProcAddress("glBlendFunci"));
    if (mrtIndexedBlend && blendFunci)
    {
        blendFunci(0, src, dst);
        blendFunci(1, GL_ONE, GL_ZERO);
        blendFunci(2, GL_ONE, GL_ZERO);
    }
    else
    {
        ::glBlendFunc(src, dst);
    }
}


#ifndef GL_BUFFER_GPU_ADDRESS_NV
#define GL_BUFFER_GPU_ADDRESS_NV 0x8F1D
#endif
#ifndef GL_SHADER_STORAGE_BUFFER
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#endif
inline void makeBufferResidentIfSupported(bool supported, GLuint buffer, uint64_t* outAddr)
{
    if (outAddr) *outAddr = 0;
    if (!supported || !buffer) return;
    using BindBufProc = void (APIENTRY *)(GLenum, GLuint);
    using MakeResidentProc = void (APIENTRY *)(GLenum, GLenum);
    using GetAddrProc = void (APIENTRY *)(GLenum, GLenum, GLuint64*);
    static auto bindBuf = reinterpret_cast<BindBufProc>(wglGetProcAddress("glBindBuffer"));
    static auto makeResident = reinterpret_cast<MakeResidentProc>(wglGetProcAddress("glMakeBufferResidentNV"));
    static auto getAddr = reinterpret_cast<GetAddrProc>(wglGetProcAddress("glGetBufferParameterui64vNV"));
    if (bindBuf && makeResident && getAddr) {
        bindBuf(GL_SHADER_STORAGE_BUFFER, buffer);
        makeResident(GL_SHADER_STORAGE_BUFFER, GL_READ_WRITE);
        GLuint64 addr = 0;
        getAddr(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_GPU_ADDRESS_NV, &addr);
        bindBuf(GL_SHADER_STORAGE_BUFFER, 0);
        if (outAddr) *outAddr = static_cast<uint64_t>(addr);
        return;
    }
    // fallback to named
    using MakeNamedResident = void (APIENTRY *)(GLuint, GLenum);
    using GetNamedAddr = void (APIENTRY *)(GLuint, GLenum, GLuint64*);
    static auto makeNamedResident = reinterpret_cast<MakeNamedResident>(wglGetProcAddress("glMakeNamedBufferResidentNV"));
    static auto getNamedAddr = reinterpret_cast<GetNamedAddr>(wglGetProcAddress("glGetNamedBufferParameterui64vNV"));
    if (makeNamedResident && getNamedAddr) {
        makeNamedResident(buffer, GL_READ_WRITE);
        GLuint64 addr = 0;
        getNamedAddr(buffer, GL_BUFFER_GPU_ADDRESS_NV, &addr);
        if (outAddr) *outAddr = static_cast<uint64_t>(addr);
    }
}

// A buffer made resident via glMakeBufferResidentNV must be made non-resident
// before deletion; otherwise the driver can keep a stale GPU address and a
// dangling residency entry across the delete/recreate in setInstancePoolSlots
// and across Pipeline::release(). Mirror both the bind-based and DSA paths.
inline void makeBufferNonResidentIfSupported(bool supported, GLuint buffer)
{
    if (!supported || !buffer) return;
    using BindBufProc = void (APIENTRY *)(GLenum, GLuint);
    using MakeNonResidentProc = void (APIENTRY *)(GLenum);
    static auto bindBuf = reinterpret_cast<BindBufProc>(wglGetProcAddress("glBindBuffer"));
    static auto makeNonResident = reinterpret_cast<MakeNonResidentProc>(wglGetProcAddress("glMakeBufferNonResidentNV"));
    if (bindBuf && makeNonResident) {
        bindBuf(GL_SHADER_STORAGE_BUFFER, buffer);
        makeNonResident(GL_SHADER_STORAGE_BUFFER);
        bindBuf(GL_SHADER_STORAGE_BUFFER, 0);
        return;
    }
    using MakeNamedNonResident = void (APIENTRY *)(GLuint);
    static auto makeNamedNonResident = reinterpret_cast<MakeNamedNonResident>(wglGetProcAddress("glMakeNamedBufferNonResidentNV"));
    if (makeNamedNonResident) makeNamedNonResident(buffer);
}

} // namespace gpu
