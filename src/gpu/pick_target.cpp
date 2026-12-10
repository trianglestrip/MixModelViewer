#include "pick_target.h"

#include <string>

namespace gpu {

// ---------------------------------------------------------------------------
// PickTarget
// ---------------------------------------------------------------------------

bool PickTarget::initialize(osg::GLExtensions* g, int width, int height, std::string* error)
{
    // The window size drives the pick projection; the render target itself
    // is a single texel.
    _width = width;
    _height = height;
    _fboWidth = 1;
    _fboHeight = 1;

    g->glGenFramebuffers(1, &_fbo);
    g->glBindFramebuffer(GL_FRAMEBUFFER, _fbo);

    ::glGenTextures(1, &_color);
    ::glBindTexture(GL_TEXTURE_2D, _color);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, 1, 1, 0,
                   GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                              GL_TEXTURE_2D, _color, 0);

    g->glGenRenderbuffers(1, &_depth);
    g->glBindRenderbuffer(GL_RENDERBUFFER, _depth);
    g->glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 1, 1);
    g->glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                 GL_RENDERBUFFER, _depth);

    const GLenum status = g->glCheckFramebufferStatus(GL_FRAMEBUFFER);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        if (error) *error = "pick FBO incomplete: " + std::to_string(status);
        return false;
    }
    if (error) error->clear();
    return true;
}

void PickTarget::bind(osg::GLExtensions* g)
{
    g->glBindFramebuffer(GL_FRAMEBUFFER, _fbo);
    const GLenum buffers[1] = {GL_COLOR_ATTACHMENT0};
    g->glDrawBuffers(1, buffers);
}

void PickTarget::unbind(osg::GLExtensions* g)
{
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

uint32_t PickTarget::read(osg::GLExtensions* g)
{
    g->glBindFramebuffer(GL_FRAMEBUFFER, _fbo);
    uint32_t value = 0;
    ::glReadPixels(0, 0, 1, 1, GL_RED_INTEGER, GL_UNSIGNED_INT, &value);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return value;
}

float PickTarget::readDepth(osg::GLExtensions* g)
{
    g->glBindFramebuffer(GL_FRAMEBUFFER, _fbo);
    float depth = 1.0f;
    ::glReadPixels(0, 0, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return depth;
}

void PickTarget::destroy(osg::GLExtensions* g)
{
    if (_fbo) g->glDeleteFramebuffers(1, &_fbo);
    if (_color) ::glDeleteTextures(1, &_color);
    if (_depth) g->glDeleteRenderbuffers(1, &_depth);
    _fbo = _color = _depth = 0;
}
} // namespace gpu

