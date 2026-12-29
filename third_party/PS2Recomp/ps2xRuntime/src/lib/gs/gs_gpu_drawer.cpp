#include "gs_gpu_drawer.h"
#include "gs_gpu_pipeline.h"
#include "gs_gpu_sprite_layers.h"
#include "gs_prim_groups.h"
#include "gs_gpu_texture_cache.h"
#include "gs_gpu_page_copy.h"
#include "gs_gpu_timer.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <map>
#include <vector>
#include <algorithm>
#include <mutex>

namespace
{
    // PS2X_GPU_STATS=1: per-2s counters of the GPU rasterizer.
    struct GpuStats
    {
        uint64_t rejected = 0, submits = 0, hazardKicks = 0, fullKicks = 0, draws = 0, downloads = 0, downloadPages = 0, uploadPages = 0, states = 0;
        double submitMs = 0, drawMs = 0, downloadMs = 0, uploadMs = 0;
        std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    } g_stats;
    const bool g_statsOn = std::getenv("PS2X_GPU_STATS") != nullptr;
    double msSince(std::chrono::steady_clock::time_point t)
    {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    }
    void maybePrintStats()
    {
        if (!g_statsOn)
            return;
        const double el = msSince(g_stats.last);
        if (el < 2000.0)
            return;
        const double k = 1000.0 / el;
        std::fprintf(stderr, "[gpustats] /s rejected=%.0f submits=%.0f states=%.0f draws=%.0f hazardKicks=%.0f fullKicks=%.0f downloads=%.0f dlPages=%.0f ulPages=%.0f | ms/s submit=%.1f draw=%.1f download=%.1f upload=%.1f\n",
                     g_stats.rejected * k, g_stats.submits * k, g_stats.states * k, g_stats.draws * k, g_stats.hazardKicks * k, g_stats.fullKicks * k, g_stats.downloads * k,
                     g_stats.downloadPages * k, g_stats.uploadPages * k, g_stats.submitMs * k, g_stats.drawMs * k, g_stats.downloadMs * k, g_stats.uploadMs * k);
        g_stats = GpuStats{};
    }
}

// GLFW comes with raylib; only these entry points are needed, so they are declared here instead of
// pulling raylib's GLFW headers into the runtime.
extern "C"
{
    typedef struct GLFWwindow GLFWwindow;
    void glfwDefaultWindowHints(void);
    void glfwWindowHint(int hint, int value);
    GLFWwindow *glfwCreateWindow(int width, int height, const char *title, void *monitor, GLFWwindow *share);
    void glfwDestroyWindow(GLFWwindow *window);
    void glfwMakeContextCurrent(GLFWwindow *window);
    GLFWwindow *glfwGetCurrentContext(void);
    void *glfwGetProcAddress(const char *name);
}

namespace
{
    constexpr int GLFW_VISIBLE = 0x00020004;
    constexpr int GLFW_FOCUSED = 0x00020001;
    constexpr int GLFW_CLIENT_API = 0x00022001;
    constexpr int GLFW_CONTEXT_VERSION_MAJOR = 0x00022002;
    constexpr int GLFW_CONTEXT_VERSION_MINOR = 0x00022003;
    constexpr int GLFW_OPENGL_FORWARD_COMPAT = 0x00022006;
    constexpr int GLFW_OPENGL_PROFILE = 0x00022008;
    constexpr int GLFW_OPENGL_API = 0x00030001;
    constexpr int GLFW_OPENGL_CORE_PROFILE = 0x00032001;

    using GLenum = unsigned int;
    using GLuint = unsigned int;
    using GLint = int;
    using GLsizei = int;
    using GLboolean = unsigned char;
    using GLbitfield = unsigned int;
    using GLchar = char;
    using GLintptr = ptrdiff_t;
    using GLsizeiptr = ptrdiff_t;

    constexpr GLenum GL_ARRAY_BUFFER = 0x8892;
    constexpr GLenum GL_SHADER_STORAGE_BUFFER = 0x90D2;
    constexpr GLenum GL_STREAM_DRAW = 0x88E0;
    constexpr GLenum GL_DYNAMIC_DRAW = 0x88E8;
    constexpr GLenum GL_FLOAT = 0x1406;
    constexpr GLenum GL_UNSIGNED_INT = 0x1405;
    constexpr GLenum GL_VERTEX_SHADER = 0x8B31;
    constexpr GLenum GL_FRAGMENT_SHADER = 0x8B30;
    constexpr GLenum GL_COMPILE_STATUS = 0x8B81;
    constexpr GLenum GL_LINK_STATUS = 0x8B82;
    constexpr GLenum GL_FRAMEBUFFER = 0x8D40;
    constexpr GLenum GL_FRAMEBUFFER_DEFAULT_WIDTH = 0x9310;
    constexpr GLenum GL_FRAMEBUFFER_DEFAULT_HEIGHT = 0x9311;
    constexpr GLenum GL_FRAMEBUFFER_COMPLETE = 0x8CD5;
    constexpr GLenum GL_TRIANGLES = 0x0004;
    constexpr GLenum GL_DEPTH_TEST = 0x0B71;
    constexpr GLenum GL_BLEND = 0x0BE2;
    constexpr GLenum GL_CULL_FACE = 0x0B44;
    constexpr GLenum GL_DITHER = 0x0BD0;
    constexpr GLenum GL_MULTISAMPLE = 0x809D;
    constexpr GLenum GL_RENDERER = 0x1F01;
    constexpr GLenum GL_VERSION = 0x1F02;
    constexpr GLenum GL_NUM_EXTENSIONS = 0x821D;
    constexpr GLenum GL_EXTENSIONS = 0x1F03;
    constexpr GLbitfield GL_SHADER_STORAGE_BARRIER_BIT = 0x00002000;
    constexpr GLbitfield GL_BUFFER_UPDATE_BARRIER_BIT = 0x00000200;
    constexpr GLenum GL_COMPUTE_SHADER = 0x91B9;
    constexpr GLenum GL_COPY_READ_BUFFER = 0x8F36;
    constexpr GLenum GL_COPY_WRITE_BUFFER = 0x8F37;
    constexpr GLenum GL_STREAM_READ = 0x88E1;
    constexpr GLenum GL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117;
    constexpr GLenum GL_ALREADY_SIGNALED = 0x911A;
    constexpr GLenum GL_CONDITION_SATISFIED = 0x911C;
    constexpr GLbitfield GL_SYNC_FLUSH_COMMANDS_BIT = 0x00000001;
    constexpr GLenum GL_CLIP_DISTANCE0 = 0x3000;
    constexpr GLenum GL_TEXTURE_2D = 0x0DE1;
    constexpr GLenum GL_RGBA8 = 0x8058;
    constexpr GLenum GL_RGBA = 0x1908;
    constexpr GLenum GL_RGB = 0x1907;
    constexpr GLenum GL_UNSIGNED_BYTE = 0x1401;
    constexpr GLenum GL_TEXTURE_MIN_FILTER = 0x2801;
    constexpr GLenum GL_TEXTURE_MAG_FILTER = 0x2800;
    constexpr GLenum GL_TEXTURE_WRAP_S = 0x2802;
    constexpr GLenum GL_TEXTURE_WRAP_T = 0x2803;
    constexpr GLint GL_LINEAR = 0x2601;
    constexpr GLint GL_CLAMP_TO_EDGE = 0x812F;
    constexpr GLenum GL_WRITE_ONLY = 0x88B9;
    constexpr GLenum GL_PACK_ALIGNMENT = 0x0D05;
    constexpr GLbitfield GL_TEXTURE_FETCH_BARRIER_BIT = 0x00000008;
    constexpr GLbitfield GL_SHADER_IMAGE_ACCESS_BARRIER_BIT = 0x00000020;
    constexpr GLbitfield GL_TEXTURE_UPDATE_BARRIER_BIT = 0x00000100;
    constexpr uint64_t GL_TIMEOUT_IGNORED = 0xFFFFFFFFFFFFFFFFull;
    constexpr uint32_t kPlaneBytes = 512u * 8192u;
    // The slot composed from, the newest published one and one per capture in flight.
    constexpr int kCaptureSlots = 2 + GpuDrawer::kCapturesInFlight;

    constexpr uint32_t kViewportSize = 2048u;
    // Vertices per draw call before it is issued anyway, so the GPU starts early.
    constexpr size_t kMaxBatchVertices = 3u * 65536u;
}

#if defined(_WIN32) && !defined(_WIN64)
#define GSGL_API __stdcall
#else
#define GSGL_API
#endif

struct GpuDrawer::Gl
{
#define GSGL_FUNCS(X)                                                                                      \
    X(GLenum, glGetError, (void))                                                                          \
    X(const unsigned char *, glGetString, (GLenum))                                                        \
    X(const unsigned char *, glGetStringi, (GLenum, GLuint))                                               \
    X(void, glGetIntegerv, (GLenum, GLint *))                                                              \
    X(void, glGenBuffers, (GLsizei, GLuint *))                                                             \
    X(void, glBindBuffer, (GLenum, GLuint))                                                                \
    X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))                                      \
    X(void, glClearBufferData, (GLenum, GLenum, GLenum, GLenum, const void *))                             \
    X(void, glBufferStorage, (GLenum, GLsizeiptr, const void *, GLbitfield))                               \
    X(void, glBufferSubData, (GLenum, GLintptr, GLsizeiptr, const void *))                                 \
    X(void, glGetBufferSubData, (GLenum, GLintptr, GLsizeiptr, void *))                                    \
    X(void, glBindBufferBase, (GLenum, GLuint, GLuint))                                                    \
    X(void, glGenVertexArrays, (GLsizei, GLuint *))                                                        \
    X(void, glBindVertexArray, (GLuint))                                                                   \
    X(void, glEnableVertexAttribArray, (GLuint))                                                           \
    X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))              \
    X(void, glVertexAttribIPointer, (GLuint, GLint, GLenum, GLsizei, const void *))                        \
    X(GLuint, glCreateShader, (GLenum))                                                                    \
    X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))                       \
    X(void, glCompileShader, (GLuint))                                                                     \
    X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                                      \
    X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                                    \
    X(void, glDeleteShader, (GLuint))                                                                      \
    X(GLuint, glCreateProgram, (void))                                                                     \
    X(void, glAttachShader, (GLuint, GLuint))                                                              \
    X(void, glLinkProgram, (GLuint))                                                                       \
    X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                                     \
    X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                                   \
    X(void, glUseProgram, (GLuint))                                                                        \
    X(void, glGenFramebuffers, (GLsizei, GLuint *))                                                        \
    X(void, glBindFramebuffer, (GLenum, GLuint))                                                           \
    X(void, glFramebufferParameteri, (GLenum, GLenum, GLint))                                              \
    X(GLenum, glCheckFramebufferStatus, (GLenum))                                                          \
    X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                                  \
    X(void, glDisable, (GLenum))                                                                           \
    X(void, glDrawArrays, (GLenum, GLint, GLsizei))                                                        \
    X(void, glMemoryBarrier, (GLbitfield))                                                                 \
    X(void, glFlush, (void))                                                                               \
    X(void, glDispatchCompute, (GLuint, GLuint, GLuint))                                                   \
    X(GLint, glGetUniformLocation, (GLuint, const GLchar *))                                               \
    X(void, glUniform4ui, (GLint, GLuint, GLuint, GLuint, GLuint))                                         \
    X(void, glUniform2ui, (GLint, GLuint, GLuint))                                                         \
    X(void, glUniform1ui, (GLint, GLuint))                                                         \
    X(void, glCopyBufferSubData, (GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr))                         \
    X(void *, glFenceSync, (GLenum, GLbitfield))                                                           \
    X(GLenum, glClientWaitSync, (void *, GLbitfield, uint64_t))                                            \
    X(void, glDeleteSync, (void *))                                                                        \
    X(void, glWaitSync, (void *, GLbitfield, uint64_t))                                                    \
    X(void, glDrawArraysInstanced, (GLenum, GLint, GLsizei, GLsizei))                                      \
    X(void, glScissorArrayv, (GLuint, GLsizei, const GLint *)) \
    X(void, glEnable, (GLenum))                                                                            \
    X(void, glUniform1i, (GLint, GLint))                                                                   \
    X(void, glUniform2f, (GLint, float, float))                                                            \
    X(void, glUniform4i, (GLint, GLint, GLint, GLint, GLint))                                              \
    X(void, glGenTextures, (GLsizei, GLuint *))                                                            \
    X(void, glDeleteTextures, (GLsizei, const GLuint *))                                                   \
    X(void, glBindTexture, (GLenum, GLuint))                                                               \
    X(void, glTexStorage2D, (GLenum, GLsizei, GLenum, GLsizei, GLsizei))                                   \
    X(void, glTexParameteri, (GLenum, GLenum, GLint))                                                      \
    X(void, glBindImageTexture, (GLuint, GLuint, GLint, GLboolean, GLint, GLenum, GLenum))                 \
    X(void, glPixelStorei, (GLenum, GLint))                                                                \
    X(void, glGetTexImage, (GLenum, GLint, GLenum, GLenum, void *))

#define GSGL_DECLARE(ret, name, args) ret(GSGL_API *name) args = nullptr;
    GSGL_FUNCS(GSGL_DECLARE)
#undef GSGL_DECLARE

    GLFWwindow *window = nullptr;
    GLuint program = 0;
    // Merged runs of stacked sprites (gs_gpu_sprite_layers.h); 0 = every sprite is drawn on its own.
    GLuint layerProgram = 0;
    GLint layerGrid = -1, layerCols = -1, layerHalf = -1;
    std::vector<gsgpu::DrawRange> ranges;
    gsgpu::TextureCache textures;
    std::vector<gsgpu::TextureCache::Job> decodeJobs;
    std::vector<uint32_t> gpuPalettes;
    GLuint decodeProgram = 0; // 0 = textures are always read from GS memory
    GLint decodeJob = -1;
    GLuint copyProgram = 0;
    GLint copySrc = -1, copyDst = -1, copyPos = -1, copySize = -1;
    GLuint captureBuffer[GpuDrawer::kCapturesInFlight] = {};
    GLuint uploadProgram = 0;
    GLint upDst = -1, upPos = -1, upCount = -1;
    GLuint uploadBuffer = 0;
    size_t uploadCapacity = 0;
    GLuint vao = 0;
    GLuint fbo = 0;
    GLuint vramBuffer = 0;
    GLint uGrid = -1, uCols = -1, uHalf = -1, uEarlyDepth = -1;
    GLuint clutLoadProgram = 0, clutExpandProgram = 0;
    GLint clutLoadC = -1, clutLoadT = -1;
    GLuint pageCopyProgram = 0, pageListBuffer = 0;
    size_t pageListCapacity = 0;
    GLuint rawClutBuffer = 0, clutJobBuffer = 0;
    size_t clutJobCapacity = 0;

    GLuint BuildCompute(const char *source)
    {
        const GLuint cs = Compile(GL_COMPUTE_SHADER, source);
        if (!cs)
            return 0;
        const GLuint prog = glCreateProgram();
        glAttachShader(prog, cs);
        glLinkProgram(prog);
        glDeleteShader(cs);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        return ok ? prog : 0u;
    }
    GLuint stateBuffer = 0;
    GLuint clutBuffer = 0;
    GLuint vertexBuffer = 0;
    size_t stateCapacity = 0;
    size_t clutCapacity = 0;
    size_t vertexCapacity = 0;

    bool Load()
    {
        bool ok = true;
#define GSGL_LOAD(ret, name, args)                                                     \
    name = reinterpret_cast<ret(GSGL_API *) args>(glfwGetProcAddress(#name));          \
    if (!name)                                                                         \
    {                                                                                  \
        std::fprintf(stderr, "[gs:gpu] missing GL entry point %s\n", #name);           \
        ok = false;                                                                    \
    }
        GSGL_FUNCS(GSGL_LOAD)
#undef GSGL_LOAD
        return ok;
    }

    GLuint Compile(GLenum type, const char *source)
    {
        const GLuint shader = glCreateShader(type);
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        GLint status = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
        if (!status)
        {
            std::vector<char> log(16384, 0);
            glGetShaderInfoLog(shader, static_cast<GLsizei>(log.size() - 1), nullptr, log.data());
            std::fprintf(stderr, "[gs:gpu] %s shader failed to compile:\n%s\n",
                         type == GL_VERTEX_SHADER ? "vertex" : type == GL_COMPUTE_SHADER ? "compute" : "fragment", log.data());
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    }

    // Grows a buffer to hold `bytes`, orphaning the old storage, and uploads `data`.
    void Stream(GLenum target, GLuint buffer, size_t &capacity, const void *data, size_t bytes)
    {
        glBindBuffer(target, buffer);
        if (bytes > capacity)
        {
            capacity = bytes + bytes / 2u;
            glBufferData(target, static_cast<GLsizeiptr>(capacity), nullptr, GL_STREAM_DRAW);
        }
        else
        {
            glBufferData(target, static_cast<GLsizeiptr>(capacity), nullptr, GL_STREAM_DRAW);
        }
        glBufferSubData(target, 0, static_cast<GLsizeiptr>(bytes), data);
    }
};

GpuHiResSource g_gpuHiResSource;

namespace
{
    GpuTimer g_timer; // GS thread only
    struct TimedSpan
    {
        explicit TimedSpan(const char *key) { if (GpuTimer::On()) g_timer.Begin(key); }
        ~TimedSpan() { if (GpuTimer::On()) g_timer.End(); }
    };
}

namespace
{
    int g_scale = 1;
    // Planes captured for presentation: the GS thread copies all planes into a slot at each capture;
    // the main thread composes from the slot paired with the presented frame. Shared GL objects.
    struct HiResShared
    {
        std::mutex mutex;
        GLuint slotBuffer[kCaptureSlots] = {};
        void *readDone[kCaptureSlots] = {}; // main context: compose from the slot finished
        int inUse = -1;                     // slot pinned by the main thread until it composed from it
        int latest = -1;                    // newest published slot
        uint32_t planes = 1;
    } g_hiRes;
    GLFWwindow *g_composeWindow = nullptr;
}

void GpuDrawer::SetResolutionScale(int n)
{
    g_scale = n < 1 ? 1 : (n > 6 ? 6 : n);
}

int GpuDrawer::ResolutionScale()
{
    return g_scale;
}

GpuDrawer::GpuDrawer() = default;

GpuDrawer::~GpuDrawer()
{
    // The context dies with the process; the hidden window is destroyed by GLFW at termination.
}

void *GpuDrawer::CreateContextWindow()
{
    GLFWwindow *previous = glfwGetCurrentContext();
    glfwDefaultWindowHints();
    glfwWindowHint(GLFW_VISIBLE, 0);
    glfwWindowHint(GLFW_FOCUSED, 0);
    glfwWindowHint(GLFW_CLIENT_API, GLFW_OPENGL_API);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, 1);
    // Shares objects with the host window's context so the main thread can show the high-resolution image.
    GLFWwindow *window = glfwCreateWindow(16, 16, "gs-gpu", nullptr, previous);
    if (window && g_scale > 1)
        g_composeWindow = glfwCreateWindow(16, 16, "gs-compose", nullptr, previous);
    glfwDefaultWindowHints();
    // Creating a context must not take the host window's context away from the main thread.
    if (glfwGetCurrentContext() != previous)
        glfwMakeContextCurrent(previous);
    if (!window)
        std::fprintf(stderr, "[gs:gpu] could not create an OpenGL 4.5 context; using the CPU rasterizer\n");
    return window;
}

bool GpuDrawer::Init(void *contextWindow)
{
    if (!contextWindow)
        return false;
    m_gl = std::make_unique<Gl>();
    Gl &gl = *m_gl;
    gl.window = static_cast<GLFWwindow *>(contextWindow);
    glfwMakeContextCurrent(gl.window);
    if (!gl.Load())
        return false;
    if (GpuTimer::On())
        g_timer.Init([](const char *n) { return glfwGetProcAddress(n); });

    bool interlock = false;
    GLint extensionCount = 0;
    gl.glGetIntegerv(GL_NUM_EXTENSIONS, &extensionCount);
    for (GLint i = 0; i < extensionCount; ++i)
    {
        const char *name = reinterpret_cast<const char *>(gl.glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
        if (name && std::strcmp(name, "GL_ARB_fragment_shader_interlock") == 0)
            interlock = true;
    }
    if (!interlock)
    {
        std::fprintf(stderr, "[gs:gpu] GL_ARB_fragment_shader_interlock is missing; using the CPU rasterizer\n");
        return false;
    }

    const GLuint vs = gl.Compile(GL_VERTEX_SHADER, gsgpu::vertexShaderSource());
    const GLuint fs = gl.Compile(GL_FRAGMENT_SHADER, gsgpu::fragmentShaderSource());
    if (!vs || !fs)
        return false;
    gl.program = gl.glCreateProgram();
    gl.glAttachShader(gl.program, vs);
    gl.glAttachShader(gl.program, fs);
    gl.glLinkProgram(gl.program);
    GLint linked = 0;
    gl.glGetProgramiv(gl.program, GL_LINK_STATUS, &linked);
    if (const GLuint layerFs = gl.Compile(GL_FRAGMENT_SHADER, gsgpu::layerShaderSource()))
    {
        const GLuint prog = gl.glCreateProgram();
        gl.glAttachShader(prog, vs);
        gl.glAttachShader(prog, layerFs);
        gl.glLinkProgram(prog);
        gl.glDeleteShader(layerFs);
        GLint ok = 0;
        gl.glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (ok)
        {
            gl.layerProgram = prog;
            gl.layerGrid = gl.glGetUniformLocation(prog, "uGrid");
            gl.layerCols = gl.glGetUniformLocation(prog, "uCols");
            gl.layerHalf = gl.glGetUniformLocation(prog, "uHalf");
        }
        else
            std::fprintf(stderr, "[gs:gpu] sprite layer program failed to link\n");
    }
    gl.glDeleteShader(vs);
    gl.glDeleteShader(fs);
    if (!linked)
    {
        std::vector<char> log(16384, 0);
        gl.glGetProgramInfoLog(gl.program, static_cast<GLsizei>(log.size() - 1), nullptr, log.data());
        std::fprintf(stderr, "[gs:gpu] shader link failed:\n%s\n", log.data());
        return false;
    }

    gl.glGenFramebuffers(1, &gl.fbo);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, gl.fbo);
    gl.glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_WIDTH, kViewportSize);
    gl.glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_HEIGHT, kViewportSize);
    if (gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    {
        std::fprintf(stderr, "[gs:gpu] attachment-less framebuffer is incomplete\n");
        return false;
    }
    const uint32_t planes = static_cast<uint32_t>(g_scale * g_scale);
    const uint32_t cols = static_cast<uint32_t>(g_scale);
    const uint32_t rows = (planes + cols - 1u) / cols;
    GLint maxDims[2] = {0, 0};
    gl.glGetIntegerv(0x0D3A /* GL_MAX_VIEWPORT_DIMS */, maxDims);
    if (static_cast<uint32_t>(maxDims[0]) < cols * kViewportSize || static_cast<uint32_t>(maxDims[1]) < rows * kViewportSize)
    {
        std::fprintf(stderr, "[gs:gpu] viewport %ux%u too large for %u planes; rendering at native resolution\n",
                     cols * kViewportSize, rows * kViewportSize, planes);
        g_scale = 1;
    }
    m_planes = static_cast<uint32_t>(g_scale * g_scale);
    m_cols = static_cast<uint32_t>(g_scale);
    g_hiRes.planes = m_planes;
    const uint32_t fbW = m_cols * kViewportSize, fbH = ((m_planes + m_cols - 1u) / m_cols) * kViewportSize;
    gl.glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_WIDTH, static_cast<GLint>(fbW));
    gl.glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_HEIGHT, static_cast<GLint>(fbH));
    gl.glViewport(0, 0, static_cast<GLsizei>(fbW), static_cast<GLsizei>(fbH));
    {
        GLint extensions = 0;
        gl.glGetIntegerv(GL_NUM_EXTENSIONS, &extensions);
        bool viewportIndex = false;
        for (GLint i = 0; i < extensions && !viewportIndex; ++i)
        {
            const auto *name = reinterpret_cast<const char *>(gl.glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
            viewportIndex = name && std::strcmp(name, "GL_ARB_shader_viewport_layer_array") == 0;
        }
        m_planeScissor = viewportIndex && m_planes <= 16u;
    }
    if (m_planeScissor)
        gl.glEnable(0x0C11 /* GL_SCISSOR_TEST */);
    else
        for (GLenum i = 0; i < 4; ++i)
            gl.glEnable(GL_CLIP_DISTANCE0 + i);
    gl.glDisable(GL_DEPTH_TEST);
    gl.glDisable(GL_BLEND);
    gl.glDisable(GL_CULL_FACE);
    gl.glDisable(GL_DITHER);
    gl.glDisable(GL_MULTISAMPLE);

    GLuint buffers[4] = {};
    gl.glGenBuffers(4, buffers);
    gl.vramBuffer = buffers[0];
    gl.stateBuffer = buffers[1];
    gl.clutBuffer = buffers[2];
    gl.vertexBuffer = buffers[3];
    gl.glBindBuffer(GL_SHADER_STORAGE_BUFFER, gl.vramBuffer);
    // Immutable storage without client access stays in video memory; the glBufferData usage hints let the
    // driver keep these in system memory, every access crossing the bus.
    gl.glBufferStorage(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(kPlaneBytes) * m_planes, nullptr, 0x0100 /* GL_DYNAMIC_STORAGE_BIT */);
    if (m_planes > 1u)
    {
        gl.glGenBuffers(kCaptureSlots, g_hiRes.slotBuffer);
        for (int i = 0; i < kCaptureSlots; ++i)
        {
            gl.glBindBuffer(GL_SHADER_STORAGE_BUFFER, g_hiRes.slotBuffer[i]);
            gl.glBufferStorage(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(kPlaneBytes) * m_planes, nullptr, 0);
        }
    }

    gl.glGenVertexArrays(1, &gl.vao);
    gl.glBindVertexArray(gl.vao);
    gl.glBindBuffer(GL_ARRAY_BUFFER, gl.vertexBuffer);
    gl.vertexCapacity = sizeof(gsgpu::GpuVertex) * 3u * 1024u;
    gl.glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(gl.vertexCapacity), nullptr, GL_STREAM_DRAW);
    const GLsizei stride = sizeof(gsgpu::GpuVertex);
    gl.glEnableVertexAttribArray(0);
    gl.glVertexAttribPointer(0, 4, GL_FLOAT, 0, stride, reinterpret_cast<const void *>(offsetof(gsgpu::GpuVertex, x)));
    gl.glEnableVertexAttribArray(1);
    gl.glVertexAttribPointer(1, 4, GL_FLOAT, 0, stride, reinterpret_cast<const void *>(offsetof(gsgpu::GpuVertex, r)));
    gl.glEnableVertexAttribArray(2);
    gl.glVertexAttribPointer(2, 4, GL_FLOAT, 0, stride, reinterpret_cast<const void *>(offsetof(gsgpu::GpuVertex, s)));
    gl.glEnableVertexAttribArray(3);
    gl.glVertexAttribPointer(3, 1, GL_FLOAT, 0, stride, reinterpret_cast<const void *>(offsetof(gsgpu::GpuVertex, fog)));
    gl.glEnableVertexAttribArray(4);
    gl.glVertexAttribIPointer(4, 1, GL_UNSIGNED_INT, stride, reinterpret_cast<const void *>(offsetof(gsgpu::GpuVertex, state)));
#if 1 // loc5: integer Z base / sprite size (gs_gpu_pipeline)
    gl.glEnableVertexAttribArray(5);
    gl.glVertexAttribIPointer(5, 2, GL_UNSIGNED_INT, stride, reinterpret_cast<const void *>(offsetof(gsgpu::GpuVertex, pad)));
    gl.glEnableVertexAttribArray(6);
    gl.glVertexAttribIPointer(6, 2, GL_UNSIGNED_INT, stride, reinterpret_cast<const void *>(offsetof(gsgpu::GpuVertex, bounds)));
#endif

    if (const GLuint cs = gl.Compile(GL_COMPUTE_SHADER, gsgpu::localCopyShaderSource()))
    {
        gl.copyProgram = gl.glCreateProgram();
        gl.glAttachShader(gl.copyProgram, cs);
        gl.glLinkProgram(gl.copyProgram);
        gl.glDeleteShader(cs);
        GLint ok = 0;
        gl.glGetProgramiv(gl.copyProgram, GL_LINK_STATUS, &ok);
        if (!ok)
            gl.copyProgram = 0;
        else
        {
            gl.copySrc = gl.glGetUniformLocation(gl.copyProgram, "uSrc");
            gl.copyDst = gl.glGetUniformLocation(gl.copyProgram, "uDst");
            gl.copyPos = gl.glGetUniformLocation(gl.copyProgram, "uPos");
            gl.copySize = gl.glGetUniformLocation(gl.copyProgram, "uSize");
        }
    }
    if (const GLuint cs = gl.Compile(GL_COMPUTE_SHADER, gsgpu::hostUploadShaderSource()))
    {
        const GLuint prog = gl.glCreateProgram();
        gl.glAttachShader(prog, cs);
        gl.glLinkProgram(prog);
        gl.glDeleteShader(cs);
        GLint ok = 0;
        gl.glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (ok)
        {
            gl.uploadProgram = prog;
            gl.upDst = gl.glGetUniformLocation(prog, "uDst");
            gl.upPos = gl.glGetUniformLocation(prog, "uPos");
            gl.upCount = gl.glGetUniformLocation(prog, "uCount");
        }
    }
    gl.clutLoadProgram = gl.BuildCompute(gsgpu::clutLoadShaderSource());
    gl.clutExpandProgram = gl.BuildCompute(gsgpu::clutExpandShaderSource());
    gl.decodeProgram = gl.BuildCompute(gsgpu::textureDecodeShaderSource());
    if (gl.decodeProgram)
    {
        gl.decodeJob = gl.glGetUniformLocation(gl.decodeProgram, "uJob");
        GLuint decoded = 0;
        gl.glGenBuffers(1, &decoded);
        gl.glBindBuffer(GL_SHADER_STORAGE_BUFFER, decoded);
        gl.glBufferStorage(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(gsgpu::TextureCache::kCapacityTexels) * 4, nullptr, 0);
        gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, decoded);
    }
    if (gl.clutLoadProgram)
    {
        gl.clutLoadC = gl.glGetUniformLocation(gl.clutLoadProgram, "uC");
        gl.clutLoadT = gl.glGetUniformLocation(gl.clutLoadProgram, "uT");
    }
    gl.glGenBuffers(1, &gl.rawClutBuffer);
    gl.glBindBuffer(GL_SHADER_STORAGE_BUFFER, gl.rawClutBuffer);
    gl.glBufferData(GL_SHADER_STORAGE_BUFFER, 512 * sizeof(uint32_t), nullptr, GL_DYNAMIC_DRAW);
    gl.glGenBuffers(1, &gl.clutJobBuffer);
    gl.glGenBuffers(1, &gl.uploadBuffer);
    gl.glGenBuffers(1, &gl.pageListBuffer);
    if (m_planes > 1u)
        gl.pageCopyProgram = gl.BuildCompute(gsgpu::kPageCopyShader);
    gl.glGenBuffers(kCapturesInFlight, gl.captureBuffer);
    for (GLuint buffer : gl.captureBuffer)
    {
        gl.glBindBuffer(GL_COPY_WRITE_BUFFER, buffer);
        gl.glBufferData(GL_COPY_WRITE_BUFFER, kPageCount * kPageBytes, nullptr, GL_STREAM_READ);
    }

    gl.glUseProgram(gl.program);
    gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, gl.vramBuffer);
    gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, gl.vramBuffer); // texture reads
    GLuint fractions = 0; // depth fractions, one word per 16 bits of every plane
    gl.glGenBuffers(1, &fractions);
    gl.glBindBuffer(GL_SHADER_STORAGE_BUFFER, fractions);
    gl.glBufferStorage(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(kPlaneBytes) * 2 * m_planes, nullptr, 0);
    gl.glClearBufferData(GL_SHADER_STORAGE_BUFFER, 0x8236 /* GL_R32UI */, 0x8D94 /* GL_RED_INTEGER */, GL_UNSIGNED_INT, nullptr);
    gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, fractions);
    gl.uGrid = gl.glGetUniformLocation(gl.program, "uGrid");
    gl.uCols = gl.glGetUniformLocation(gl.program, "uCols");
    gl.uHalf = gl.glGetUniformLocation(gl.program, "uHalf");
    gl.uEarlyDepth = gl.glGetUniformLocation(gl.program, "uEarlyDepth");
    gl.glUniform1i(gl.uGrid, g_scale);
    gl.glUniform1i(gl.uCols, static_cast<GLint>(m_cols));
    gl.glUniform2f(gl.uHalf, fbW * 0.5f, fbH * 0.5f);
    if (gl.layerProgram)
    {
        gl.glUseProgram(gl.layerProgram);
        gl.glUniform1i(gl.layerGrid, g_scale);
        gl.glUniform1i(gl.layerCols, static_cast<GLint>(m_cols));
        gl.glUniform2f(gl.layerHalf, fbW * 0.5f, fbH * 0.5f);
        gl.glUseProgram(gl.program);
    }

    std::fprintf(stderr, "[gs:gpu] %dx resolution (%u planes)\n", g_scale, m_planes);
    std::fprintf(stderr, "[gs:gpu] GPU rasterizer on %s (%s)\n",
                 reinterpret_cast<const char *>(gl.glGetString(GL_RENDERER)),
                 reinterpret_cast<const char *>(gl.glGetString(GL_VERSION)));
    m_vertices.reserve(kMaxBatchVertices + 64u);
    m_ready = true;
    m_fullUpload.store(true, std::memory_order_release);
    return true;
}

void GpuDrawer::UploadCpuDirty(uint8_t *vram)
{
    Gl &gl = *m_gl;
    if (m_fullUpload.exchange(false, std::memory_order_acq_rel))
    {
        // Pages the GPU drew stay authoritative: only the rest is replaced.
        m_cpuDirty.set();
        m_cpuDirty &= ~m_gpuDirty;
        gl.textures.AllWritten();
    }
    if (m_cpuDirty.none())
        return;
    g_stats.uploadPages += m_cpuDirty.count();
    const auto t0 = std::chrono::steady_clock::now();
    struct Done { std::chrono::steady_clock::time_point t; ~Done() { g_stats.uploadMs += msSince(t); } } done{t0};
    gl.glBindBuffer(GL_SHADER_STORAGE_BUFFER, gl.vramBuffer);
    for (uint32_t page = 0; page < kPageCount;)
    {
        if (!m_cpuDirty.test(page))
        {
            ++page;
            continue;
        }
        uint32_t end = page;
        while (end < kPageCount && m_cpuDirty.test(end))
            ++end;
        for (uint32_t plane = 0; plane < m_planes; ++plane)
            gl.glBufferSubData(GL_SHADER_STORAGE_BUFFER, static_cast<GLintptr>(plane) * kPlaneBytes + static_cast<GLintptr>(page) * kPageBytes,
                               static_cast<GLsizeiptr>(end - page) * kPageBytes, vram + static_cast<size_t>(page) * kPageBytes);
        page = end;
    }
    m_cpuDirty.reset();
}

uint32_t GpuDrawer::StateIndexFor(const GSPrimitiveBatch &batch, const uint16_t *clut, uint64_t clutGeneration, bool renderTarget)
{
    const bool usesClut = gsgpu::needsClut(batch.state);
    const bool sameState = m_lastStateIndex != ~0u && m_lastRenderTarget == renderTarget && std::memcmp(&m_lastState, &batch.state, sizeof(GSDrawState)) == 0 &&
                           (!usesClut || (m_lastUsedClut && m_lastClutGeneration == clutGeneration));
    if (sameState)
        return m_lastStateIndex;

    uint32_t clutSlot = 0u;
    if (usesClut)
    {
        // The expanded palette depends only on the CLUT buffer (its generation) and on these TEX0/TEXA
        // fields: a draw call alternating between a few materials reuses the slots it already expanded.
        const auto &tex = batch.state.context.tex0;
        const auto &texa = batch.state.texa;
        const uint32_t texKey = static_cast<uint32_t>(tex.cpsm) | (static_cast<uint32_t>(tex.csm) << 8) |
                                (static_cast<uint32_t>(tex.csa) << 16) | (static_cast<uint32_t>(tex.psm) << 24);
        const uint32_t texaKey = static_cast<uint32_t>(texa.ta0) | ((texa.aem ? 1u : 0u) << 8) | (static_cast<uint32_t>(texa.ta1) << 16);
        bool cached = false;
        for (uint32_t i = 0; i < m_clutSlotCount && !cached; ++i)
        {
            const ClutSlotKey &k = m_clutSlotCache[i];
            if (k.generation == clutGeneration && k.tex == texKey && k.texa == texaKey)
            {
                clutSlot = k.slot;
                cached = true;
            }
        }
        if (!cached)
        {
            clutSlot = static_cast<uint32_t>(m_cluts.size() / 256u);
            m_cluts.resize(m_cluts.size() + 256u);
            if (ClutOnGpu())
                m_clutJobs.push_back({clutSlot, texKey, texaKey, 0u}); // entries only the GPU has: expanded there before the draw
            else
            {
                // Expanded palettes persist across draw calls: the same CLUT generation and fields give
                // the same 256 words, so a copy replaces 256 lookups.
                uint32_t *dst = &m_cluts[static_cast<size_t>(clutSlot) * 256u];
                ExpandedClut *hit = nullptr;
                for (ExpandedClut &e : m_expandedCluts)
                    if (e.generation == clutGeneration && e.tex == texKey && e.texa == texaKey)
                    {
                        hit = &e;
                        break;
                    }
                if (!hit)
                {
                    hit = &m_expandedCluts[m_expandedNext];
                    m_expandedNext = (m_expandedNext + 1u) % kExpandedClutCache;
                    hit->generation = clutGeneration;
                    hit->tex = texKey;
                    hit->texa = texaKey;
                    gsgpu::expandClut(batch.state, clut, hit->words);
                }
                std::memcpy(dst, hit->words, sizeof(hit->words));
            }
            m_clutSlotCache[m_clutSlotNext] = {clutGeneration, texKey, texaKey, clutSlot};
            m_clutSlotNext = (m_clutSlotNext + 1u) % 8u;
            m_clutSlotCount = std::min<uint32_t>(m_clutSlotCount + 1u, 8u);
        }
    }
    m_states.push_back(gsgpu::makeDrawState(batch.state, clutSlot));
    m_statePixels.push_back(0.0f);
    if (renderTarget)
        m_states.back().w[gsgpu::kWPrim] |= 1u << 20u;
    m_lastRenderTarget = renderTarget;
    m_lastState = batch.state;
    m_lastClutGeneration = clutGeneration;
    m_lastUsedClut = usesClut;
    m_lastClutSlot = clutSlot;
    m_lastStateIndex = static_cast<uint32_t>(m_states.size() - 1u);
    return m_lastStateIndex;
}

uint32_t GpuDrawer::PrepareDraw(const GSPrimitiveBatch &batch, const GpuPageSet &textures, const uint16_t *clut, uint64_t clutGeneration, uint8_t *vram)
{
    // A primitive sampling what earlier primitives of this draw call write needs their writes visible:
    // end the draw call there; IssueDraw puts a barrier after every draw.
    if (!m_vertices.empty() && textures.intersects(m_batchWrites))
    {
        ++g_stats.hazardKicks;
        Kick(vram);
    }
    if (m_vertices.size() >= kMaxBatchVertices)
    {
        ++g_stats.fullKicks;
        Kick(vram);
    }

    const bool renderTarget = m_planes > 1u && batch.state.prim.tme && textures.intersects(m_drawn);
    uint32_t stateIndex = StateIndexFor(batch, clut, clutGeneration, renderTarget);
    {
        const uint32_t ztst = (m_states[stateIndex].w[22] >> 17u) & 3u;
        if (m_depthLowered && ztst >= 2u)
        {
            Kick(vram);
            stateIndex = StateIndexFor(batch, clut, clutGeneration, renderTarget);
        }
        if (ztst == 1u && m_states[stateIndex].w[6] == 0u)
            m_depthLowered = true;
    }
    return stateIndex;
}

void GpuDrawer::NoteDrawn(uint32_t stateIndex, size_t firstVertex, float pixels, const GpuPageSet &writes)
{
    m_statePixels[stateIndex] += pixels;
    if ((m_vertices[firstVertex].state >> 28u) == gsgpu::kModeSprite)
        gsgpu::noteSprites(m_sprites, static_cast<uint32_t>(firstVertex), static_cast<uint32_t>(m_vertices.size()));
    m_batchWrites |= writes;
    m_gpuDirty |= writes;
    m_drawn |= writes;
}

void GpuDrawer::SubmitRun(const gsgpu::PrimRun &run, const GSPrimitiveBatch *batches, const gsgpu::GpuVertex *vertices,
                          const uint16_t *clut, uint64_t clutGeneration, uint8_t *vram)
{
    if (!m_ready || run.vertexCount == 0u)
        return;
    if (run.feedsItself)
    {
        for (uint32_t i = 0; i < run.batchCount; ++i)
            Submit(batches[run.firstBatch + i], clut, clutGeneration, vram);
        return;
    }
    g_stats.submits += run.batchCount;
    struct Done { bool on; std::chrono::steady_clock::time_point t; ~Done() { if (on) { g_stats.submitMs += msSince(t); maybePrintStats(); } } }
        done{g_statsOn, g_statsOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}};

    const uint32_t stateIndex = PrepareDraw(batches[run.firstBatch], run.textures, clut, clutGeneration, vram);
    const size_t firstVertex = m_vertices.size();
    m_vertices.insert(m_vertices.end(), vertices + run.firstVertex, vertices + run.firstVertex + run.vertexCount);
    for (size_t i = firstVertex; i < m_vertices.size(); ++i)
        m_vertices[i].state |= stateIndex;
    NoteDrawn(stateIndex, firstVertex, run.pixels, run.writes);
}

void GpuDrawer::Submit(const GSPrimitiveBatch &batch, const uint16_t *clut, uint64_t clutGeneration, uint8_t *vram)
{
    if (!m_ready || batch.vertexCount == 0u)
        return;
    // Per primitive: time it only when the stats are on (two clock reads per call were ~8% of the GS thread).
    ++g_stats.submits;
    struct Done { bool on; std::chrono::steady_clock::time_point t; ~Done() { if (on) { g_stats.submitMs += msSince(t); maybePrintStats(); } } }
        done{g_statsOn, g_statsOn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}};

    // Most of DMC1's primitives (about 65% in cutscenes) are culled: drop them before any other work.
    if (gsgpu::primitiveCulled(batch))
    {
        ++g_stats.rejected;
        return;
    }

    GpuPageSet writes, textures;
    gsgpu::primitivePages(batch, writes.w, textures.w);

    const uint32_t stateIndex = PrepareDraw(batch, textures, clut, clutGeneration, vram);
    const size_t firstVertex = m_vertices.size();
    static const bool s_white = std::getenv("PS2X_DBG_GREY") != nullptr;
    bool emitted;
    if (s_white && batch.state.prim.type != GS_PRIM_SPRITE)
    {
        GSPrimitiveBatch grey = batch;
        for (auto &v : grey.vertices) { v.r = v.g = v.b = 128; v.a = 128; }
        emitted = gsgpu::emitPrimitive(grey, stateIndex, m_vertices);
    }
    else
        emitted = gsgpu::emitPrimitive(batch, stateIndex, m_vertices);
    if (g_statsOn)
    {
        // Drawn vs rejected primitives per texture, to find objects that never land on screen.
        static std::map<uint32_t, std::pair<uint64_t, uint64_t>> perTex;
        static uint64_t n = 0;
        auto &e = perTex[(batch.state.prim.ctxt ? 0x80000000u : 0u) | (batch.state.context.frame.fbp << 16) | (batch.state.context.xyoffset.ofx >> 4)];
        (emitted ? e.first : e.second)++;
        if (++n % 4000000u == 0u)
        {
            std::vector<std::pair<uint32_t, std::pair<uint64_t, uint64_t>>> v(perTex.begin(), perTex.end());
            std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.second.second > b.second.second; });
            for (size_t i = 0; i < v.size() && i < 25; ++i)
                std::fprintf(stderr, "[pertex] ctxt|fbp|ofx=0x%x drawn=%llu rejected=%llu\n", v[i].first, (unsigned long long)v[i].second.first, (unsigned long long)v[i].second.second);
            perTex.clear();
        }
    }
    if (g_statsOn && !emitted && batch.state.prim.tme && batch.state.context.tex0.tbp0 == 0x3880u)
    {
        static uint64_t k = 0;
        if (k++ % 5000u == 0u)
        {
            const auto &c = batch.state.context;
            std::fprintf(stderr, "[tbp3880] type=%u fst=%u fbp=0x%x fbw=%u psm=%u sc=%u..%u,%u..%u ofx=%u ofy=%u", batch.state.prim.type, batch.state.prim.fst,
                         c.frame.fbp, c.frame.fbw, c.frame.psm, c.scissor.x0, c.scissor.x1, c.scissor.y0, c.scissor.y1, c.xyoffset.ofx, c.xyoffset.ofy);
            for (int i = 0; i < batch.vertexCount; ++i)
                std::fprintf(stderr, " v%d=(%.1f,%.1f z=%.0f q=%.3g)", i, batch.vertices[i].x, batch.vertices[i].y, batch.vertices[i].z, batch.vertices[i].q);
            std::fprintf(stderr, "\n");
        }
    }
    if (!emitted)
    {
        ++g_stats.rejected;
        if (g_statsOn && (g_stats.rejected % 20000u) == 1u)
        {
            const GSVertex &v = batch.vertices[0];
            std::fprintf(stderr, "[gpureject] type=%u n=%u v0=(%.1f,%.1f) v1=(%.1f,%.1f) ofx=%u ofy=%u sc=%u..%u,%u..%u\n", batch.state.prim.type, batch.vertexCount,
                         v.x, v.y, batch.vertices[1].x, batch.vertices[1].y, batch.state.context.xyoffset.ofx, batch.state.context.xyoffset.ofy,
                         batch.state.context.scissor.x0, batch.state.context.scissor.x1, batch.state.context.scissor.y0, batch.state.context.scissor.y1);
        }
        return;
    }
    const GSScissorReg &sc = batch.state.context.scissor;
    NoteDrawn(stateIndex, firstVertex,
              gsgpu::drawnPixels(&m_vertices[firstVertex], m_vertices.size() - firstVertex, gsgpu::scissorPixels(sc.x0, sc.x1, sc.y0, sc.y1)), writes);
}

void GpuDrawer::Kick(uint8_t *vram)
{
    if (!m_ready)
        return;
    UploadCpuDirty(vram);
    if (!m_vertices.empty())
        IssueDraw();
    if (m_batchWrites.any())
        m_gl->textures.PagesWritten(m_batchWrites.w);
    m_batchWrites.reset();
}

void GpuDrawer::IssueDraw()
{
    Gl &gl = *m_gl;
    ++g_stats.draws;
    g_stats.states += m_states.size();
    const auto t0 = std::chrono::steady_clock::now();
    struct Done { std::chrono::steady_clock::time_point t; ~Done() { g_stats.drawMs += msSince(t); } } done{t0};
    gl.decodeJobs.clear();
    if (gl.decodeProgram)
    {
        gl.gpuPalettes.clear();
        for (const ClutJob &job : m_clutJobs)
            gl.gpuPalettes.push_back(job.slot);
        gl.textures.Plan(m_statePixels, m_states, m_cluts, gl.gpuPalettes, m_planes, gl.decodeJobs);
    }
    gl.Stream(GL_SHADER_STORAGE_BUFFER, gl.stateBuffer, gl.stateCapacity, m_states.data(),
              m_states.size() * sizeof(gsgpu::GpuDrawState));
    gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gl.stateBuffer);
    if (m_cluts.empty())
        m_cluts.resize(256u, 0u);
    gl.Stream(GL_SHADER_STORAGE_BUFFER, gl.clutBuffer, gl.clutCapacity, m_cluts.data(), m_cluts.size() * sizeof(uint32_t));
    gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, gl.clutBuffer);
    if (!m_clutJobs.empty())
    {
        gl.Stream(GL_SHADER_STORAGE_BUFFER, gl.clutJobBuffer, gl.clutJobCapacity, m_clutJobs.data(), m_clutJobs.size() * sizeof(m_clutJobs[0]));
        gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gl.rawClutBuffer);
        gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, gl.clutJobBuffer);
        gl.glUseProgram(gl.clutExpandProgram);
        gl.glDispatchCompute(1u, static_cast<GLuint>(m_clutJobs.size()), 1u);
        gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        gl.glUseProgram(gl.program);
        m_clutJobs.clear();
    }
    if (!gl.decodeJobs.empty())
    {
        TimedSpan span("decode textures");
        gl.glUseProgram(gl.decodeProgram);
        for (const gsgpu::TextureCache::Job &job : gl.decodeJobs)
        {
            gl.glUniform4ui(gl.decodeJob, job.state, job.offset, job.width, job.height);
            gl.glDispatchCompute((job.width + 7u) / 8u, (job.height + 7u) / 8u, 1u);
        }
        gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        gl.glUseProgram(gl.program);
    }
    const GLsizei plainVertices = static_cast<GLsizei>(m_vertices.size());
    gl.ranges.clear();
    if (gl.layerProgram)
        gsgpu::planSpriteLayers(m_vertices, m_states, m_sprites, gl.ranges);
    gl.Stream(GL_ARRAY_BUFFER, gl.vertexBuffer, gl.vertexCapacity, m_vertices.data(),
              m_vertices.size() * sizeof(gsgpu::GpuVertex));
    {
        // Depth can only fall through ZTST ALWAYS with depth writes or a frame aliasing a depth buffer;
        // without either, the fragment shader may reject on depth before its critical section.
        bool earlyDepth = true;
        for (const gsgpu::GpuDrawState &state : m_states)
        {
            const uint32_t ztst = (state.w[22] >> 17u) & 3u;
            if (ztst == 1u && state.w[6] == 0u)
            {
                earlyDepth = false;
                break;
            }
        }
        for (size_t i = 0; earlyDepth && i < m_states.size(); ++i)
            for (const gsgpu::GpuDrawState &other : m_states)
                if (((other.w[22] >> 17u) & 3u) >= 2u && m_states[i].w[0] == other.w[4])
                {
                    earlyDepth = false;
                    break;
                }
        // 2: nothing in this draw call changes depth at all, so the early test is the final one.
        bool depthFixed = earlyDepth;
        for (const gsgpu::GpuDrawState &state : m_states)
            depthFixed = depthFixed && state.w[6] != 0u;
        gl.glUniform1ui(gl.uEarlyDepth, depthFixed ? 2u : earlyDepth ? 1u : 0u);
    }
    if (m_planeScissor)
    {
        // The union of this draw call's GS scissors, in every plane's tile; the fragment shader still
        // applies each primitive's own.
        uint32_t x0 = 2047u, y0 = 2047u, x1 = 0u, y1 = 0u;
        for (const gsgpu::GpuDrawState &state : m_states)
        {
            x0 = std::min(x0, state.w[7] & 0xFFFFu);
            x1 = std::max(x1, state.w[7] >> 16u);
            y0 = std::min(y0, state.w[8] & 0xFFFFu);
            y1 = std::max(y1, state.w[8] >> 16u);
        }
        x1 = std::min(x1, 2047u);
        y1 = std::min(y1, 2047u);
        GLint boxes[16 * 4];
        for (uint32_t plane = 0; plane < m_planes; ++plane)
        {
            GLint *box = boxes + plane * 4u;
            box[0] = static_cast<GLint>((plane % m_cols) * 2048u + x0);
            box[1] = static_cast<GLint>((plane / m_cols) * 2048u + y0);
            box[2] = x1 >= x0 ? static_cast<GLint>(x1 - x0 + 1u) : 0;
            box[3] = y1 >= y0 ? static_cast<GLint>(y1 - y0 + 1u) : 0;
        }
        gl.glScissorArrayv(0, static_cast<GLsizei>(m_planes), boxes);
    }
    if (GpuTimer::On())
    {
        const gsgpu::GpuDrawState &d = m_states[0];
        char key[160];
        std::snprintf(key, sizeof(key), "draw mode%u prim=%02x fb=%x/%x z=%x/%x zmsk%u test=%05x tex=%x/%x states=%s verts=%s", m_vertices[0].state >> 28u, d.w[30] & 0xFFFFFu,
                      d.w[0] >> 5u, d.w[2], d.w[4] >> 5u, d.w[5], d.w[6], d.w[22] & 0x7FFFFu, d.w[9], d.w[11], m_states.size() > 1u ? "many" : "1", m_vertices.size() < 7u ? "<=6" : "more");
        g_timer.Begin(key);
    }
    if (gl.ranges.empty())
        gl.glDrawArraysInstanced(GL_TRIANGLES, 0, plainVertices, static_cast<GLsizei>(m_planes));
    else
    {
        gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 9, gl.vertexBuffer);
        for (size_t i = 0; i < gl.ranges.size(); ++i)
        {
            // Merged quads run without the interlock: barriers order them with their neighbours.
            const gsgpu::DrawRange &range = gl.ranges[i];
            if (i != 0u)
                gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            gl.glUseProgram(range.layers != 0u ? gl.layerProgram : gl.program);
            gl.glDrawArraysInstanced(GL_TRIANGLES, static_cast<GLint>(range.first), static_cast<GLsizei>(range.count), static_cast<GLsizei>(m_planes));
        }
        gl.glUseProgram(gl.program);
    }
    if (GpuTimer::On())
        g_timer.End();
    gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    gl.glFlush();

    m_vertices.clear();
    m_states.clear();
    m_statePixels.clear();
    m_sprites.clear();
    m_cluts.clear();
    m_clutSlotCount = 0;
    m_clutSlotNext = 0;
    m_depthLowered = false;
    m_lastStateIndex = ~0u;
}

bool GpuDrawer::HasGpuDirty(uint32_t firstPage, uint32_t count) const
{
    for (uint32_t i = 0; i < count && i < kPageCount; ++i)
        if (m_gpuDirty.test((firstPage + i) % kPageCount))
            return true;
    return false;
}

void GpuDrawer::DownloadPages(uint8_t *vram, uint32_t firstPage, uint32_t count)
{
    if (!m_ready || !HasGpuDirty(firstPage, count))
        return;
    Kick(vram);
    ++g_stats.downloads;
    const auto t0 = std::chrono::steady_clock::now();
    struct Done { std::chrono::steady_clock::time_point t; ~Done() { g_stats.downloadMs += msSince(t); } } done{t0};
    Gl &gl = *m_gl;
    gl.glBindBuffer(GL_SHADER_STORAGE_BUFFER, gl.vramBuffer);
    count = count > kPageCount ? kPageCount : count;
    for (uint32_t i = 0; i < count;)
    {
        const uint32_t page = (firstPage + i) % kPageCount;
        if (!m_gpuDirty.test(page))
        {
            ++i;
            continue;
        }
        uint32_t run = 1u;
        while (i + run < count && page + run < kPageCount && m_gpuDirty.test(page + run))
            ++run;
        gl.glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, static_cast<GLintptr>(page) * kPageBytes,
                              static_cast<GLsizeiptr>(run) * kPageBytes, vram + static_cast<size_t>(page) * kPageBytes);
        g_stats.downloadPages += run;
        for (uint32_t r = 0; r < run; ++r)
            m_gpuDirty.reset(page + r);
        i += run;
    }
}

void GpuDrawer::DownloadAll(uint8_t *vram)
{
    DownloadPages(vram, 0u, kPageCount);
}

void GpuDrawer::MarkCpuWritten(uint8_t *vram, uint32_t firstPage, uint32_t count)
{
    if (!m_ready)
        return;
    // Queued primitives were submitted before this write and must not see it. Uploads wait for the next draw.
    if (!m_vertices.empty())
        Kick(vram);
    count = count > kPageCount ? kPageCount : count;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t page = (firstPage + i) % kPageCount;
        m_cpuDirty.set(page);
        m_gpuDirty.reset(page);
        m_drawn.reset(page);
        m_gl->textures.PageWritten(page);
    }
}

void GpuDrawer::CopyLocal(uint8_t *vram, const GSTransferCommand &command, uint32_t dstFirstPage, uint32_t dstPageCount)
{
    Kick(vram);
    Gl &gl = *m_gl;
    const auto &b = command.bitbltbuf;
    const auto &p = command.trxpos;
    bool srcDrawn = false;
    {
        GpuPageSet srcPages;
        const uint32_t first = (b.sbp >> 5u) % kPageCount;
        const uint32_t span = ((b.sbw ? b.sbw : 1u) * 64u * 4u * (p.ssay + command.trxreg.rrh)) / kPageBytes + 2u;
        for (uint32_t i = 0; i < span && i < kPageCount; ++i)
            srcPages.set((first + i) % kPageCount);
        srcDrawn = srcPages.intersects(m_drawn);
    }
    gl.glUseProgram(gl.copyProgram);
    gl.glUniform4ui(gl.copySrc, b.sbp, b.sbw ? b.sbw : 1u, b.spsm, 0u);
    gl.glUniform4ui(gl.copyDst, b.dbp, b.dbw ? b.dbw : 1u, b.dpsm, 0u);
    gl.glUniform4ui(gl.copyPos, p.ssax, p.ssay, p.dsax, p.dsay);
    gl.glUniform2ui(gl.copySize, command.trxreg.rrw, command.trxreg.rrh);
    {
        TimedSpan span("local copy");
        gl.glDispatchCompute((command.trxreg.rrw + 7u) / 8u, (command.trxreg.rrh + 7u) / 8u, m_planes);
    }
    gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    gl.glUseProgram(gl.program);
    for (uint32_t i = 0; i < dstPageCount && i < kPageCount; ++i)
    {
        const uint32_t page = (dstFirstPage + i) % kPageCount;
        m_gpuDirty.set(page);
        m_cpuDirty.reset(page);
        gl.textures.PageWritten(page);
        // A copy keeps each plane's own (jittered) image when the source was rendered.
        if (srcDrawn)
            m_drawn.set(page);
        else
            m_drawn.reset(page);
    }
}

namespace
{
    // Pages of GS memory the presentation may read for `display`: both read circuits and every frame it
    // can fall back to (the draw contexts' frames and the preferred source), each from its base page
    // down to the last displayed line.
    GpuPageSet presentablePages(const GSPresentationRequest &display)
    {
        GpuPageSet pages;
        uint32_t lines = 0u;
        for (const uint64_t reg : {display.display1, display.display2})
        {
            const uint32_t magv = static_cast<uint32_t>((reg >> 27u) & 3u) + 1u;
            const uint32_t dh = static_cast<uint32_t>((reg >> 44u) & 0x7FFu) + 1u;
            lines = std::max(lines, (dh + magv - 1u) / magv);
        }
        lines = std::min(std::max(lines, 1u), 2048u);
        const auto add = [&](uint32_t fbp, uint32_t fbw, uint32_t psm, uint32_t originY)
        {
            // PSMCT32/24 pages are 64x32 pixels; the 16-bit formats' are 64x64.
            const uint32_t pageH = (psm & 0x2u) != 0u ? 64u : 32u;
            const uint32_t rows = (std::min(originY + lines, 2048u) + pageH - 1u) / pageH;
            const uint32_t count = std::min(std::max(fbw, 1u) * rows, GpuDrawer::kPageCount);
            for (uint32_t i = 0; i < count; ++i)
                pages.set((fbp + i) % GpuDrawer::kPageCount);
        };
        for (const uint64_t reg : {display.dispfb1, display.dispfb2})
            add(static_cast<uint32_t>(reg & 0x1FFu), static_cast<uint32_t>((reg >> 9u) & 0x3Fu),
                static_cast<uint32_t>((reg >> 15u) & 0x1Fu), static_cast<uint32_t>((reg >> 43u) & 0x7FFu));
        for (const GSFrameReg &frame : display.contextFrames)
            add(frame.fbp, frame.fbw, frame.psm, 0u);
        if (display.hasPreferredSource)
            add(display.preferredSource.fbp, display.preferredSource.fbw, display.preferredSource.psm, 0u);
        return pages;
    }
}

void GpuDrawer::PinCaptureSlot(int slot)
{
    std::lock_guard<std::mutex> lock(g_hiRes.mutex);
    g_hiRes.inUse = slot;
}

void GpuDrawer::BeginCapture(uint8_t *vram, const GSPresentationRequest &display)
{
    Kick(vram);
    Gl &gl = *m_gl;
    if (m_captureCount >= kCapturesInFlight)
    {
        // The caller publishes the oldest before queueing more; if it did not, that snapshot is dropped.
        gl.glDeleteSync(m_captures[0].fence);
        for (int i = 1; i < m_captureCount; ++i)
            m_captures[i - 1] = m_captures[i];
        --m_captureCount;
    }
    PendingCapture &capture = m_captures[m_captureCount];
    capture = PendingCapture{};
    capture.display = display;
    for (int i = 0; i < m_captureCount; ++i)
        if (m_captures[i].readback == capture.readback)
            capture.readback = (capture.readback + 1) % kCapturesInFlight;
    gl.glBindBuffer(GL_COPY_READ_BUFFER, gl.vramBuffer);
    gl.glBindBuffer(GL_COPY_WRITE_BUFFER, gl.captureBuffer[capture.readback]);
    const GpuPageSet pages = presentablePages(display);
    const auto forEachRun = [&pages](auto &&run)
    {
        for (uint32_t page = 0; page < kPageCount;)
        {
            uint32_t end = page;
            while (end < kPageCount && pages.test(end))
                ++end;
            if (end > page)
                run(static_cast<GLintptr>(page) * kPageBytes, static_cast<GLsizeiptr>(end - page) * kPageBytes);
            page = end + 1u;
        }
    };
    { TimedSpan span("capture readback"); forEachRun([&](GLintptr at, GLsizeiptr size) { gl.glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, at, at, size); }); }
    capture.pages = pages;
    if (m_planes > 1u)
    {
        std::lock_guard<std::mutex> lock(g_hiRes.mutex);
        const auto taken = [&](int candidate)
        {
            if (candidate == g_hiRes.latest || candidate == g_hiRes.inUse)
                return true;
            for (int i = 0; i < m_captureCount; ++i)
                if (m_captures[i].slot == candidate)
                    return true;
            return false;
        };
        int slot = 0;
        while (taken(slot))
            ++slot;
        if (g_hiRes.readDone[slot])
        {
            // The main context may still be reading this slot from an earlier frame.
            { TimedSpan span("capture wait"); gl.glWaitSync(g_hiRes.readDone[slot], 0, GL_TIMEOUT_IGNORED); }
            gl.glDeleteSync(g_hiRes.readDone[slot]);
            g_hiRes.readDone[slot] = nullptr;
        }
        // Copying every plane whole is 4 MB each; the compose reads only the presented frame's pages.
        if (gl.pageCopyProgram)
        {
            std::vector<uint32_t> list;
            for (uint32_t page = 0; page < kPageCount; ++page)
                if (pages.test(page))
                    list.push_back(page);
            gl.Stream(GL_SHADER_STORAGE_BUFFER, gl.pageListBuffer, gl.pageListCapacity, list.data(), list.size() * sizeof(uint32_t));
            gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, gl.pageListBuffer);
            gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, g_hiRes.slotBuffer[slot]);
            gl.glUseProgram(gl.pageCopyProgram);
            {
                TimedSpan span("capture planes");
                gl.glDispatchCompute(8u, static_cast<GLuint>(list.size()), m_planes);
            }
            gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            gl.glUseProgram(gl.program);
        }
        else
        {
            gl.glBindBuffer(GL_COPY_WRITE_BUFFER, g_hiRes.slotBuffer[slot]);
            forEachRun([&](GLintptr at, GLsizeiptr size)
            {
                for (uint32_t plane = 0; plane < m_planes; ++plane)
                {
                    const GLintptr offset = static_cast<GLintptr>(plane) * kPlaneBytes + at;
                    gl.glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, offset, offset, size);
                }
            });
        }
        capture.slot = slot;
    }
    capture.fence = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    ++m_captureCount;
    gl.glFlush();
}

bool GpuDrawer::PollCapture(std::vector<uint8_t> &out, GSPresentationRequest &display, bool wait)
{
    if (m_captureCount == 0)
        return false;
    Gl &gl = *m_gl;
    const PendingCapture capture = m_captures[0];
    const GLenum status = gl.glClientWaitSync(capture.fence, GL_SYNC_FLUSH_COMMANDS_BIT, wait ? 100000000ull : 0ull);
    if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED)
        return false;
    gl.glDeleteSync(capture.fence);
    for (int i = 1; i < m_captureCount; ++i)
        m_captures[i - 1] = m_captures[i];
    --m_captureCount;
    if (capture.slot >= 0)
    {
        std::lock_guard<std::mutex> lock(g_hiRes.mutex);
        g_hiRes.latest = capture.slot;
    }
    m_publishedSlot = capture.slot;
    display = capture.display;
    out.resize(static_cast<size_t>(kPageCount) * kPageBytes);
    gl.glBindBuffer(GL_COPY_READ_BUFFER, gl.captureBuffer[capture.readback]);
    for (uint32_t page = 0; page < kPageCount;)
    {
        uint32_t end = page;
        while (end < kPageCount && capture.pages.test(end))
            ++end;
        if (end > page)
            gl.glGetBufferSubData(GL_COPY_READ_BUFFER, static_cast<GLintptr>(page) * kPageBytes,
                                  static_cast<GLsizeiptr>(end - page) * kPageBytes, out.data() + static_cast<size_t>(page) * kPageBytes);
        page = end + 1u;
    }
    return true;
}

void GpuDrawer::UploadLocal(uint8_t *vram, uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw,
                            uint32_t firstPixel, uint32_t count, uint32_t bytesPerPixel, const uint8_t *data, size_t bytes,
                            uint32_t dstFirstPage, uint32_t dstPageCount)
{
    Kick(vram);
    Gl &gl = *m_gl;
    // Padded to whole words; the shader reads only the bytes of its pixels.
    std::vector<uint8_t> padded;
    const uint8_t *src = data;
    if (bytes % 4u != 0u)
    {
        padded.assign(data, data + bytes);
        padded.resize((bytes + 3u) & ~size_t(3u), 0u);
        src = padded.data();
        bytes = padded.size();
    }
    gl.Stream(GL_SHADER_STORAGE_BUFFER, gl.uploadBuffer, gl.uploadCapacity, src, bytes);
    gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, gl.uploadBuffer);
    gl.glUseProgram(gl.uploadProgram);
    gl.glUniform4ui(gl.upDst, dbp, dbw, dpsm, bytesPerPixel);
    gl.glUniform4ui(gl.upPos, dsax, dsay, rrw, firstPixel);
    gl.glUniform1ui(gl.upCount, count);
    {
        TimedSpan span("upload");
        gl.glDispatchCompute((count + 63u) / 64u, 1u, m_planes);
    }
    gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    gl.glUseProgram(gl.program);
    for (uint32_t i = 0; i < dstPageCount && i < kPageCount; ++i)
    {
        const uint32_t page = (dstFirstPage + i) % kPageCount;
        m_gpuDirty.set(page);
        m_cpuDirty.reset(page);
        m_drawn.reset(page);
        m_gl->textures.PageWritten(page);
    }
}

bool GpuDrawer::CanUpload() const
{
    return m_ready && m_gl->uploadProgram != 0u;
}

unsigned GpuDrawer::ComposeHiRes(const uint8_t *rgba, uint32_t stridePx, uint32_t width, uint32_t height,
                                 const GpuHiResSource &source, uint32_t &outWidth, uint32_t &outHeight,
                                 const char *dumpPath)
{
    if (!g_composeWindow || g_hiRes.planes <= 1u || !source.valid || source.slot < 0 || width == 0u || height == 0u)
        return 0u;
    static std::unique_ptr<Gl> s_gl;
    static bool s_failed = false;
    static GLuint s_program = 0, s_frameBuffer = 0, s_texture = 0;
    static GLint s_uSrc = -1, s_uRect = -1, s_uSize = -1, s_uOut = -1;
    static uint32_t s_texW = 0, s_texH = 0;
    if (s_failed)
        return 0u;

    GLFWwindow *host = glfwGetCurrentContext();
    // Everything the host context drew so far (the previous image included) comes before this compose.
    void *hostDone = s_gl ? s_gl->glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0) : nullptr;
    if (hostDone)
        s_gl->glFlush();
    glfwMakeContextCurrent(g_composeWindow);
    if (!s_gl)
    {
        s_gl = std::make_unique<Gl>();
        const GLuint cs = s_gl->Load() ? s_gl->Compile(GL_COMPUTE_SHADER, gsgpu::composeShaderSource()) : 0u;
        if (cs)
        {
            s_program = s_gl->glCreateProgram();
            s_gl->glAttachShader(s_program, cs);
            s_gl->glLinkProgram(s_program);
            s_gl->glDeleteShader(cs);
            GLint ok = 0;
            s_gl->glGetProgramiv(s_program, GL_LINK_STATUS, &ok);
            if (!ok)
                s_program = 0;
        }
        if (!s_program)
        {
            std::fprintf(stderr, "[gs:gpu] high-resolution compose unavailable\n");
            s_failed = true;
            glfwMakeContextCurrent(host);
            return 0u;
        }
        s_uSrc = s_gl->glGetUniformLocation(s_program, "uSrc");
        s_uRect = s_gl->glGetUniformLocation(s_program, "uRect");
        s_uSize = s_gl->glGetUniformLocation(s_program, "uSize");
        s_uOut = s_gl->glGetUniformLocation(s_program, "uOut");
        s_gl->glGenBuffers(1, &s_frameBuffer);
    }
    Gl &gl = *s_gl;
    if (hostDone)
    {
        gl.glWaitSync(hostDone, 0, GL_TIMEOUT_IGNORED);
        gl.glDeleteSync(hostDone);
    }
    const uint32_t n = static_cast<uint32_t>(g_scale);
    const uint32_t ow = width * n, oh = height * n;
    if (s_texture == 0u || s_texW != ow || s_texH != oh)
    {
        if (s_texture)
            gl.glDeleteTextures(1, &s_texture);
        gl.glGenTextures(1, &s_texture);
        gl.glBindTexture(GL_TEXTURE_2D, s_texture);
        gl.glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, static_cast<GLsizei>(ow), static_cast<GLsizei>(oh));
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        s_texW = ow;
        s_texH = oh;
    }

    const int slot = source.slot; // pinned by the presenter (PinCaptureSlot) until the end of this compose
    size_t frameBytes = static_cast<size_t>(stridePx) * height * 4u;
    gl.glBindBuffer(GL_SHADER_STORAGE_BUFFER, s_frameBuffer);
    gl.glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(frameBytes), rgba, GL_STREAM_DRAW);
    gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, s_frameBuffer);
    gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, g_hiRes.slotBuffer[slot]);
    gl.glUseProgram(s_program);
    gl.glUniform4ui(s_uSrc, source.block, source.width64 ? source.width64 : 1u, source.psm, n);
    gl.glUniform4i(s_uRect, source.destX, source.destY, source.srcX, source.srcY);
    gl.glUniform4ui(s_uSize, source.w, source.h, stridePx, std::getenv("PS2X_DBG_COMPOSE") ? 1u : 0u);
    gl.glUniform2ui(s_uOut, ow, oh);
    gl.glBindImageTexture(0, s_texture, 0, 0, 0, GL_WRITE_ONLY, GL_RGBA8);
    gl.glDispatchCompute((ow + 7u) / 8u, (oh + 7u) / 8u, 1u);
    gl.glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
    void *done = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    {
        std::lock_guard<std::mutex> lock(g_hiRes.mutex);
        if (g_hiRes.readDone[slot])
            gl.glDeleteSync(g_hiRes.readDone[slot]);
        g_hiRes.readDone[slot] = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        g_hiRes.inUse = -1;
    }
    gl.glFlush();
    if (dumpPath)
    {
        std::vector<uint8_t> pixels(static_cast<size_t>(ow) * oh * 4u);
        gl.glBindTexture(GL_TEXTURE_2D, s_texture);
        gl.glPixelStorei(GL_PACK_ALIGNMENT, 1);
        gl.glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        if (FILE *f = std::fopen(dumpPath, "wb"))
        {
            std::fprintf(f, "P6\n%u %u\n255\n", ow, oh);
            std::vector<uint8_t> row(static_cast<size_t>(ow) * 3u);
            for (uint32_t y = 0; y < oh; ++y)
            {
                for (uint32_t x = 0; x < ow; ++x)
                    std::memcpy(&row[x * 3u], &pixels[(static_cast<size_t>(y) * ow + x) * 4u], 3u);
                std::fwrite(row.data(), 1, row.size(), f);
            }
            std::fclose(f);
        }
    }
    glfwMakeContextCurrent(host);
    gl.glWaitSync(done, 0, GL_TIMEOUT_IGNORED);
    gl.glDeleteSync(done);
    outWidth = ow;
    outHeight = oh;
    return s_texture;
}

bool GpuDrawer::CanLoadClut() const
{
    return m_ready && m_gl->clutLoadProgram != 0u && m_gl->clutExpandProgram != 0u;
}

void GpuDrawer::LoadClut(uint8_t *vram, const uint16_t *cpuClut, uint32_t cbp, uint32_t cpsm, uint32_t csm, uint32_t csa,
                         uint32_t cbw, uint32_t cou, uint32_t cov, bool fourBit, bool fromGpu)
{
    // Primitives already submitted use the palette as it was: draw them (and expand theirs) first.
    Kick(vram);
    Gl &gl = *m_gl;
    if (!ClutOnGpu())
    {
        // The GPU copy starts from the CPU palette.
        uint32_t words[512];
        for (int i = 0; i < 512; ++i)
            words[i] = cpuClut[i];
        gl.glBindBuffer(GL_SHADER_STORAGE_BUFFER, gl.rawClutBuffer);
        gl.glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(words), words);
    }
    gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, gl.rawClutBuffer);
    gl.glUseProgram(gl.clutLoadProgram);
    gl.glUniform4ui(gl.clutLoadC, cbp, cpsm, csm, csa);
    gl.glUniform4ui(gl.clutLoadT, cbw, cou, cov, fourBit ? 1u : 0u);
    gl.glDispatchCompute(1u, 1u, 1u);
    gl.glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    gl.glUseProgram(gl.program);

    // Entries this load wrote: GPU-only when read from GPU-drawn memory, else the CPU palette has them too.
    const bool sixteen = cpsm == 2u || cpsm == 10u;
    const uint32_t entryCount = fourBit ? 16u : 256u;
    const uint32_t destBase = (csa & (sixteen ? 0x1Fu : 0x0Fu)) << 4u;
    const bool suffix = csm == 0u && !sixteen && !fourBit;
    for (uint32_t e = suffix ? destBase : 0u; e < entryCount; ++e)
    {
        const uint32_t dest = (suffix ? e : destBase + e) & (sixteen ? 0x1FFu : 0x0FFu);
        for (uint32_t d : {dest, dest + 256u})
        {
            if (d >= 512u || (sixteen && d != dest))
                continue;
            if (fromGpu)
                m_clutOwned[d >> 6] |= 1ull << (d & 63u);
            else
                m_clutOwned[d >> 6] &= ~(1ull << (d & 63u));
        }
    }
}
