#pragma once

#include <cstddef>
#include <string_view>

namespace routeproof::detail {

// Returns the width of the first UTF-8 code point, or zero for invalid input.
inline std::size_t utf8_width(std::string_view text) {
    if (text.empty()) {
        return 0;
    }
    const auto first = static_cast<unsigned char>(text.front());
    if (first <= 0x7fU) {
        return 1;
    }
    std::size_t width;
    if (first < 0xc2U || first > 0xf4U) {
        return 0;
    } else if (first <= 0xdfU) {
        width = 2;
    } else if (first <= 0xefU) {
        width = 3;
    } else {
        width = 4;
    }
    if (text.size() < width) {
        return 0;
    }
    for (std::size_t index = 1; index < width; ++index) {
        const auto continuation = static_cast<unsigned char>(text[index]);
        if (continuation < 0x80U || continuation > 0xbfU) {
            return 0;
        }
    }
    const auto second = static_cast<unsigned char>(text[1]);
    if ((first == 0xe0U && second < 0xa0U) || (first == 0xedU && second > 0x9fU) ||
        (first == 0xf0U && second < 0x90U) || (first == 0xf4U && second > 0x8fU)) {
        return 0;
    }
    return width;
}

}  // namespace routeproof::detail
