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

} // namespace gpu
