#include "gl_core.h"

#include <fstream>
#include <iterator>
#include <vector>

#include <string>

namespace gpu {

// Memory-info extension constants. Both are vendor extensions and are absent
// from glcorearb.h as well as OSG's GLExtensions.h, so define them here.
#ifndef GL_GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX
#define GL_GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX 0x9048
#endif
#ifndef GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX
#define GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX 0x9049
#endif
#ifndef GL_VBO_FREE_MEMORY_ATI
#define GL_VBO_FREE_MEMORY_ATI 0x87FB
#endif

bool loadFile(const std::string& path, std::string* out)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        if (out) *out = "cannot open file: " + path;
        return false;
    }
    out->assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return true;
}

std::string resolveShaderPath(const char* fileName)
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

bool loadShaderSource(const char* fileName, std::string* out, std::string* error)
{
    const std::string path = resolveShaderPath(fileName);
    if (!loadFile(path, out))
    {
        if (error) *error = "cannot open shader: " + path;
        return false;
    }
    return true;
}

GpuMemoryInfo probeGpuMemory(osg::GLExtensions* g)
{
    GpuMemoryInfo info;
    const char* extensions = reinterpret_cast<const char*>(::glGetString(GL_EXTENSIONS));
    const std::string ext = extensions ? extensions : "";

    if (ext.find("GL_NVX_gpu_memory_info") != std::string::npos)
    {
        GLint dedicatedKb = 0, availKb = 0;
        ::glGetIntegerv(GL_GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX, &dedicatedKb);
        ::glGetIntegerv(GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX, &availKb);
        info.available = true;
        info.backend = "GL_NVX_gpu_memory_info";
        info.dedicatedMb = dedicatedKb / 1024.0;
        info.freeMb = availKb / 1024.0;
        info.usedMb = info.dedicatedMb - info.freeMb;
        if (info.usedMb < 0.0) info.usedMb = 0.0;
    }
    else if (ext.find("GL_ATI_meminfo") != std::string::npos)
    {
        // params[0] = total free KB in the VBO pool, params[1] = largest
        // single free block. No dedicated total is reported, so only the
        // free value is meaningful for before/after deltas.
        GLint vboFree[4] = {0, 0, 0, 0};
        ::glGetIntegerv(GL_VBO_FREE_MEMORY_ATI, vboFree);
        info.available = true;
        info.backend = "GL_ATI_meminfo";
        info.freeMb = vboFree[0] / 1024.0;
    }
    // else: leave available == false (shared-memory iGPU / unsupported).
    return info;
}

bool compileShader(osg::GLExtensions* g, unsigned int type,
                   const char* source, unsigned int* out, std::string* error)
{
    const unsigned int shader = g->glCreateShader(type);
    g->glShaderSource(shader, 1, &source, nullptr);
    g->glCompileShader(shader);

    int status = 0;
    g->glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
    if (!status)
    {
        int length = 0;
        g->glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);
        std::vector<char> log(static_cast<size_t>(length > 0 ? length : 1));
        g->glGetShaderInfoLog(shader, length, nullptr, log.data());
        if (error) *error = std::string(log.data());
        g->glDeleteShader(shader);
        return false;
    }
    *out = shader;
    return true;
}

bool linkProgram(osg::GLExtensions* g, unsigned int vertex, unsigned int fragment,
                 unsigned int* out, std::string* error)
{
    const unsigned int program = g->glCreateProgram();
    g->glAttachShader(program, vertex);
    g->glAttachShader(program, fragment);
    g->glLinkProgram(program);

    int status = 0;
    g->glGetProgramiv(program, GL_LINK_STATUS, &status);
    if (!status)
    {
        int length = 0;
        g->glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
        std::vector<char> log(static_cast<size_t>(length > 0 ? length : 1), 0);
        g->glGetProgramInfoLog(program, length, nullptr, log.data());
        log[log.size() - 1] = 0;
        if (error) *error = std::string("link failed: ") + (length > 1 ? log.data() : "(empty log)");
        g->glDeleteProgram(program);
        return false;
    }
    *out = program;
    return true;
}

bool linkComputeProgram(osg::GLExtensions* g, unsigned int compute,
                        unsigned int* out, std::string* error)
{
    const unsigned int program = g->glCreateProgram();
    g->glAttachShader(program, compute);
    g->glLinkProgram(program);

    int status = 0;
    g->glGetProgramiv(program, GL_LINK_STATUS, &status);
    if (!status)
    {
        int length = 0;
        g->glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
        std::vector<char> log(static_cast<size_t>(length > 0 ? length : 1), 0);
        g->glGetProgramInfoLog(program, length, nullptr, log.data());
        log[log.size() - 1] = 0;
        if (error) *error = std::string("compute link failed: ") + (length > 1 ? log.data() : "(empty log)");
        g->glDeleteProgram(program);
        return false;
    }
    *out = program;
    return true;
}

} // namespace gpu
