#include "gl_core.h"

#include <vector>

namespace gpu {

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
