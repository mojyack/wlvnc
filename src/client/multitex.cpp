#include <utility>

#include "../gawl/binder.hpp"
#include "multitex.hpp"

auto GLTextures::reset() -> void {
    if(names[0] != 0) {
        glDeleteTextures(ntex, names.data());
        names[0] = {};
    }
}

auto GLTextures::operator=(GLTextures&& o) -> GLTextures& {
    reset();
    this->names = std::exchange(o.names, {});
    return *this;
}

auto GLTextures::init(GLuint ntex) -> void {
    reset();
    this->ntex = ntex;
    glGenTextures(ntex, names.data());
    for(auto i = 0u; i < ntex; i += 1) {
        glActiveTexture(GL_TEXTURE0 + i);
        const auto txbinder = gawl::impl::TextureBinder(names[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
}

GLTextures::GLTextures(GLTextures&& o) {
    *this = std::move(o);
}

auto MultiTex::init(gawl::impl::GraphicShader& shader, const GLuint ntex) -> void {
    this->shader = &shader;
    textures.init(ntex);
}

auto MultiTex::update_plane(const uint32_t number, const int w, const int h, const int stride, const std::byte* const data, const GLuint pixformat) -> void {
    glActiveTexture(GL_TEXTURE0 + number);
    const auto txbinder = gawl::impl::TextureBinder(textures.names[number]);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride == 0 ? w : stride);
    if(number == 0) {
        width  = w;
        height = h;
    }
    glTexImage2D(GL_TEXTURE_2D, 0, int(pixformat), w, h, 0, pixformat, GL_UNSIGNED_BYTE, data);
}

auto MultiTex::do_draw(gawl::Screen& screen) const -> void {
    const auto vabinder = shader->bind_vao();
    const auto ebbinder = shader->bind_ebo();
    const auto shbinder = shader->use_shader();
    const auto fbbinder = screen.prepare();

    for(auto i = 0u; i < textures.ntex; i += 1) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, textures.names[i]);
    }
    const auto prog = shader->get_shader();
    for(auto i = 0u; i < textures.ntex; i += 1) {
        const auto name = std::array{'t', 'e', 'x', '_', char('0' + i), '\0'};
        glUniform1i(glGetUniformLocation(prog, name.data()), i);
    }

    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, 0);

    for(auto i = 0u; i < textures.ntex; i += 1) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, 0);
    }
}

auto MultiTex::draw_rect(gawl::Screen& screen, const gawl::Rectangle& rect) -> void {
    shader->move_vertices(screen, gawl::Rectangle(rect).magnify(screen.get_scale()), false);
    do_draw(screen);
}

auto MultiTex::draw_transformed(gawl::Screen& screen, const std::array<gawl::Point, 4>& vertices) -> void {
    auto       v = vertices;
    const auto s = screen.get_scale();
    for(auto& p : v) {
        p.magnify(s);
    }
    shader->move_vertices(screen, v, false);
    do_draw(screen);
}
