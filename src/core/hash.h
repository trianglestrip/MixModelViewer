// FNV-1a (64-bit) shared by the converter's dedup/geometry hashes and the
// viewer's depth/color verification hashes.
#pragma once

#include <cstddef>
#include <cstdint>

namespace fvm {

inline constexpr uint64_t kFnv1aOffset = 1469598103934665603ull;
inline constexpr uint64_t kFnv1aPrime = 1099511628211ull;

inline uint64_t fnv1aAppend(uint64_t hash, const void* data, size_t bytes)
{
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < bytes; ++i)
    {
        hash ^= p[i];
        hash *= kFnv1aPrime;
    }
    return hash;
}

inline uint64_t fnv1a(const void* data, size_t bytes)
{
    return fnv1aAppend(kFnv1aOffset, data, bytes);
}

} // namespace fvm
