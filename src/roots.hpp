#pragma once

#include <cstddef>

namespace anteiku::tls
{
    // The Mozilla roots in PEM, closed with a zero as Mbed TLS wants it
    extern const unsigned char kRoots[];
    extern const std::size_t kRootsSize;
} // namespace anteiku::tls
