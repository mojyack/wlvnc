#include <array>

#include "libav-utils.hpp"

auto av_err_str(const int rc) -> std::string {
    auto buf = std::array<char, 256>();
    av_strerror(rc, buf.data(), buf.size());
    return buf.data();
}
