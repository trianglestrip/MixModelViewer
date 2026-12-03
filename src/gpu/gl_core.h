// Thin helpers around OSG's GLExtensions, which exposes all GL 4.6 entry points.
#pragma once

#include <osg/GLExtensions>
#include <osg/RenderInfo>

// OSG 3.6 vcpkg build does not enable OSG_GL3_AVAILABLE, so GLExtensions.h
// declares GL 4.x function pointers without the corresponding GL constants.
// glcorearb.h supplies the core 4.6 constants and types.
#include <GL/glcorearb.h>

#include <string>

namespace gpu {

inline osg::GLExtensions* gl(osg::RenderInfo& ri)
{
    return osg::GLExtensions::Get(ri.getState()->getContextID(), true);
}

bool compileShader(osg::GLExtensions* g, unsigned int type,
                   const char* source, unsigned int* out, std::string* error);
bool linkProgram(osg::GLExtensions* g, unsigned int vertex, unsigned int fragment,
                 unsigned int* out, std::string* error);
bool linkComputeProgram(osg::GLExtensions* g, unsigned int compute,
                        unsigned int* out, std::string* error);

// VRAM probe result. `available` is false on drivers that expose no
// dedicated-memory reporting (e.g. Intel iGPU on Windows); in that case the
// exact GL buffer byte counts are the only reliable memory metric.
struct GpuMemoryInfo
{
    bool available = false;
    std::string backend;
    double dedicatedMb = -1.0; // NVX only
    double freeMb = -1.0;      // NVX: dedicated free, ATI: VBO pool free
    double usedMb = -1.0;      // NVX only (dedicated - free)
};

// Queries GL_NVX_gpu_memory_info first, then GL_ATI_meminfo. Never fails:
// an unsupported driver simply returns available == false.
GpuMemoryInfo probeGpuMemory(osg::GLExtensions* g);

} // namespace gpu
