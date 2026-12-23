/* Links one GLSL program on whatever driver EGL gives us and draws with it,
 * so that the driver really translates it. See shaderc.py. */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <stdlib.h>

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    char *text = calloc(1, 1 << 20);
    if (fread(text, 1, (1 << 20) - 1, f) == 0) exit(1);
    fclose(f);
    return text;
}

/* One stage per program: linked together, the driver would move work from one
 * to the other, and the stages could no longer be mixed. */
static GLuint stage(GLenum kind, const char *path) {
    const char *text = slurp(path);
    GLuint p = glCreateShaderProgramv(kind, 1, &text);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[8192]; glGetProgramInfoLog(p, sizeof(log), 0, log); fprintf(stderr, "%s:\n%s", path, log); exit(1); }
    return p;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, 0);
    if (!eglInitialize(d, 0, 0)) { fprintf(stderr, "no EGL\n"); return 1; }
    eglBindAPI(EGL_OPENGL_API);
    EGLint attributes[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 1,
                            EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
    EGLContext c = eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
    if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) { fprintf(stderr, "no context\n"); return 1; }
    fprintf(stderr, "renderer: %s\n", glGetString(GL_RENDERER));
    GLuint pipeline, vertex = stage(GL_VERTEX_SHADER, argv[1]), p = stage(GL_FRAGMENT_SHADER, argv[2]);
    glGenProgramPipelines(1, &pipeline);
    glUseProgramStages(pipeline, GL_VERTEX_SHADER_BIT, vertex);
    glUseProgramStages(pipeline, GL_FRAGMENT_SHADER_BIT, p);
    GLuint t, f, v;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 8, 8, 0, GL_RGBA, GL_FLOAT, 0);
    glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
    glGenVertexArrays(1, &v);
    glBindVertexArray(v);
    glBindProgramPipeline(pipeline);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
    /* Locations tell the application where each uniform landed. */
    GLint count;
    glGetProgramiv(p, GL_ACTIVE_UNIFORMS, &count);
    for (GLint i = 0; i < count; ++i) {
        char name[128]; GLint size; GLenum type;
        glGetActiveUniform(p, (GLuint)i, sizeof(name), 0, &size, &type, name);
        fprintf(stderr, "uniform %s size=%d type=%#x\n", name, size, type);
    }
    return glGetError() != 0;
}
