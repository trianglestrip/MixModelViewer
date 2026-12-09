// Minimal probe: create an OSG viewer with an OpenGL 4.6 core profile context
// and print the actual GL version / renderer strings.

#include <windows.h>

#include <GL/glcorearb.h>

#include <osg/GraphicsContext>
#include <osgGA/TrackballManipulator>
#include <osgViewer/Viewer>
#include <osg/Geode>
#include <osg/Geometry>
#include <osg/StateAttribute>

#include <cstdio>
#include <string>

namespace {

osg::ref_ptr<osg::Node> createTriangle()
{
    osg::ref_ptr<osg::Geometry> geom = new osg::Geometry;
    osg::ref_ptr<osg::Vec3Array> verts = new osg::Vec3Array;
    verts->push_back(osg::Vec3(-0.6f, 0.0f, 0.0f));
    verts->push_back(osg::Vec3(0.6f, 0.0f, 0.0f));
    verts->push_back(osg::Vec3(0.0f, 0.6f, 0.0f));
    geom->setVertexArray(verts);

    osg::ref_ptr<osg::Vec4Array> colors = new osg::Vec4Array;
    colors->push_back(osg::Vec4(0.9f, 0.3f, 0.2f, 1.0f));
    geom->setColorArray(colors, osg::Array::BIND_OVERALL);

    geom->addPrimitiveSet(new osg::DrawArrays(osg::PrimitiveSet::TRIANGLES, 0, 3));

    osg::ref_ptr<osg::Geode> geode = new osg::Geode;
    geode->addDrawable(geom);
    return geode;
}

} // namespace

int main(int argc, char** argv)
{
    osg::ref_ptr<osg::GraphicsContext::Traits> traits = new osg::GraphicsContext::Traits;
    traits->x = 100;
    traits->y = 100;
    traits->width = 800;
    traits->height = 600;
    traits->windowDecoration = true;
    traits->doubleBuffer = true;
    traits->vsync = false;
    traits->glContextVersion = "4.6";
    traits->glContextFlags = 0x02;        // WGL_CONTEXT_FORWARD_COMPATIBLE_BIT_ARB
    traits->glContextProfileMask = 0x01;  // WGL_CONTEXT_CORE_PROFILE_BIT_ARB

    osg::ref_ptr<osg::GraphicsContext> gc =
        osg::GraphicsContext::createGraphicsContext(traits.get());
    if (!gc.valid())
    {
        std::fprintf(stderr, "[gl_probe] failed to create graphics context\n");
        return 1;
    }

    gc->realize();
    gc->makeCurrent();
    const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    if (!version)
    {
        std::fprintf(stderr, "[gl_probe] no GL context\n");
        return 2;
    }

    std::printf("[gl_probe] VENDOR   : %s\n", reinterpret_cast<const char*>(glGetString(GL_VENDOR)));
    std::printf("[gl_probe] RENDERER : %s\n", reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    std::printf("[gl_probe] VERSION  : %s\n", reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    std::printf("[gl_probe] GLSL     : %s\n", reinterpret_cast<const char*>(glGetString(GL_SHADING_LANGUAGE_VERSION)));

    // Extension audit: the renderer's next architectural step (mesh shaders)
    // depends on which of these the driver actually exposes in an OpenGL
    // context, so print the ones that matter instead of guessing.
    {
        using GetStringiProc = const unsigned char* (APIENTRY*)(unsigned int, unsigned int);
        auto getStringi = reinterpret_cast<GetStringiProc>(wglGetProcAddress("glGetStringi"));
        GLint count = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &count);
        static const char* const wanted[] = {
            "GL_EXT_mesh_shader", "GL_NV_mesh_shader",
            "GL_ARB_shader_draw_parameters", "GL_ARB_bindless_texture",
            "GL_NV_shader_buffer_load", "GL_ARB_gpu_shader_int64",
            "GL_EXT_mesh_shader_vulkan", "GL_NV_compute_shader_derivatives",
        };
        if (getStringi && count > 0)
        {
            for (const char* name : wanted)
            {
                bool found = false;
                for (GLint i = 0; i < count; ++i)
                {
                    const char* ext = reinterpret_cast<const char*>(getStringi(GL_EXTENSIONS, i));
                    if (ext && std::string(ext) == name) { found = true; break; }
                }
                std::printf("[gl_probe] EXT %-32s %s\n", name, found ? "yes" : "no");
            }
            std::printf("[gl_probe] EXT total count: %d\n", count);
        }
        else
        {
            std::printf("[gl_probe] EXT enumeration unavailable\n");
        }
    }


    osgViewer::Viewer viewer;
    viewer.setCameraManipulator(new osgGA::TrackballManipulator);
    viewer.setSceneData(createTriangle());

    osg::Camera* camera = viewer.getCamera();
    camera->setGraphicsContext(gc.get());
    camera->setViewport(new osg::Viewport(0, 0, traits->width, traits->height));

    viewer.setRunFrameScheme(osgViewer::Viewer::ON_DEMAND);
    std::printf("[gl_probe] entering render loop (press Ctrl+C or close window to exit)\n");

    // Render just enough frames to verify that drawing works.
    for (int i = 0; i < 120 && !viewer.done(); ++i)
    {
        viewer.frame();
    }
    std::printf("[gl_probe] OK: rendered 120 frames\n");
    return 0;
}
