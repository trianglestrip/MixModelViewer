#pragma once

#include "gl_core.h"

#include <string>

namespace gpu {

// R32UI + depth render target for instance-id picking.
//
// The target is 1x1: instead of rasterizing the whole scene into a full-size
// id buffer and reading one pixel back, the pick pass renders into a single
// texel. The projection matrix is skewed so that only the pixel under the
// cursor survives the frustum test, which turns a 1280x720 pass into a 1x1
// pass without any change to the vertex or fragment shaders.
class PickTarget
{
public:
    PickTarget() = default;
    ~PickTarget() = default;

    bool initialize(osg::GLExtensions* g, int width, int height, std::string* error);
    void bind(osg::GLExtensions* g);
    void unbind(osg::GLExtensions* g);
    uint32_t read(osg::GLExtensions* g);
    // Depth [0,1] at the pick texel (GL_DEPTH_COMPONENT24 attachment), used
    // to unproject the picked point to world space. 1.0 = background.
    float readDepth(osg::GLExtensions* g);
    void destroy(osg::GLExtensions* g);
    // Window size, used to derive the pick projection.
    int width() const { return _width; }
    int height() const { return _height; }
    // The pick projection is built from the window size; the 1x1 target
    // itself is size-independent, so a window resize only updates these.
    void setViewportSize(int width, int height) { _width = width; _height = height; }
    // Render target size (always 1x1 for the 1x1 pick).
    int fboWidth() const { return _fboWidth; }
    int fboHeight() const { return _fboHeight; }

private:
    unsigned int _fbo = 0;
    unsigned int _color = 0;
    unsigned int _depth = 0;
    int _width = 0;
    int _height = 0;
    int _fboWidth = 1;
    int _fboHeight = 1;
};
} // namespace gpu

