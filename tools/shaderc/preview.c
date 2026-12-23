/* Renders the workcell on this computer's GPU with the shaders Emuru uses, to
 * look at a change without booting. Run it through preview.sh. */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "scene.h"

static scene world;
static GLuint framebuffer;

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    char *text = calloc(1, 1 << 20);
    if (!fread(text, 1, (1 << 20) - 1, f)) exit(1);
    fclose(f);
    return text;
}

static GLuint program(const char *path) {
    GLuint v = glCreateShader(GL_VERTEX_SHADER), f = glCreateShader(GL_FRAGMENT_SHADER), p = glCreateProgram();
    const char *a = slurp("screen.vert"), *b = slurp(path);
    glShaderSource(v, 1, &a, 0);
    glShaderSource(f, 1, &b, 0);
    glCompileShader(v);
    glCompileShader(f);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[8192];
        glGetShaderInfoLog(f, sizeof(log), 0, log);
        fprintf(stderr, "%s\n%s\n", path, log);
        exit(1);
    }
    return p;
}

static GLuint image(int w, int h, GLint format) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, GL_RGBA, GL_FLOAT, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return t;
}

static void pass(GLuint p, GLuint out, int w, int h, int count, const char *const *names, const GLuint *in) {
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
    glViewport(0, 0, w, h);
    glUseProgram(p);
    glUniform4fv(glGetUniformLocation(p, "u"), SCENE_CONSTANTS, world.u[0]);
    for (int i = 0; i < count; ++i) {
        glActiveTexture(GL_TEXTURE0 + (GLenum)i);
        glBindTexture(GL_TEXTURE_2D, in[i]);
        glUniform1i(glGetUniformLocation(p, names[i]), i);
    }
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
    if (argc < 7) { fprintf(stderr, "preview OUT.ppm WIDTH HEIGHT FRAMES MOVING-FRAMES TRACED-FRACTION [YAW PITCH DISTANCE]\n"); return 2; }
    int W = atoi(argv[2]), H = atoi(argv[3]), frames = atoi(argv[4]), still = atoi(argv[5]);
    int w = (int)(W * atof(argv[6])), h = (int)(H * atof(argv[6]));
    EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, 0);
    eglInitialize(d, 0, 0);
    eglBindAPI(EGL_OPENGL_API);
    EGLint attributes[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5,
                            EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
    EGLContext c = eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
    if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) { fprintf(stderr, "no context\n"); return 1; }
    fprintf(stderr, "%s\n", glGetString(GL_RENDERER));
    GLuint array, buffer;
    static const float triangle[] = { -1, -1, 3, -1, -1, 3 };
    glGenVertexArrays(1, &array);
    glBindVertexArray(array);
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(triangle), triangle, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, 0);
    glEnableVertexAttribArray(0);
    glGenFramebuffers(1, &framebuffer);
    GLuint p[5] = { program("surface.frag"), program("path.frag"), program("reuse.frag"), program("filter.frag"), program("show.frag") };
    GLuint surface[2], history[2], soft[2], path = image(w, h, GL_RGBA16F), out = image(W, H, GL_RGBA8);
    for (int i = 0; i < 2; ++i) {
        surface[i] = image(w, h, GL_RGBA32F);
        history[i] = image(w, h, GL_RGBA16F);
        soft[i] = image(w, h, GL_RGBA16F);
    }
    arm_state arm = { .gripped = -1 };
    static const double at[ARM_BLOCKS][2] = { { 0.50, -0.26 }, { 0.58, 0.05 }, { 0.42, 0.30 } };
    for (int i = 0; i < ARM_BLOCKS; ++i) {
        arm.block[i][0] = at[i][0];
        arm.block[i][1] = at[i][1];
        arm.block[i][2] = ARM_BLOCK / 2;
        arm.block[i][3] = atan2(at[i][1], at[i][0]);
    }
    scene_camera camera = { -0.62, 0.42, 1.85, { 0.24, 0.02, 0.27 } };
    if (argc > 9) { camera.yaw = atof(argv[7]); camera.pitch = atof(argv[8]); camera.distance = atof(argv[9]); }
    double started = 0;
    for (int k = 0; k < frames; ++k) {
        if (k == 5) { glFinish(); started = now_ms(); }
        double s = k >= still ? still : k;
        arm_solve(0.46 + 0.06 * sin(s * 0.021), 0.42 * sin(s * 0.013), 0.17 + 0.13 * cos(s * 0.02), arm.position);
        arm.position[ARM_GRIP] = 0.5 + 0.5 * cos(s * 0.05);
        int moved = scene_pose(&world, &arm);
        moved |= scene_look(&world, &camera, 0.62, (double)W / H);
        scene_put(world.u[SCENE_ENVELOPE], -0.6, 0.6, 1, 0.85);
        scene_put(world.u[SCENE_SIZES], w, h, W, H);
        scene_put(world.u[SCENE_MODE], moved ? 14 : 2000, moved, 1, 0);
        int n = k & 1;
        pass(p[0], surface[n], w, h, 0, 0, 0);
        pass(p[1], path, w, h, 1, (const char *[]){ "surface" }, (GLuint[]){ surface[n] });
        pass(p[2], history[n], w, h, 4, (const char *[]){ "path", "surface", "history", "surface_before" },
             (GLuint[]){ path, surface[n], history[!n], surface[!n] });
        GLuint light = history[n];
        static const char *const inputs[] = { "light", "surface" };
        for (int i = 0; i < 4; ++i) {
            world.u[SCENE_MODE][2] = (float)(1 << i);
            pass(p[3], soft[i & 1], w, h, 2, inputs, (GLuint[]){ light, surface[n] });
            light = soft[i & 1];
        }
        pass(p[4], out, W, H, 2, inputs, (GLuint[]){ light, surface[n] });
    }
    glFinish();
    fprintf(stderr, "%.2f ms a frame\n", (now_ms() - started) / (frames - 5));
    unsigned char *pixels = malloc((size_t)W * (size_t)H * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, W, H, GL_RGB, GL_UNSIGNED_BYTE, pixels);
    FILE *f = fopen(argv[1], "wb");
    if (!f) { perror(argv[1]); return 1; }
    fprintf(f, "P6 %d %d 255\n", W, H);
    fwrite(pixels, 3, (size_t)W * (size_t)H, f);
    fclose(f);
    return 0;
}
