#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "../gawl/shader-source.hpp"
#include "../macros/assert.hpp"
#include "planar.hpp"

namespace {
// BT.601 (full-range) YUV -> RGB for I420 (3 planes).
constexpr auto planar_fragment_shader_source = R"glsl(
    #version 130
    in vec2           tex_coordinate;
    uniform sampler2D tex_0;
    uniform sampler2D tex_1;
    uniform sampler2D tex_2;
    out vec4          color;
    void main() {
        float y = texture(tex_0, tex_coordinate).r;
        float u = texture(tex_1, tex_coordinate).r - 0.5;
        float v = texture(tex_2, tex_coordinate).r - 0.5;
        float r = y + 1.40200 * v;
        float g = y - 0.34414 * u - 0.71414 * v;
        float b = y + 1.77200 * u;
        color = vec4(r, g, b, 1.0);
    }
)glsl";

// NV12 = Y plane + interleaved UV plane (GL_RG: r=U, g=V).
constexpr auto nv12_fragment_shader_source = R"glsl(
    #version 130
    in vec2           tex_coordinate;
    uniform sampler2D tex_0;
    uniform sampler2D tex_1;
    out vec4          color;
    void main() {
        float y = texture(tex_0, tex_coordinate).r;
        vec2  uv = texture(tex_1, tex_coordinate).rg - vec2(0.5);
        float r = y + 1.40200 * uv.y;
        float g = y - 0.34414 * uv.x - 0.71414 * uv.y;
        float b = y + 1.77200 * uv.x;
        color = vec4(r, g, b, 1.0);
    }
)glsl";

auto planar_shader = gawl::impl::GraphicShader();
auto nv12_shader   = gawl::impl::GraphicShader();
} // namespace

auto init_planar_shaders() -> bool {
    ensure(planar_shader.init(gawl::impl::graphic_vertex_shader_source, planar_fragment_shader_source));
    ensure(nv12_shader.init(gawl::impl::graphic_vertex_shader_source, nv12_fragment_shader_source));
    return true;
}

auto PlanarGraphic::init() -> void {
    MultiTex::init(planar_shader, 3);
}

auto PlanarGraphic::update_yuv(const int w, const int h, const int y_stride, const int uv_stride, const int ppc_x, const int ppc_y, const std::byte* const y, const std::byte* const u, const std::byte* const v) -> void {
    update_plane(2, w / ppc_x, h / ppc_y, uv_stride, v);
    update_plane(1, w / ppc_x, h / ppc_y, uv_stride, u);
    update_plane(0, w, h, y_stride, y);
}

auto NV12Graphic::init() -> void {
    MultiTex::init(nv12_shader, 2);
}

auto NV12Graphic::update_nv12(const int w, const int h, const int y_stride, const int uv_stride, const std::byte* const y, const std::byte* const uv) -> void {
    update_plane(1, w / 2, h / 2, uv_stride / 2, uv, GL_RG);
    update_plane(0, w, h, y_stride, y);
}

// DMA-BUF

namespace {
auto p_eglCreateImageKHR            = (PFNEGLCREATEIMAGEKHRPROC) nullptr;
auto p_eglDestroyImageKHR           = (PFNEGLDESTROYIMAGEKHRPROC) nullptr;
auto p_glEGLImageTargetTexture2DOES = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC) nullptr;

auto resolve_ext() -> bool {
    if(p_eglCreateImageKHR) {
        return true;
    }
#define resolve(name)                                                       \
    p_##name = std::bit_cast<decltype(p_##name)>(eglGetProcAddress(#name)); \
    ensure(p_##name != nullptr);
    resolve(eglCreateImageKHR);
    resolve(eglDestroyImageKHR);
    resolve(glEGLImageTargetTexture2DOES);
#undef resolve
    return true;
}
} // namespace

auto NV12DmaBufGraphic::init() -> void {
    MultiTex::init(nv12_shader, 2);
}

auto NV12DmaBufGraphic::update_from_dmabuf(const uint32_t width, const uint32_t height, const std::span<const DmaBufFrameData::Plane> planes) -> bool {
    ensure(resolve_ext());
    ensure(planes.size() == 2, "expected 2 NV12 planes, got {}", planes.size());

    const auto display = eglGetCurrentDisplay();
    ensure(display != EGL_NO_DISPLAY);

    this->width  = width;
    this->height = height;

    for(auto i = 0uz; i < planes.size(); i += 1) {
        const auto&  plane   = planes[i];
        const EGLint attrs[] = {
            EGL_WIDTH,
            EGLint(plane.width),
            EGL_HEIGHT,
            EGLint(plane.height),
            EGL_LINUX_DRM_FOURCC_EXT,
            EGLint(plane.fourcc),
            EGL_DMA_BUF_PLANE0_FD_EXT,
            EGLint(plane.fd),
            EGL_DMA_BUF_PLANE0_OFFSET_EXT,
            EGLint(plane.offset),
            EGL_DMA_BUF_PLANE0_PITCH_EXT,
            EGLint(plane.pitch),
            EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
            EGLint(plane.modifier & 0xFFFFFFFFu),
            EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
            EGLint(plane.modifier >> 32),
            EGL_NONE,
        };
        const auto img = p_eglCreateImageKHR(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
        ensure(img != EGL_NO_IMAGE_KHR, "eglCreateImageKHR plane {} failed (egl err 0x{:x})", i, eglGetError());
        glActiveTexture(GL_TEXTURE0 + uint32_t(i));
        glBindTexture(GL_TEXTURE_2D, textures.names[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        p_glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, GLeglImageOES(img));
        // Per EGL_KHR_image_base: once bound, the texture holds its own ref;
        // we can destroy the EGLImage handle now.
        p_eglDestroyImageKHR(display, img);
    }
    return true;
}
