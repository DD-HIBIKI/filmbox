#include "fb_film_gpu.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define FB_GPU_NEON 1
#else
#define FB_GPU_NEON 0
#endif

namespace fb {

namespace {

// Explicit extension constants (ES2 headers vary across distros).
constexpr GLenum kPixelPackBufferNV = 0x88EB;
constexpr GLenum kUnpackRowLengthExt = 0x0CF2;
constexpr GLenum kBgraExt = 0x80E1;
constexpr GLbitfield kMapReadBitExt = 0x0001;
constexpr GLenum kSyncGpuCommandsCompleteApple = 0x9117;
constexpr GLbitfield kSyncFlushCommandsBitApple = 0x00000001;
constexpr uint64_t kTimeoutIgnoredApple = 0xFFFFFFFFFFFFFFFFull;
constexpr EGLenum kPlatformSurfacelessMesa = 0x31DD;

// GBM / DRM / EGL DMA-BUF constants (no libgbm-dev header needed; loaded via dlopen).
constexpr uint32_t kDrmFourccAbgr8888 = 0x34324241u;  // [R, G, B, A] bytes in little-endian memory
constexpr uint32_t kGbmBoUseRendering = (1u << 2);
constexpr uint32_t kGbmBoUseLinear = (1u << 4);
constexpr EGLenum kEglLinuxDmaBufExt = 0x3270;
constexpr EGLint kEglLinuxDrmFourccExt = 0x3271;
constexpr EGLint kEglDmaBufPlane0FdExt = 0x3272;
constexpr EGLint kEglDmaBufPlane0OffsetExt = 0x3273;
constexpr EGLint kEglDmaBufPlane0PitchExt = 0x3274;

using PfnMapBufferRangeExt = void *(*)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
using PfnUnmapBufferOes = GLboolean (*)(GLenum);
using PfnFenceSyncApple = GLsync (*)(GLenum, GLbitfield);
using PfnClientWaitSyncApple = GLenum (*)(GLsync, GLbitfield, GLuint64);
using PfnDeleteSyncApple = void (*)(GLsync);
using PfnGetPlatformDisplayExt = EGLDisplay (*)(EGLenum, void *, const EGLint *);
using PfnCreateImageKhr = EGLImageKHR (*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
using PfnDestroyImageKhr = EGLBoolean (*)(EGLDisplay, EGLImageKHR);
using PfnImageTargetTex2DOes = void (*)(GLenum, GLeglImageOES);

using PfnGbmCreateDevice = void *(*)(int);
using PfnGbmDestroyDevice = void (*)(void *);
using PfnGbmBoCreate = void *(*)(void *, uint32_t, uint32_t, uint32_t, uint32_t);
using PfnGbmBoDestroy = void (*)(void *);
using PfnGbmBoGetFd = int (*)(void *);
using PfnGbmBoGetStride = uint32_t (*)(void *);

constexpr const char *kVertexShader = R"(#version 100
attribute vec2 pos;
varying vec2 vUv;
void main() {
    vUv = pos * 0.5 + 0.5;
    gl_Position = vec4(pos, 0.0, 1.0);
}
)";

// Sample the same periodic monochrome grain as the CPU in full-image coordinates.
constexpr const char *kFragmentShader = R"(#version 100
precision highp float;
varying vec2 vUv;
uniform sampler2D tex;
uniform sampler2D lut;
uniform sampler2D glow;
uniform sampler2D grainTex;
uniform vec2 blockSize;
uniform vec2 blockOrigin;
uniform vec2 imgSize;
uniform float n;
uniform float grainAmp;
uniform float glowMix;
uniform vec4 colourFix;
uniform vec2 uvScale;

void main() {
    vec2 uv = vUv * uvScale;
    vec3 c = texture2D(tex, uv).rgb;
    c = clamp(c * colourFix.rgb, 0.0, 1.0);
    c.g = min(1.0, c.g + max(0.0, c.b - c.g) * colourFix.w);

    float b = clamp(c.b, 0.0, 1.0) * (n - 1.0);
    float b0 = floor(b);
    float b1 = min(n - 1.0, b0 + 1.0);
    float mb = b - b0;
    vec2 rg = vec2(c.r * (n - 1.0) + 0.5, c.g * (n - 1.0) + 0.5);
    vec3 s0 = texture2D(lut, vec2((b0 * n + rg.x) / (n * n), rg.y / n)).rgb;
    vec3 s1 = texture2D(lut, vec2((b1 * n + rg.x) / (n * n), rg.y / n)).rgb;
    vec3 col = mix(s0, s1, mb);

    if (glowMix > 0.0) {
        vec2 g = (blockOrigin + vUv * blockSize) / imgSize;
        vec3 gl = texture2D(glow, g).rgb * glowMix;
        col = 1.0 - (1.0 - col) * (1.0 - gl);
    }

    if (grainAmp > 0.0) {
        vec2 p = blockOrigin + vUv * blockSize;
        vec2 q = mod(floor(p), 251.0);
        float sampleQ7 = texture2D(grainTex, (q + 0.5) / 251.0).r * 255.0 - 127.0;
        float n1 = sampleQ7 / 127.0;
        float luma = dot(col, vec3(0.299, 0.587, 0.114));
        float toe = 0.18 + 0.82 * smoothstep(0.0, 0.18, luma);
        float hi = clamp(1.35 - luma * 1.45, 0.10, 1.0);
        col += n1 * grainAmp * (toe * hi);
    }
    gl_FragColor = vec4(clamp(col, 0.0, 1.0), 1.0);
}
)";

bool has_extension(const char *exts, std::string_view needle) {
    if (!exts) return false;
    std::string_view sv(exts);
    size_t pos = 0;
    while (pos < sv.size()) {
        size_t sp = sv.find(' ', pos);
        if (sp == std::string_view::npos) sp = sv.size();
        if (sv.substr(pos, sp - pos) == needle) return true;
        pos = sp + 1;
    }
    return false;
}

GLuint compile_shader(GLenum kind, const char *src) {
    GLuint s = glCreateShader(kind);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024]{};
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        glDeleteShader(s);
        throw std::runtime_error(std::string("GLES2 shader compile failed: ") + log);
    }
    return s;
}

void dma_sync(int fd, uint64_t flags) noexcept {
    dma_buf_sync s{flags};
    while (::ioctl(fd, DMA_BUF_IOCTL_SYNC, &s) < 0 && (errno == EINTR || errno == EAGAIN)) {}
}

// Fast RGBA or BGRA -> tightly-packed RGB row unpack (ARM64 NEON 16px/iter).
void unpack_4ch_to_rgb_row(const uint8_t *src4, uint8_t *dst3, uint32_t cols, bool bgra) noexcept {
    uint32_t x = 0;
#if FB_GPU_NEON
    for (; x + 16 <= cols; x += 16) {
        uint8x16x4_t v = vld4q_u8(src4 + x * 4u);
        uint8x16x3_t out;
        if (bgra) {
            out.val[0] = v.val[2];
            out.val[1] = v.val[1];
            out.val[2] = v.val[0];
        } else {
            out.val[0] = v.val[0];
            out.val[1] = v.val[1];
            out.val[2] = v.val[2];
        }
        vst3q_u8(dst3 + x * 3u, out);
    }
#endif
    if (bgra) {
        for (; x < cols; ++x) {
            dst3[x * 3 + 0] = src4[x * 4 + 2];
            dst3[x * 3 + 1] = src4[x * 4 + 1];
            dst3[x * 3 + 2] = src4[x * 4 + 0];
        }
    } else {
        for (; x < cols; ++x) {
            dst3[x * 3 + 0] = src4[x * 4 + 0];
            dst3[x * 3 + 1] = src4[x * 4 + 1];
            dst3[x * 3 + 2] = src4[x * 4 + 2];
        }
    }
}

// Fast RGB -> RGBA tile pack (ARM64 NEON 16px/iter).
void pack_rgb_to_rgba_row(const uint8_t *src3, uint8_t *dst4, uint32_t cols) noexcept {
    uint32_t x = 0;
#if FB_GPU_NEON
    const uint8x16_t ff = vdupq_n_u8(255);
    for (; x + 16 <= cols; x += 16) {
        uint8x16x3_t v = vld3q_u8(src3 + x * 3u);
        uint8x16x4_t out;
        out.val[0] = v.val[0];
        out.val[1] = v.val[1];
        out.val[2] = v.val[2];
        out.val[3] = ff;
        vst4q_u8(dst4 + x * 4u, out);
    }
#endif
    for (; x < cols; ++x) {
        dst4[x * 4 + 0] = src3[x * 3 + 0];
        dst4[x * 4 + 1] = src3[x * 3 + 1];
        dst4[x * 4 + 2] = src3[x * 3 + 2];
        dst4[x * 4 + 3] = 255;
    }
}

struct LinearBoSlot {
    void *bo = nullptr;
    int dmabuf_fd = -1;
    uint32_t stride = 0;
    size_t map_len = 0;
    uint8_t *mapped = nullptr;
    EGLImageKHR egl_img = EGL_NO_IMAGE_KHR;
};

}  // namespace

struct GpuFilmRenderer::Impl {
    int drm_fd = -1;
    void *gbm_lib = nullptr;
    void *gbm_dev = nullptr;
    PfnGbmDestroyDevice fn_gbm_destroy_dev = nullptr;
    PfnGbmBoCreate fn_gbm_bo_create = nullptr;
    PfnGbmBoDestroy fn_gbm_bo_destroy = nullptr;
    PfnGbmBoGetFd fn_gbm_bo_get_fd = nullptr;
    PfnGbmBoGetStride fn_gbm_bo_get_stride = nullptr;

    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    std::thread::id owner_tid{};
    bool initialized = false;

    std::string renderer;
    int max_tex = 2048;
    int tile = 512;
    GpuFilmOptions opts{};
    GpuReadMode active_mode = GpuReadMode::Sync;
    bool using_zero_copy_src = false;

    bool has_pbo = false;
    bool has_map_range = false;
    bool has_sync = false;
    bool has_bgra_read = false;
    bool has_unpack_row_length = false;
    bool has_egl_image = false;

    PfnMapBufferRangeExt fn_map_range = nullptr;
    PfnUnmapBufferOes fn_unmap = nullptr;
    PfnFenceSyncApple fn_fence_sync = nullptr;
    PfnClientWaitSyncApple fn_wait_sync = nullptr;
    PfnDeleteSyncApple fn_delete_sync = nullptr;
    PfnCreateImageKhr fn_create_image = nullptr;
    PfnDestroyImageKhr fn_destroy_image = nullptr;
    PfnImageTargetTex2DOes fn_image_target_tex = nullptr;

    GLuint prog = 0;
    GLuint src_tex[2]{0, 0};
    GLuint dst_tex[2]{0, 0};
    GLuint fbo[2]{0, 0};
    GLuint lut_tex = 0;
    GLuint glow_tex = 0;
    GLuint grain_tex = 0;
    GLuint pbos[2]{0, 0};
    LinearBoSlot src_bo[2]{};
    LinearBoSlot dst_bo[2]{};

    int lut_alloc_w = 0, lut_alloc_h = 0;
    std::string lut_cache_path;
    int lut_cache_size = 0;
    int glow_alloc_w = 0, glow_alloc_h = 0;

    GLint pos_loc = -1;
    GLint u_tex = -1, u_lut = -1, u_glow = -1;
    GLint u_block_size = -1, u_block_origin = -1, u_img_size = -1;
    GLint u_n = -1, u_grain_amp = -1, u_glow_mix = -1, u_colour_fix = -1, u_uv_scale = -1;

    std::vector<uint8_t> upload_scratch;
    std::vector<uint8_t> read_scratch;

    struct ContextGuard {
        Impl *self;
        explicit ContextGuard(Impl *s) : self(s) {
            if (!eglMakeCurrent(self->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, self->ctx)) {
                throw std::runtime_error("eglMakeCurrent failed");
            }
        }
        ~ContextGuard() {
            eglMakeCurrent(self->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
    };

    void destroy_bo_slot(LinearBoSlot &slot) noexcept {
        if (slot.mapped && slot.mapped != MAP_FAILED) {
            ::munmap(slot.mapped, slot.map_len);
            slot.mapped = nullptr;
        }
        if (slot.egl_img != EGL_NO_IMAGE_KHR && fn_destroy_image && dpy != EGL_NO_DISPLAY) {
            fn_destroy_image(dpy, slot.egl_img);
            slot.egl_img = EGL_NO_IMAGE_KHR;
        }
        if (slot.dmabuf_fd >= 0) {
            ::close(slot.dmabuf_fd);
            slot.dmabuf_fd = -1;
        }
        if (slot.bo && fn_gbm_bo_destroy) {
            fn_gbm_bo_destroy(slot.bo);
            slot.bo = nullptr;
        }
        slot.stride = 0;
        slot.map_len = 0;
    }

    bool alloc_linear_bo_tex(LinearBoSlot &slot, GLuint tex, uint32_t w, uint32_t h, int mmap_prot) {
        if (!gbm_dev || !fn_gbm_bo_create || !fn_create_image || !fn_image_target_tex) return false;
        slot.bo = fn_gbm_bo_create(gbm_dev, w, h, kDrmFourccAbgr8888, kGbmBoUseRendering | kGbmBoUseLinear);
        if (!slot.bo) return false;
        slot.dmabuf_fd = fn_gbm_bo_get_fd(slot.bo);
        slot.stride = fn_gbm_bo_get_stride(slot.bo);
        if (slot.dmabuf_fd < 0 || slot.stride < w * 4u) {
            destroy_bo_slot(slot);
            return false;
        }
        slot.map_len = static_cast<size_t>(slot.stride) * h;
        void *m = ::mmap(nullptr, slot.map_len, mmap_prot, MAP_SHARED, slot.dmabuf_fd, 0);
        if (m == MAP_FAILED) {
            destroy_bo_slot(slot);
            return false;
        }
        slot.mapped = static_cast<uint8_t *>(m);

        const EGLint img_attrs[] = {
            EGL_WIDTH, static_cast<EGLint>(w),
            EGL_HEIGHT, static_cast<EGLint>(h),
            kEglLinuxDrmFourccExt, static_cast<EGLint>(kDrmFourccAbgr8888),
            kEglDmaBufPlane0FdExt, slot.dmabuf_fd,
            kEglDmaBufPlane0OffsetExt, 0,
            kEglDmaBufPlane0PitchExt, static_cast<EGLint>(slot.stride),
            EGL_NONE,
        };
        slot.egl_img = fn_create_image(dpy, EGL_NO_CONTEXT, kEglLinuxDmaBufExt, nullptr, img_attrs);
        if (slot.egl_img == EGL_NO_IMAGE_KHR) {
            destroy_bo_slot(slot);
            return false;
        }
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        fn_image_target_tex(GL_TEXTURE_2D, slot.egl_img);
        return true;
    }

    void upload_lut_locked(const CubeLut &lut) {
        if (lut_tex != 0 && lut_cache_path == lut.path && lut_cache_size == lut.size) {
            return;
        }
        const int w = lut.size * lut.size;
        const int h = lut.size;
        glActiveTexture(GL_TEXTURE1);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        if (has_unpack_row_length) glPixelStorei(kUnpackRowLengthExt, 0);

        if (lut_tex != 0 && lut_alloc_w == w && lut_alloc_h == h) {
            glBindTexture(GL_TEXTURE_2D, lut_tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, lut.atlas_rgb8.data());
        } else {
            // AGENTS.md §2.4: delete & re-gen texture when dimensions change.
            if (lut_tex != 0) glDeleteTextures(1, &lut_tex);
            glGenTextures(1, &lut_tex);
            glBindTexture(GL_TEXTURE_2D, lut_tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, lut.atlas_rgb8.data());
            lut_alloc_w = w;
            lut_alloc_h = h;
        }
        lut_cache_path = lut.path;
        lut_cache_size = lut.size;
    }

    void upload_glow_locked(const RgbImage &glow) {
        const int w = static_cast<int>(glow.w);
        const int h = static_cast<int>(glow.h);
        glActiveTexture(GL_TEXTURE2);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        if (has_unpack_row_length) glPixelStorei(kUnpackRowLengthExt, 0);

        // AGENTS.md §2.5: never skip glow upload via pointer identity (ABA safe).
        if (glow_tex != 0 && glow_alloc_w == w && glow_alloc_h == h) {
            glBindTexture(GL_TEXTURE_2D, glow_tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, glow.pixels.data());
        } else {
            if (glow_tex != 0) glDeleteTextures(1, &glow_tex);
            glGenTextures(1, &glow_tex);
            glBindTexture(GL_TEXTURE_2D, glow_tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, glow.pixels.data());
            glow_alloc_w = w;
            glow_alloc_h = h;
        }
    }

    void cleanup() noexcept {
        if (dpy != EGL_NO_DISPLAY && ctx != EGL_NO_CONTEXT && std::this_thread::get_id() == owner_tid) {
            if (eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
                if (pbos[0] || pbos[1]) {
                    glDeleteBuffers(2, pbos);
                    pbos[0] = pbos[1] = 0;
                }
                if (fbo[0] || fbo[1]) { glDeleteFramebuffers(2, fbo); fbo[0] = fbo[1] = 0; }
                if (src_tex[0] || src_tex[1]) { glDeleteTextures(2, src_tex); src_tex[0] = src_tex[1] = 0; }
                if (dst_tex[0] || dst_tex[1]) { glDeleteTextures(2, dst_tex); dst_tex[0] = dst_tex[1] = 0; }
                if (lut_tex) { glDeleteTextures(1, &lut_tex); lut_tex = 0; }
                if (glow_tex) { glDeleteTextures(1, &glow_tex); glow_tex = 0; }
                if (grain_tex) { glDeleteTextures(1, &grain_tex); grain_tex = 0; }
                if (prog) { glDeleteProgram(prog); prog = 0; }
                eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            }
            for (int s = 0; s < 2; ++s) {
                destroy_bo_slot(src_bo[s]);
                destroy_bo_slot(dst_bo[s]);
            }
            eglDestroyContext(dpy, ctx);
        } else {
            for (int s = 0; s < 2; ++s) {
                destroy_bo_slot(src_bo[s]);
                destroy_bo_slot(dst_bo[s]);
            }
        }
        ctx = EGL_NO_CONTEXT;
        if (dpy != EGL_NO_DISPLAY) {
            eglTerminate(dpy);
            dpy = EGL_NO_DISPLAY;
        }
        if (gbm_dev && fn_gbm_destroy_dev) {
            fn_gbm_destroy_dev(gbm_dev);
            gbm_dev = nullptr;
        }
        if (gbm_lib) {
            ::dlclose(gbm_lib);
            gbm_lib = nullptr;
        }
        if (drm_fd >= 0) {
            ::close(drm_fd);
            drm_fd = -1;
        }
        initialized = false;
    }
};

GpuFilmRenderer::GpuFilmRenderer() : impl_(std::make_unique<Impl>()) {}
GpuFilmRenderer::~GpuFilmRenderer() { shutdown(); }

bool GpuFilmRenderer::init(const GpuFilmOptions &opts, std::string *err_out) {
    shutdown();
    impl_->opts = opts;
    impl_->owner_tid = std::this_thread::get_id();

    auto fail = [&](const std::string &msg) {
        if (err_out) *err_out = msg;
        impl_->cleanup();
        return false;
    };

    try {
        // 1. Prefer DRM render node (/dev/dri/renderD128) via dlopen(libgbm.so.1) so Mesa
        //    always binds hardware VC4 V3D 2.1 and supports zero-copy linear GBM EGLImage FBOs.
        impl_->drm_fd = ::open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
        if (impl_->drm_fd >= 0) {
            impl_->gbm_lib = ::dlopen("libgbm.so.1", RTLD_LAZY | RTLD_LOCAL);
            if (impl_->gbm_lib) {
                auto create_dev = reinterpret_cast<PfnGbmCreateDevice>(::dlsym(impl_->gbm_lib, "gbm_create_device"));
                impl_->fn_gbm_destroy_dev = reinterpret_cast<PfnGbmDestroyDevice>(::dlsym(impl_->gbm_lib, "gbm_device_destroy"));
                impl_->fn_gbm_bo_create = reinterpret_cast<PfnGbmBoCreate>(::dlsym(impl_->gbm_lib, "gbm_bo_create"));
                impl_->fn_gbm_bo_destroy = reinterpret_cast<PfnGbmBoDestroy>(::dlsym(impl_->gbm_lib, "gbm_bo_destroy"));
                impl_->fn_gbm_bo_get_fd = reinterpret_cast<PfnGbmBoGetFd>(::dlsym(impl_->gbm_lib, "gbm_bo_get_fd"));
                impl_->fn_gbm_bo_get_stride = reinterpret_cast<PfnGbmBoGetStride>(::dlsym(impl_->gbm_lib, "gbm_bo_get_stride"));
                if (create_dev && impl_->fn_gbm_destroy_dev) {
                    impl_->gbm_dev = create_dev(impl_->drm_fd);
                    if (impl_->gbm_dev) {
                        impl_->dpy = eglGetDisplay(static_cast<EGLNativeDisplayType>(impl_->gbm_dev));
                    }
                }
            }
        }
        if (impl_->dpy == EGL_NO_DISPLAY) {
            auto get_plat = reinterpret_cast<PfnGetPlatformDisplayExt>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
            if (get_plat) {
                impl_->dpy = get_plat(kPlatformSurfacelessMesa, EGL_DEFAULT_DISPLAY, nullptr);
            }
        }
        if (impl_->dpy == EGL_NO_DISPLAY) {
            ::setenv("EGL_PLATFORM", "surfaceless", 0);
            impl_->dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        }
        if (impl_->dpy == EGL_NO_DISPLAY) {
            return fail("eglGetDisplay failed");
        }

        EGLint maj = 0, minv = 0;
        if (!eglInitialize(impl_->dpy, &maj, &minv)) {
            return fail("eglInitialize failed");
        }
        if (!eglBindAPI(EGL_OPENGL_ES_API)) {
            return fail("eglBindAPI(GLES) failed");
        }

        const char *egl_exts = eglQueryString(impl_->dpy, EGL_EXTENSIONS);
        const bool no_cfg_ctx = has_extension(egl_exts, "EGL_KHR_no_config_context") ||
                                has_extension(egl_exts, "EGL_MESA_configless_context");

        EGLConfig cfg = nullptr;
        if (!no_cfg_ctx) {
            const EGLint cfg_attrs[] = {
                EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                EGL_NONE,
            };
            EGLint ncfg = 0;
            if (!eglChooseConfig(impl_->dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
                const EGLint cfg_attrs2[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
                if (!eglChooseConfig(impl_->dpy, cfg_attrs2, &cfg, 1, &ncfg) || ncfg < 1) {
                    return fail("eglChooseConfig failed");
                }
            }
        }
        const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        impl_->ctx = eglCreateContext(impl_->dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
        if (impl_->ctx == EGL_NO_CONTEXT) {
            return fail("eglCreateContext(GLES2) failed");
        }

        Impl::ContextGuard guard(impl_.get());

        const char *rend = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        impl_->renderer = rend ? rend : "unknown";
        GLint maxt = 2048;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxt);
        impl_->max_tex = maxt > 0 ? maxt : 2048;
        impl_->tile = std::clamp(opts.tile_size, 128, impl_->max_tex);

        const char *exts = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
        impl_->has_pbo = has_extension(exts, "GL_NV_pixel_buffer_object");
        impl_->has_map_range = has_extension(exts, "GL_EXT_map_buffer_range") && has_extension(exts, "GL_OES_mapbuffer");
        impl_->has_sync = has_extension(exts, "GL_APPLE_sync");
        impl_->has_bgra_read = has_extension(exts, "GL_EXT_read_format_bgra");
        impl_->has_unpack_row_length = has_extension(exts, "GL_EXT_unpack_subimage");
        impl_->has_egl_image = has_extension(egl_exts, "EGL_EXT_image_dma_buf_import") &&
                               has_extension(egl_exts, "EGL_KHR_image_base") &&
                               has_extension(exts, "GL_OES_EGL_image") &&
                               impl_->gbm_dev != nullptr && impl_->fn_gbm_bo_create != nullptr;

        if (impl_->has_map_range) {
            impl_->fn_map_range = reinterpret_cast<PfnMapBufferRangeExt>(eglGetProcAddress("glMapBufferRangeEXT"));
            impl_->fn_unmap = reinterpret_cast<PfnUnmapBufferOes>(eglGetProcAddress("glUnmapBufferOES"));
            if (!impl_->fn_map_range || !impl_->fn_unmap) impl_->has_map_range = false;
        }
        if (impl_->has_sync) {
            impl_->fn_fence_sync = reinterpret_cast<PfnFenceSyncApple>(eglGetProcAddress("glFenceSyncAPPLE"));
            impl_->fn_wait_sync = reinterpret_cast<PfnClientWaitSyncApple>(eglGetProcAddress("glClientWaitSyncAPPLE"));
            impl_->fn_delete_sync = reinterpret_cast<PfnDeleteSyncApple>(eglGetProcAddress("glDeleteSyncAPPLE"));
            if (!impl_->fn_fence_sync || !impl_->fn_wait_sync || !impl_->fn_delete_sync) impl_->has_sync = false;
        }
        if (impl_->has_egl_image) {
            impl_->fn_create_image = reinterpret_cast<PfnCreateImageKhr>(eglGetProcAddress("eglCreateImageKHR"));
            impl_->fn_destroy_image = reinterpret_cast<PfnDestroyImageKhr>(eglGetProcAddress("eglDestroyImageKHR"));
            impl_->fn_image_target_tex = reinterpret_cast<PfnImageTargetTex2DOes>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
            if (!impl_->fn_create_image || !impl_->fn_destroy_image || !impl_->fn_image_target_tex) {
                impl_->has_egl_image = false;
            }
        }

        // Compile & link shader program
        GLuint vs = compile_shader(GL_VERTEX_SHADER, kVertexShader);
        GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFragmentShader);
        impl_->prog = glCreateProgram();
        glAttachShader(impl_->prog, vs);
        glAttachShader(impl_->prog, fs);
        glLinkProgram(impl_->prog);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint linked = 0;
        glGetProgramiv(impl_->prog, GL_LINK_STATUS, &linked);
        if (!linked) {
            char log[1024]{};
            glGetProgramInfoLog(impl_->prog, sizeof(log), nullptr, log);
            return fail(std::string("GLES2 link failed: ") + log);
        }

        impl_->pos_loc = glGetAttribLocation(impl_->prog, "pos");
        impl_->u_tex = glGetUniformLocation(impl_->prog, "tex");
        impl_->u_lut = glGetUniformLocation(impl_->prog, "lut");
        impl_->u_glow = glGetUniformLocation(impl_->prog, "glow");
        impl_->u_block_size = glGetUniformLocation(impl_->prog, "blockSize");
        impl_->u_block_origin = glGetUniformLocation(impl_->prog, "blockOrigin");
        impl_->u_img_size = glGetUniformLocation(impl_->prog, "imgSize");
        impl_->u_n = glGetUniformLocation(impl_->prog, "n");
        impl_->u_grain_amp = glGetUniformLocation(impl_->prog, "grainAmp");
        impl_->u_glow_mix = glGetUniformLocation(impl_->prog, "glowMix");
        impl_->u_colour_fix = glGetUniformLocation(impl_->prog, "colourFix");
        impl_->u_uv_scale = glGetUniformLocation(impl_->prog, "uvScale");

        // Decide readback mode
        const bool want_egl_img = (opts.read_mode == GpuReadMode::Auto || opts.read_mode == GpuReadMode::EglImage);
        const bool want_pbo = (opts.read_mode == GpuReadMode::Pbo);
        bool egl_img_ok = false;

        glGenTextures(2, impl_->src_tex);
        glGenTextures(2, impl_->dst_tex);
        glGenFramebuffers(2, impl_->fbo);

        if (want_egl_img && impl_->has_egl_image) {
            egl_img_ok = true;
            for (int s = 0; s < 2; ++s) {
                if (!impl_->alloc_linear_bo_tex(impl_->dst_bo[s], impl_->dst_tex[s],
                                                static_cast<uint32_t>(impl_->tile),
                                                static_cast<uint32_t>(impl_->tile),
                                                PROT_READ)) {
                    egl_img_ok = false;
                    break;
                }
                glBindFramebuffer(GL_FRAMEBUFFER, impl_->fbo[s]);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, impl_->dst_tex[s], 0);
                if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                    egl_img_ok = false;
                    break;
                }
            }
            if (!egl_img_ok) {
                for (int s = 0; s < 2; ++s) impl_->destroy_bo_slot(impl_->dst_bo[s]);
                if (opts.read_mode == GpuReadMode::EglImage) {
                    return fail("linear GBM EGLImage FBO unsupported");
                }
            }
        }

        if (egl_img_ok) {
            impl_->active_mode = GpuReadMode::EglImage;
        } else if ((want_pbo || opts.read_mode == GpuReadMode::Auto) && impl_->has_pbo && impl_->has_map_range) {
            impl_->active_mode = GpuReadMode::Pbo;
        } else {
            impl_->active_mode = GpuReadMode::Sync;
        }

        const int nslots = (impl_->active_mode == GpuReadMode::Sync) ? 1 : 2;
        if (!egl_img_ok) {
            for (int s = 0; s < nslots; ++s) {
                glBindTexture(GL_TEXTURE_2D, impl_->dst_tex[s]);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, impl_->tile, impl_->tile, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                glBindFramebuffer(GL_FRAMEBUFFER, impl_->fbo[s]);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, impl_->dst_tex[s], 0);
                if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                    return fail("GLES2 FBO incomplete");
                }
            }
        }

        // Source textures: optional linear GBM EGLImage (zero glTexSubImage2D) or standard GL texture
        impl_->using_zero_copy_src = false;
        if (opts.zero_copy_src && impl_->has_egl_image) {
            bool ok = true;
            for (int s = 0; s < nslots; ++s) {
                if (!impl_->alloc_linear_bo_tex(impl_->src_bo[s], impl_->src_tex[s],
                                                static_cast<uint32_t>(impl_->tile),
                                                static_cast<uint32_t>(impl_->tile),
                                                PROT_READ | PROT_WRITE)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                impl_->using_zero_copy_src = true;
            } else {
                for (int s = 0; s < 2; ++s) impl_->destroy_bo_slot(impl_->src_bo[s]);
            }
        }
        if (!impl_->using_zero_copy_src) {
            const GLenum src_fmt = opts.upload_rgba ? GL_RGBA : GL_RGB;
            for (int s = 0; s < nslots; ++s) {
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, impl_->src_tex[s]);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glPixelStorei(GL_UNPACK_ALIGNMENT, opts.upload_rgba ? 4 : 1);
                glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(src_fmt),
                             impl_->tile, impl_->tile, 0, src_fmt, GL_UNSIGNED_BYTE, nullptr);
            }
            if (opts.upload_rgba || !impl_->has_unpack_row_length) {
                impl_->upload_scratch.resize(static_cast<size_t>(impl_->tile) * impl_->tile * (opts.upload_rgba ? 4u : 3u));
            }
        }

        const size_t pbo_bytes = static_cast<size_t>(impl_->tile) * impl_->tile * 4u;
        if (impl_->active_mode == GpuReadMode::Pbo) {
            glGenBuffers(2, impl_->pbos);
            for (int i = 0; i < 2; ++i) {
                glBindBuffer(kPixelPackBufferNV, impl_->pbos[i]);
                glBufferData(kPixelPackBufferNV, static_cast<GLsizeiptr>(pbo_bytes), nullptr, GL_DYNAMIC_DRAW);
            }
            glBindBuffer(kPixelPackBufferNV, 0);
        } else if (impl_->active_mode == GpuReadMode::Sync) {
            impl_->read_scratch.resize(pbo_bytes);
        }

        glUseProgram(impl_->prog);
        glUniform1i(impl_->u_tex, 0);
        glUniform1i(impl_->u_lut, 1);
        glUniform1i(impl_->u_glow, 2);
        glUniform1i(glGetUniformLocation(impl_->prog, "grainTex"), 3);

        // GLES2 NPOT textures require clamp-to-edge. Wrap explicitly in the
        // shader and sample texel centers so grain stays aligned across tiles.
        static_assert(kGrainPeriod == 251, "Keep the GLSL grain period in sync");
        const auto &noise = grain_noise_table();
        std::vector<uint8_t> encoded(noise.size());
        for (size_t i = 0; i < noise.size(); ++i) {
            encoded[i] = static_cast<uint8_t>(noise[i] + 127);
        }
        glActiveTexture(GL_TEXTURE3);
        glGenTextures(1, &impl_->grain_tex);
        glBindTexture(GL_TEXTURE_2D, impl_->grain_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, kGrainPeriod, kGrainPeriod,
                     0, GL_LUMINANCE, GL_UNSIGNED_BYTE, encoded.data());
        glActiveTexture(GL_TEXTURE0);

        impl_->initialized = true;
        return true;
    } catch (const std::exception &e) {
        return fail(e.what());
    }
}

bool GpuFilmRenderer::ready() const noexcept { return impl_ && impl_->initialized; }
std::string GpuFilmRenderer::renderer_name() const { return impl_ ? impl_->renderer : ""; }
int GpuFilmRenderer::max_texture_size() const noexcept { return impl_ ? impl_->max_tex : 0; }
const char *GpuFilmRenderer::active_read_backend() const noexcept {
    if (!impl_) return "none";
    switch (impl_->active_mode) {
        case GpuReadMode::EglImage: return "eglimage";
        case GpuReadMode::Pbo: return "pbo";
        case GpuReadMode::Sync: return "sync";
        case GpuReadMode::Auto: return "auto";
    }
    return "sync";
}

GpuRenderStats GpuFilmRenderer::render(RgbImage &img,
                                       const CubeLut &lut,
                                       int colour_fix_preset,
                                       bool halation,
                                       float grain_strength,
                                       int wb_shift_r,
                                       int wb_shift_b) {
    using namespace std::chrono;
    GpuRenderStats st;
    if (!ready() || img.empty() || !lut.valid()) {
        throw std::runtime_error("GpuFilmRenderer not initialized or empty input");
    }
    if (std::this_thread::get_id() != impl_->owner_tid) {
        throw std::runtime_error("GpuFilmRenderer must run on its owner main thread (AGENTS.md §2.2)");
    }

    const auto t0 = steady_clock::now();

    // 1. Single-pass 1/4-scale highlight glow (4-core C++, WB shift + LUT applied before glow).
    RgbImage glow;
    if (halation) {
        glow = build_glow_single_pass(img, lut, colour_fix_preset, kGlowThreshold, kGlowStrength, 4,
                                      wb_shift_r, wb_shift_b);
    }
    const auto t1 = steady_clock::now();
    st.glow_ms = duration<double, std::milli>(t1 - t0).count();

    Impl::ContextGuard guard(impl_.get());
    impl_->upload_lut_locked(lut);
    if (halation && !glow.empty()) {
        impl_->upload_glow_locked(glow);
    }

    const int tile = impl_->tile;
    const uint32_t w = img.w;
    const uint32_t h = img.h;
    const float sky_lift = colour_fix_sky_lift(colour_fix_preset);
    const float wb_r = wb_shift_gain(wb_shift_r);
    const float wb_b = wb_shift_gain(wb_shift_b);
    const float grain_norm = std::max(0.0f, grain_strength) * 1.2f / 255.0f;
    const bool use_bgra = (impl_->active_mode != GpuReadMode::EglImage) && impl_->has_bgra_read && impl_->opts.prefer_bgra_read;
    const GLenum read_fmt = use_bgra ? kBgraExt : GL_RGBA;
    const bool upload_rgba = impl_->opts.upload_rgba;

    st.read_backend = active_read_backend();
    st.zero_copy_src = impl_->using_zero_copy_src;
    st.tile_size = tile;

    static constexpr GLfloat kQuad[8] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
    glUseProgram(impl_->prog);
    glVertexAttribPointer(static_cast<GLuint>(impl_->pos_loc), 2, GL_FLOAT, GL_FALSE, 0, kQuad);
    glEnableVertexAttribArray(static_cast<GLuint>(impl_->pos_loc));

    glUniform1f(impl_->u_n, static_cast<GLfloat>(lut.size));
    glUniform1f(impl_->u_grain_amp, grain_norm);
    glUniform1f(impl_->u_glow_mix, (halation && !glow.empty()) ? 1.0f : 0.0f);
    glUniform4f(impl_->u_colour_fix, wb_r, 1.0f, wb_b, sky_lift);
    glUniform2f(impl_->u_img_size, static_cast<GLfloat>(w), static_cast<GLfloat>(h));
    glPixelStorei(GL_PACK_ALIGNMENT, 4);

    struct TileJob {
        uint32_t x, y, cols, rows;
    };
    std::vector<TileJob> jobs;
    for (uint32_t y = 0; y < h; y += static_cast<uint32_t>(tile)) {
        uint32_t rows = std::min<uint32_t>(static_cast<uint32_t>(tile), h - y);
        for (uint32_t x = 0; x < w; x += static_cast<uint32_t>(tile)) {
            uint32_t cols = std::min<uint32_t>(static_cast<uint32_t>(tile), w - x);
            jobs.push_back({x, y, cols, rows});
        }
    }
    st.tiles = static_cast<int>(jobs.size());

    auto upload_tile = [&](int slot, const TileJob &j) {
        const auto tu0 = steady_clock::now();
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, impl_->src_tex[slot]);
        if (impl_->using_zero_copy_src) {
            LinearBoSlot &sb = impl_->src_bo[slot];
            dma_sync(sb.dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
            for (uint32_t r = 0; r < j.rows; ++r) {
                const uint8_t *src_row = img.pixels.data() + (static_cast<size_t>(j.y + r) * w + j.x) * 3u;
                uint8_t *dst_row = sb.mapped + static_cast<size_t>(r) * sb.stride;
                pack_rgb_to_rgba_row(src_row, dst_row, j.cols);
            }
            dma_sync(sb.dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
        } else if (upload_rgba) {
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            if (impl_->has_unpack_row_length) glPixelStorei(kUnpackRowLengthExt, 0);
            for (uint32_t r = 0; r < j.rows; ++r) {
                const uint8_t *src_row = img.pixels.data() + (static_cast<size_t>(j.y + r) * w + j.x) * 3u;
                uint8_t *dst_row = impl_->upload_scratch.data() + static_cast<size_t>(r) * j.cols * 4u;
                pack_rgb_to_rgba_row(src_row, dst_row, j.cols);
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                            static_cast<GLsizei>(j.cols), static_cast<GLsizei>(j.rows),
                            GL_RGBA, GL_UNSIGNED_BYTE, impl_->upload_scratch.data());
        } else if (impl_->has_unpack_row_length) {
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glPixelStorei(kUnpackRowLengthExt, static_cast<GLint>(w));
            const uint8_t *tile_ptr = img.pixels.data() + (static_cast<size_t>(j.y) * w + j.x) * 3u;
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                            static_cast<GLsizei>(j.cols), static_cast<GLsizei>(j.rows),
                            GL_RGB, GL_UNSIGNED_BYTE, tile_ptr);
        } else {
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            for (uint32_t r = 0; r < j.rows; ++r) {
                const uint8_t *src_row = img.pixels.data() + (static_cast<size_t>(j.y + r) * w + j.x) * 3u;
                std::memcpy(impl_->upload_scratch.data() + static_cast<size_t>(r) * j.cols * 3u,
                            src_row, static_cast<size_t>(j.cols) * 3u);
            }
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                            static_cast<GLsizei>(j.cols), static_cast<GLsizei>(j.rows),
                            GL_RGB, GL_UNSIGNED_BYTE, impl_->upload_scratch.data());
        }
        st.upload_ms += duration<double, std::milli>(steady_clock::now() - tu0).count();
    };

    auto draw_tile = [&](int slot, const TileJob &j) {
        const auto td0 = steady_clock::now();
        // AGENTS.md §2.6: 1:1 glViewport, no FLIP_TOP_BOTTOM.
        glBindFramebuffer(GL_FRAMEBUFFER, impl_->fbo[slot]);
        glViewport(0, 0, static_cast<GLsizei>(j.cols), static_cast<GLsizei>(j.rows));
        glUniform2f(impl_->u_block_size, static_cast<GLfloat>(j.cols), static_cast<GLfloat>(j.rows));
        glUniform2f(impl_->u_uv_scale,
                    static_cast<GLfloat>(j.cols) / static_cast<GLfloat>(tile),
                    static_cast<GLfloat>(j.rows) / static_cast<GLfloat>(tile));
        glUniform2f(impl_->u_block_origin, static_cast<GLfloat>(j.x), static_cast<GLfloat>(j.y));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        st.draw_ms += duration<double, std::milli>(steady_clock::now() - td0).count();
    };

    auto store_tile_strided = [&](const TileJob &j, const uint8_t *buf4, uint32_t stride_bytes, bool bgra) {
        for (uint32_t r = 0; r < j.rows; ++r) {
            const uint8_t *src4 = buf4 + static_cast<size_t>(r) * stride_bytes;
            uint8_t *dst3 = img.pixels.data() + (static_cast<size_t>(j.y + r) * w + j.x) * 3u;
            unpack_4ch_to_rgb_row(src4, dst3, j.cols, bgra);
        }
    };

    if (impl_->active_mode == GpuReadMode::EglImage) {
        // Zero-copy linear GBM EGLImage ping-pong: GPU renders tile `i` into dst_bo[cur]
        // while CPU waits on fence[prev] and NEON-unpacks tile `i-1` directly from dst_bo[prev]!
        GLsync fences[2]{nullptr, nullptr};
        TileJob pending_job[2]{};
        bool slot_pending[2]{false, false};

        auto drain_egl_slot = [&](int slot) {
            if (!slot_pending[slot]) return;
            const auto tr0 = steady_clock::now();
            if (fences[slot]) {
                impl_->fn_wait_sync(fences[slot], kSyncFlushCommandsBitApple, kTimeoutIgnoredApple);
                impl_->fn_delete_sync(fences[slot]);
                fences[slot] = nullptr;
            } else {
                glFinish();
            }
            LinearBoSlot &db = impl_->dst_bo[slot];
            dma_sync(db.dmabuf_fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
            store_tile_strided(pending_job[slot], db.mapped, db.stride, /*bgra=*/false);
            dma_sync(db.dmabuf_fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
            slot_pending[slot] = false;
            st.readback_ms += duration<double, std::milli>(steady_clock::now() - tr0).count();
        };

        try {
            for (size_t i = 0; i < jobs.size(); ++i) {
                const int cur = static_cast<int>(i & 1u);
                const int prev = cur ^ 1;
                const TileJob &j = jobs[i];

                // Ensure slot `cur` is idle before overwriting its source texture/BO
                if (slot_pending[cur]) drain_egl_slot(cur);

                upload_tile(cur, j);
                draw_tile(cur, j);

                if (impl_->has_sync) {
                    fences[cur] = impl_->fn_fence_sync(kSyncGpuCommandsCompleteApple, 0);
                }
                glFlush();
                pending_job[cur] = j;
                slot_pending[cur] = true;

                // Overlap CPU NEON readback of tile `i-1` with GPU execution of tile `i`
                if (slot_pending[prev]) drain_egl_slot(prev);
            }
            drain_egl_slot(0);
            drain_egl_slot(1);
        } catch (...) {
            for (int s = 0; s < 2; ++s) {
                if (fences[s]) impl_->fn_delete_sync(fences[s]);
            }
            if (impl_->has_unpack_row_length) glPixelStorei(kUnpackRowLengthExt, 0);
            throw;
        }
    } else if (impl_->active_mode == GpuReadMode::Pbo) {
        GLsync fences[2]{nullptr, nullptr};
        TileJob pending_job[2]{};
        bool slot_pending[2]{false, false};

        auto drain_pbo_slot = [&](int slot) {
            if (!slot_pending[slot]) return;
            const auto tr0 = steady_clock::now();
            if (fences[slot]) {
                impl_->fn_wait_sync(fences[slot], kSyncFlushCommandsBitApple, kTimeoutIgnoredApple);
                impl_->fn_delete_sync(fences[slot]);
                fences[slot] = nullptr;
            }
            const TileJob &pj = pending_job[slot];
            const size_t nbytes = static_cast<size_t>(pj.cols) * pj.rows * 4u;
            glBindBuffer(kPixelPackBufferNV, impl_->pbos[slot]);
            const auto *mapped = static_cast<const uint8_t *>(
                impl_->fn_map_range(kPixelPackBufferNV, 0, static_cast<GLsizeiptr>(nbytes), kMapReadBitExt));
            if (!mapped) {
                glBindBuffer(kPixelPackBufferNV, 0);
                throw std::runtime_error("glMapBufferRangeEXT returned null");
            }
            store_tile_strided(pj, mapped, pj.cols * 4u, use_bgra);
            impl_->fn_unmap(kPixelPackBufferNV);
            glBindBuffer(kPixelPackBufferNV, 0);
            slot_pending[slot] = false;
            st.readback_ms += duration<double, std::milli>(steady_clock::now() - tr0).count();
        };

        try {
            for (size_t i = 0; i < jobs.size(); ++i) {
                const int cur = static_cast<int>(i & 1u);
                const int prev = cur ^ 1;
                const TileJob &j = jobs[i];

                upload_tile(cur, j);
                draw_tile(cur, j);

                const auto tr0 = steady_clock::now();
                glBindBuffer(kPixelPackBufferNV, impl_->pbos[cur]);
                glReadPixels(0, 0, static_cast<GLsizei>(j.cols), static_cast<GLsizei>(j.rows),
                             read_fmt, GL_UNSIGNED_BYTE, nullptr);
                if (impl_->has_sync) {
                    fences[cur] = impl_->fn_fence_sync(kSyncGpuCommandsCompleteApple, 0);
                }
                glBindBuffer(kPixelPackBufferNV, 0);
                glFlush();
                pending_job[cur] = j;
                slot_pending[cur] = true;
                st.readback_ms += duration<double, std::milli>(steady_clock::now() - tr0).count();

                if (slot_pending[prev]) drain_pbo_slot(prev);
            }
            drain_pbo_slot(0);
            drain_pbo_slot(1);
        } catch (...) {
            for (int s = 0; s < 2; ++s) {
                if (fences[s]) impl_->fn_delete_sync(fences[s]);
            }
            glBindBuffer(kPixelPackBufferNV, 0);
            if (impl_->has_unpack_row_length) glPixelStorei(kUnpackRowLengthExt, 0);
            throw;
        }
    } else {
        for (const TileJob &j : jobs) {
            upload_tile(0, j);
            draw_tile(0, j);
            const auto tr0 = steady_clock::now();
            glReadPixels(0, 0, static_cast<GLsizei>(j.cols), static_cast<GLsizei>(j.rows),
                         read_fmt, GL_UNSIGNED_BYTE, impl_->read_scratch.data());
            store_tile_strided(j, impl_->read_scratch.data(), j.cols * 4u, use_bgra);
            st.readback_ms += duration<double, std::milli>(steady_clock::now() - tr0).count();
        }
    }

    if (impl_->has_unpack_row_length) {
        glPixelStorei(kUnpackRowLengthExt, 0);
    }

    st.total_ms = duration<double, std::milli>(steady_clock::now() - t0).count();
    return st;
}

void GpuFilmRenderer::shutdown() noexcept {
    if (impl_) impl_->cleanup();
}

}  // namespace fb
