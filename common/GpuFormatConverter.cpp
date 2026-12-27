#define LOG_TAG "GpuFormatConverter"

#include <v4l2_codec2/common/GpuFormatConverter.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <drm/drm_fourcc.h>
#include <sys/stat.h>
#include <utils/Log.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <tuple>
#include <vector>

#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif

#ifdef __LP64__
#define MESA_EGL_PATH "/vendor/lib64/egl/libEGL_mesa.so"
#define MESA_GLES_PATH "/vendor/lib64/egl/libGLESv2_mesa.so"
#else
#define MESA_EGL_PATH "/vendor/lib/egl/libEGL_mesa.so"
#define MESA_GLES_PATH "/vendor/lib/egl/libGLESv2_mesa.so"
#endif

namespace android {

namespace {

#define MESA_GL_FUNCS(X)                                                                       \
    X(eglGetProcAddress) X(eglGetDisplay) X(eglInitialize) X(eglQueryString) X(eglBindAPI)     \
    X(eglChooseConfig) X(eglCreateContext) X(eglCreatePbufferSurface) X(eglMakeCurrent)        \
    X(eglGetCurrentContext) X(eglGetError) X(eglDestroySurface) X(eglDestroyContext)           \
    X(glCreateShader) X(glShaderSource) X(glCompileShader) X(glGetShaderiv)                    \
    X(glGetShaderInfoLog) X(glDeleteShader) X(glCreateProgram) X(glAttachShader)               \
    X(glBindAttribLocation) X(glLinkProgram) X(glGetProgramiv) X(glDeleteProgram)              \
    X(glGetUniformLocation) X(glUseProgram) X(glUniform1i) X(glUniform2f) X(glDrawBuffers)     \
    X(glGenTextures)                                                                           \
    X(glBindTexture) X(glTexParameteri) X(glDeleteTextures) X(glGenFramebuffers)               \
    X(glDeleteFramebuffers) X(glBindFramebuffer) X(glFramebufferTexture2D)                     \
    X(glCheckFramebufferStatus) X(glViewport) X(glVertexAttribPointer)                         \
    X(glEnableVertexAttribArray) X(glDrawArrays) X(glFinish) X(glGetError) X(glDisable)

#define MESA_DECL(f) decltype(&::f) p_##f = nullptr;
MESA_GL_FUNCS(MESA_DECL)
#undef MESA_DECL
PFNEGLGETPLATFORMDISPLAYEXTPROC p_eglGetPlatformDisplayEXT = nullptr;

bool loadMesa() {
    static bool loaded = false;
    if (loaded) return true;
    void* egl = dlopen(MESA_EGL_PATH, RTLD_NOW | RTLD_LOCAL);
    void* gles = dlopen(MESA_GLES_PATH, RTLD_NOW | RTLD_LOCAL);
    if (!egl || !gles) {
        ALOGE("cannot load Mesa: %s", dlerror());
        return false;
    }
#define MESA_LOAD(f)                                                                     \
    p_##f = reinterpret_cast<decltype(p_##f)>(dlsym(#f[0] == 'e' ? egl : gles, #f));     \
    if (!p_##f) {                                                                        \
        ALOGE("missing %s", #f);                                                         \
        return false;                                                                    \
    }
    MESA_GL_FUNCS(MESA_LOAD)
#undef MESA_LOAD
    p_eglGetPlatformDisplayEXT = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
            p_eglGetProcAddress("eglGetPlatformDisplayEXT"));
    loaded = true;
    return true;
}

#define eglGetProcAddress p_eglGetProcAddress
#define eglGetDisplay p_eglGetDisplay
#define eglInitialize p_eglInitialize
#define eglQueryString p_eglQueryString
#define eglBindAPI p_eglBindAPI
#define eglChooseConfig p_eglChooseConfig
#define eglCreateContext p_eglCreateContext
#define eglCreatePbufferSurface p_eglCreatePbufferSurface
#define eglMakeCurrent p_eglMakeCurrent
#define eglGetCurrentContext p_eglGetCurrentContext
#define eglGetError p_eglGetError
#define eglDestroySurface p_eglDestroySurface
#define eglDestroyContext p_eglDestroyContext
#define glCreateShader p_glCreateShader
#define glShaderSource p_glShaderSource
#define glCompileShader p_glCompileShader
#define glGetShaderiv p_glGetShaderiv
#define glGetShaderInfoLog p_glGetShaderInfoLog
#define glDeleteShader p_glDeleteShader
#define glCreateProgram p_glCreateProgram
#define glAttachShader p_glAttachShader
#define glBindAttribLocation p_glBindAttribLocation
#define glLinkProgram p_glLinkProgram
#define glGetProgramiv p_glGetProgramiv
#define glDeleteProgram p_glDeleteProgram
#define glGetUniformLocation p_glGetUniformLocation
#define glUseProgram p_glUseProgram
#define glUniform1i p_glUniform1i
#define glUniform2f p_glUniform2f
#define glDrawBuffers p_glDrawBuffers
#define glGenTextures p_glGenTextures
#define glBindTexture p_glBindTexture
#define glTexParameteri p_glTexParameteri
#define glDeleteTextures p_glDeleteTextures
#define glGenFramebuffers p_glGenFramebuffers
#define glDeleteFramebuffers p_glDeleteFramebuffers
#define glBindFramebuffer p_glBindFramebuffer
#define glFramebufferTexture2D p_glFramebufferTexture2D
#define glCheckFramebufferStatus p_glCheckFramebufferStatus
#define glViewport p_glViewport
#define glVertexAttribPointer p_glVertexAttribPointer
#define glEnableVertexAttribArray p_glEnableVertexAttribArray
#define glDrawArrays p_glDrawArrays
#define glFinish p_glFinish
#define glGetError p_glGetError
#define glDisable p_glDisable

constexpr int kFds = 0;
constexpr int kStrides = 5;
constexpr int kOffsets = 9;
constexpr int kWidth = 18;
constexpr int kHeight = 19;
constexpr int kFormat = 20;
constexpr int kModLo = 22;
constexpr int kModHi = 23;
constexpr int kMagic = 26;
constexpr uint32_t kCrosMagic = 0xabcddcba;

bool isCros(const native_handle_t* h) {
    return h && h->numFds >= 1 && h->numFds + h->numInts > kMagic &&
           static_cast<uint32_t>(h->data[kMagic]) == kCrosMagic;
}

int planeFd(const native_handle_t* h, int plane) {
    return h->data[kFds + std::min(plane, h->numFds - 1)];
}

const char* kVs =
        "attribute vec2 aPos;\n"
        "uniform vec2 uScale;\n"
        "varying vec2 vUv;\n"
        "void main() {\n"
        "  vUv = (aPos * 0.5 + 0.5) * uScale;\n"
        "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
        "}\n";

const char* kFsY =
        "precision highp float;\n"
        "uniform sampler2D uTex;\n"
        "varying vec2 vUv;\n"
        "void main() {\n"
        "  vec3 c = texture2D(uTex, vUv).rgb;\n"
        "  gl_FragColor = vec4(dot(c, vec3(0.2578, 0.5039, 0.0977)) + 0.0625, 0.0, 0.0, 1.0);\n"
        "}\n";

const char* kFsUV =
        "precision highp float;\n"
        "uniform sampler2D uTex;\n"
        "varying vec2 vUv;\n"
        "void main() {\n"
        "  vec3 c = texture2D(uTex, vUv).rgb;\n"
        "  float u = dot(c, vec3(-0.1484, -0.2891, 0.4375)) + 0.5;\n"
        "  float v = dot(c, vec3(0.4375, -0.3672, -0.0703)) + 0.5;\n"
        "  gl_FragColor = vec4(u, v, 0.0, 1.0);\n"
        "}\n";

const char* kVsOnce =
        "#version 300 es\n"
        "layout(location = 0) in vec2 aPos;\n"
        "void main() { gl_Position = vec4(aPos, 0.0, 1.0); }\n";

const char* kFsOnce =
        "#version 300 es\n"
        "precision highp float;\n"
        "uniform highp sampler2D uTex;\n"
        "layout(location = 0) out vec4 oY0;\n"
        "layout(location = 1) out vec4 oY1;\n"
        "layout(location = 2) out vec4 oUV;\n"
        "const vec3 ky = vec3(0.2578, 0.5039, 0.0977);\n"
        "const vec3 ku = vec3(-0.1484, -0.2891, 0.4375);\n"
        "const vec3 kv = vec3(0.4375, -0.3672, -0.0703);\n"
        "void main() {\n"
        "  ivec2 p = ivec2(gl_FragCoord.xy) * ivec2(4, 2);\n"
        "  vec3 a = texelFetch(uTex, p, 0).rgb;\n"
        "  vec3 b = texelFetch(uTex, p + ivec2(1, 0), 0).rgb;\n"
        "  vec3 c = texelFetch(uTex, p + ivec2(2, 0), 0).rgb;\n"
        "  vec3 d = texelFetch(uTex, p + ivec2(3, 0), 0).rgb;\n"
        "  vec3 e = texelFetch(uTex, p + ivec2(0, 1), 0).rgb;\n"
        "  vec3 f = texelFetch(uTex, p + ivec2(1, 1), 0).rgb;\n"
        "  vec3 g = texelFetch(uTex, p + ivec2(2, 1), 0).rgb;\n"
        "  vec3 h = texelFetch(uTex, p + ivec2(3, 1), 0).rgb;\n"
        "  oY0 = vec4(dot(a, ky), dot(b, ky), dot(c, ky), dot(d, ky)) + 0.0625;\n"
        "  oY1 = vec4(dot(e, ky), dot(f, ky), dot(g, ky), dot(h, ky)) + 0.0625;\n"
        "  vec3 l = (a + b + e + f) * 0.25;\n"
        "  vec3 m = (c + d + g + h) * 0.25;\n"
        "  oUV = vec4(dot(l, ku), dot(l, kv), dot(m, ku), dot(m, kv)) + 0.5;\n"
        "}\n";

bool isRgbFourcc(uint32_t f) {
    return f == DRM_FORMAT_ABGR8888 || f == DRM_FORMAT_XBGR8888 || f == DRM_FORMAT_ARGB8888 ||
           f == DRM_FORMAT_XRGB8888;
}

GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        ALOGE("shader compile failed: %s", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint link(const char* fs, const char* vs = kVs) {
    GLuint v = compile(GL_VERTEX_SHADER, vs);
    GLuint f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aPos");
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        ALOGE("program link failed");
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

}

struct GpuFormatConverter::Impl {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC imageTargetTexture = nullptr;
    GLuint progY = 0, progUV = 0, progOnce = 0, fbo = 0;
    GLint scaleY = -1, scaleUV = -1;

    using Key = std::tuple<uint64_t, uint32_t, uint32_t, uint32_t, int, int>;
    struct Cached {
        EGLImageKHR img;
        GLuint tex;
        uint64_t used;
    };
    static constexpr size_t kMaxCached = 24;
    std::map<Key, Cached> cache;
    uint64_t tick = 0;

    void dropCache() {
        for (auto& e : cache) {
            glDeleteTextures(1, &e.second.tex);
            destroyImage(dpy, e.second.img);
        }
        cache.clear();
    }

    GLuint texFor(int fd, uint32_t offset, uint32_t pitch, uint32_t fourcc, int w, int hgt,
                  uint64_t mod = DRM_FORMAT_MOD_LINEAR) {
        struct stat st;
        if (fstat(fd, &st) != 0) return 0;
        const Key key{static_cast<uint64_t>(st.st_ino), offset, pitch, fourcc, w, hgt};
        auto it = cache.find(key);
        if (it != cache.end()) {
            it->second.used = ++tick;
            return it->second.tex;
        }
        EGLImageKHR img = importFd(fd, offset, pitch, fourcc, w, hgt, mod);
        if (img == EGL_NO_IMAGE_KHR) return 0;
        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        imageTargetTexture(GL_TEXTURE_2D, img);
        if (cache.size() >= kMaxCached) {
            auto oldest = cache.begin();
            for (auto e = cache.begin(); e != cache.end(); ++e)
                if (e->second.used < oldest->second.used) oldest = e;
            glDeleteTextures(1, &oldest->second.tex);
            destroyImage(dpy, oldest->second.img);
            cache.erase(oldest);
        }
        cache[key] = {img, tex, ++tick};
        return tex;
    }

    GLuint texFor(const native_handle_t* h, int plane, uint32_t fourcc, int w, int hgt) {
        uint64_t mod = static_cast<uint32_t>(h->data[kModLo]) |
                       (static_cast<uint64_t>(static_cast<uint32_t>(h->data[kModHi])) << 32);
        return texFor(planeFd(h, plane), h->data[kOffsets + plane], h->data[kStrides + plane],
                      fourcc, w, hgt, mod);
    }

    ~Impl() {
        if (dpy == EGL_NO_DISPLAY) return;
        if (ctx != EGL_NO_CONTEXT && eglMakeCurrent(dpy, surf, surf, ctx)) {
            dropCache();
            if (fbo) glDeleteFramebuffers(1, &fbo);
            if (progY) glDeleteProgram(progY);
            if (progUV) glDeleteProgram(progUV);
            if (progOnce) glDeleteProgram(progOnce);
        }
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
        if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
    }

    bool init() {
        if (!loadMesa()) return false;
        if (p_eglGetPlatformDisplayEXT)
            dpy = p_eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY,
                                             nullptr);
        if (dpy == EGL_NO_DISPLAY) dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, nullptr, nullptr)) {
            ALOGE("eglInitialize failed: 0x%x", eglGetError());
            dpy = EGL_NO_DISPLAY;
            return false;
        }
        const char* ext = eglQueryString(dpy, EGL_EXTENSIONS);
        if (!ext || !strstr(ext, "EGL_EXT_image_dma_buf_import")) {
            ALOGE("EGL_EXT_image_dma_buf_import missing");
            return false;
        }
        eglBindAPI(EGL_OPENGL_ES_API);
        const EGLint cfgAttrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE,
                                   EGL_PBUFFER_BIT,     EGL_RED_SIZE,        8,
                                   EGL_NONE};
        EGLConfig cfg;
        EGLint n = 0;
        if (!eglChooseConfig(dpy, cfgAttrs, &cfg, 1, &n) || n < 1) {
            ALOGE("eglChooseConfig failed: 0x%x", eglGetError());
            return false;
        }
        const EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctxAttrs);
        if (ctx == EGL_NO_CONTEXT) {
            ALOGE("eglCreateContext failed: 0x%x", eglGetError());
            return false;
        }
        if (!strstr(ext, "EGL_KHR_surfaceless_context")) {
            const EGLint pbAttrs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
            surf = eglCreatePbufferSurface(dpy, cfg, pbAttrs);
            if (surf == EGL_NO_SURFACE) {
                ALOGE("eglCreatePbufferSurface failed: 0x%x", eglGetError());
                return false;
            }
        }
        if (!makeCurrent()) return false;

        createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
                eglGetProcAddress("eglCreateImageKHR"));
        destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
                eglGetProcAddress("eglDestroyImageKHR"));
        imageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
                eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        if (!createImage || !destroyImage || !imageTargetTexture) {
            ALOGE("EGLImage entry points missing");
            return false;
        }

        progY = link(kFsY);
        progUV = link(kFsUV);
        progOnce = link(kFsOnce, kVsOnce);
        if (!progY || !progUV || !progOnce) return false;
        glUseProgram(progOnce);
        glUniform1i(glGetUniformLocation(progOnce, "uTex"), 0);
        const GLuint progs[] = {progY, progUV};
        GLint* scales[] = {&scaleY, &scaleUV};
        for (int i = 0; i < 2; i++) {
            *scales[i] = glGetUniformLocation(progs[i], "uScale");
            glUseProgram(progs[i]);
            glUniform1i(glGetUniformLocation(progs[i], "uTex"), 0);
        }

        glGenFramebuffers(1, &fbo);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_DITHER);
        return glGetError() == GL_NO_ERROR;
    }

    bool makeCurrent() {
        if (eglGetCurrentContext() == ctx) return true;
        if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
            ALOGE("eglMakeCurrent failed: 0x%x", eglGetError());
            return false;
        }
        return true;
    }

    EGLImageKHR importFd(int fd, uint32_t offset, uint32_t pitch, uint32_t fourcc, int w, int hgt,
                         uint64_t mod = DRM_FORMAT_MOD_LINEAR) {
        std::vector<EGLint> a = {EGL_WIDTH,
                                 w,
                                 EGL_HEIGHT,
                                 hgt,
                                 EGL_LINUX_DRM_FOURCC_EXT,
                                 static_cast<EGLint>(fourcc),
                                 EGL_DMA_BUF_PLANE0_FD_EXT,
                                 fd,
                                 EGL_DMA_BUF_PLANE0_OFFSET_EXT,
                                 static_cast<EGLint>(offset),
                                 EGL_DMA_BUF_PLANE0_PITCH_EXT,
                                 static_cast<EGLint>(pitch)};
        if (mod != DRM_FORMAT_MOD_LINEAR && mod != DRM_FORMAT_MOD_INVALID) {
            a.insert(a.end(), {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, static_cast<EGLint>(mod),
                               EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
                               static_cast<EGLint>(mod >> 32)});
        }
        a.push_back(EGL_NONE);
        EGLImageKHR img = createImage(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, a.data());
        if (img == EGL_NO_IMAGE_KHR)
            ALOGE("dma-buf import failed (fourcc 0x%x %dx%d): 0x%x", fourcc, w, hgt, eglGetError());
        return img;
    }

    bool passOnce(GLuint src, const GLuint (&dst)[3], int w, int h) {
        static const GLenum kBufs[] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1,
                                       GL_COLOR_ATTACHMENT2};
        for (int i = 0; i < 3; i++)
            glFramebufferTexture2D(GL_FRAMEBUFFER, kBufs[i], GL_TEXTURE_2D, dst[i], 0);
        glDrawBuffers(3, kBufs);
        const GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st == GL_FRAMEBUFFER_COMPLETE) {
            static const GLfloat tri[] = {-1.f, -1.f, 3.f, -1.f, -1.f, 3.f};
            glBindTexture(GL_TEXTURE_2D, src);
            glViewport(0, 0, w, h);
            glUseProgram(progOnce);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, tri);
            glEnableVertexAttribArray(0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        } else {
            ALOGE("framebuffer incomplete: 0x%x", st);
        }
        for (int i = 1; i < 3; i++)
            glFramebufferTexture2D(GL_FRAMEBUFFER, kBufs[i], GL_TEXTURE_2D, 0, 0);
        glDrawBuffers(1, kBufs);
        return st == GL_FRAMEBUFFER_COMPLETE;
    }

    bool pass(GLuint prog, GLint scaleLoc, GLuint src, GLuint target, int w, int h, float sx,
              float sy) {
        glBindTexture(GL_TEXTURE_2D, src);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st != GL_FRAMEBUFFER_COMPLETE) {
            ALOGE("framebuffer incomplete: 0x%x", st);
            return false;
        }
        static const GLfloat quad[] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
        glViewport(0, 0, w, h);
        glUseProgram(prog);
        glUniform2f(scaleLoc, sx, sy);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
        glEnableVertexAttribArray(0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        return true;
    }
};

std::unique_ptr<GpuFormatConverter> GpuFormatConverter::create() {
    std::unique_ptr<GpuFormatConverter> c(new GpuFormatConverter);
    c->mImpl.reset(new Impl);
    if (!c->mImpl->init()) {
        ALOGW("GPU conversion unavailable, using CPU path");
        return nullptr;
    }
    ALOGI("GPU RGBA->NV12 conversion enabled");
    return c;
}

GpuFormatConverter::GpuFormatConverter() = default;
GpuFormatConverter::~GpuFormatConverter() = default;

bool GpuFormatConverter::convertRGBAToNV12(const native_handle_t* src, const native_handle_t* dst,
                                           int width, int height) {
    if (!isCros(dst)) return false;
    return convert(src, planeFd(dst, 0), dst->data[kOffsets], dst->data[kStrides],
                   planeFd(dst, 1), dst->data[kOffsets + 1], dst->data[kStrides + 1], width, height);
}

bool GpuFormatConverter::convert(const native_handle_t* src, int yFd, uint32_t yOffset,
                                 uint32_t yStride, int uvFd, uint32_t uvOffset, uint32_t uvStride,
                                 int width, int height) {
    if (!isCros(src)) return false;
    Impl& d = *mImpl;
    if (!d.makeCurrent()) return false;

    const int srcW = src->data[kWidth];
    const int srcH = src->data[kHeight];
    const uint32_t srcFmt = static_cast<uint32_t>(src->data[kFormat]);
    if (srcW < width || srcH < height || ((width | height) & 1)) return false;
    if (!isRgbFourcc(srcFmt)) {
        ALOGW("unsupported source fourcc 0x%x", srcFmt);
        return false;
    }

    const GLuint in = d.texFor(src, 0, srcFmt, srcW, srcH);
    const bool once = !((width | yStride | uvStride) & 3);
    GLuint y = 0, uv = 0, dst[3] = {};
    if (once) {
        const int w = width / 4, h = height / 2;
        dst[0] = d.texFor(yFd, yOffset, yStride * 2, DRM_FORMAT_ABGR8888, w, h);
        dst[1] = d.texFor(yFd, yOffset + yStride, yStride * 2, DRM_FORMAT_ABGR8888, w, h);
        dst[2] = d.texFor(uvFd, uvOffset, uvStride, DRM_FORMAT_ABGR8888, w, h);
    } else {
        y = d.texFor(yFd, yOffset, yStride, DRM_FORMAT_R8, width, height);
        uv = d.texFor(uvFd, uvOffset, uvStride, DRM_FORMAT_GR88, width / 2, height / 2);
    }
    bool ok = in && (once ? dst[0] && dst[1] && dst[2] : y && uv);
    if (ok) {
        glBindFramebuffer(GL_FRAMEBUFFER, d.fbo);
        if (once) {
            ok = d.passOnce(in, dst, width / 4, height / 2);
        } else {
            const float sx = static_cast<float>(width) / srcW;
            const float sy = static_cast<float>(height) / srcH;
            ok = d.pass(d.progY, d.scaleY, in, y, width, height, sx, sy) &&
                 d.pass(d.progUV, d.scaleUV, in, uv, width / 2, height / 2, sx, sy);
        }
        glFinish();
        GLenum err = glGetError();
        if (err != GL_NO_ERROR) {
            ALOGE("GL error 0x%x", err);
            ok = false;
        }
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    if (!ok) d.dropCache();
    return ok;
}

}
