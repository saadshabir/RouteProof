#pragma once

#include <algorithm>
#include <array>
#include <initializer_list>
#include <string>
#include <string_view>

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <picosha2.h>
#endif

namespace routeproof::detail {

inline std::string sha256_hex(std::initializer_list<std::string_view> parts) {
    // Feed large JSON arrays directly to the digest, without concatenating
    // them with the surrounding fields. Bound the portable backend's scratch.
    constexpr std::size_t block_size = 64 * 1024;
    std::array<unsigned char, 32> digest;
#ifdef __APPLE__
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
#else
    picosha2::hash256_one_by_one context;
#endif
    for (auto part : parts) {
        while (!part.empty()) {
            const auto size = std::min(part.size(), block_size);
#ifdef __APPLE__
            CC_SHA256_Update(&context, part.data(), static_cast<CC_LONG>(size));
#else
            context.process(part.begin(), part.begin() + size);
#endif
            part.remove_prefix(size);
        }
    }
#ifdef __APPLE__
    CC_SHA256_Final(digest.data(), &context);
#else
    context.finish();
    context.get_hash_bytes(digest.begin(), digest.end());
#endif
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result;
    result.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        result += hex[byte >> 4];
        result += hex[byte & 0xf];
    }
    return result;
}

}  // namespace routeproof::detail
