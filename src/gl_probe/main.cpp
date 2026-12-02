// Minimal probe: create an OSG viewer with an OpenGL 4.6 core profile context
// and print the actual GL version / renderer strings.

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
