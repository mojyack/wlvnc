#pragma once
#include <array>
#include <cstddef>

#include "../gawl/graphic-shader.hpp"
#include "../gawl/point.hpp"
#include "../gawl/rect.hpp"
#include "../gawl/screen.hpp"

struct GLTextures {
    std::array<GLuint, 3> names = {};
    GLuint                ntex;

    auto init(GLuint ntex) -> void;
    auto reset() -> void;

    auto operator=(GLTextures&& o) -> GLTextures&;

    GLTextures() = default;
    GLTextures(GLTextures&& o);
};

struct MultiTex {
    gawl::impl::GraphicShader* shader;
    GLTextures                 textures;
    int                        width  = 0;
    int                        height = 0;

    auto init(gawl::impl::GraphicShader& shader, GLuint ntex) -> void;
    auto update_plane(uint32_t number, int width, int height, int stride, const std::byte* data, GLuint pixformat = GL_RED) -> void;
    auto do_draw(gawl::Screen& screen) const -> void;
    auto draw_rect(gawl::Screen& screen, const gawl::Rectangle& rect) -> void;
    auto draw_transformed(gawl::Screen& screen, const std::array<gawl::Point, 4>& vertices) -> void;
};
