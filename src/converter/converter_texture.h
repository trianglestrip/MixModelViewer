#pragma once

// WIC-based image decoding for the converter (Windows only).
//
// The FVM texture sections store tightly packed RGBA8 rows. FBX files may
// carry textures either as embedded PNG/JPEG payloads (`ufbx_texture.content`)
// or as external files referenced by relative/absolute filename. WIC decodes
// both without vendoring a third-party codec.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace fvmconv {

struct DecodedImage
{
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgba; // width * height * 4, top-left origin
};

// Decodes an encoded image (PNG/JPEG/BMP/...) from memory.
bool decodeImageMemory(const void* data, size_t size, DecodedImage* out,
                       std::string* error);
// Decodes an image file from disk.
bool decodeImageFile(const std::string& path, DecodedImage* out,
                     std::string* error);

// Encodes RGBA8 to BC1/DXT1 (8 bytes per 4x4 block, sRGB data untouched).
// Requires width and height to be multiples of 4. The encoder is
// deterministic (min/max endpoints, nearest palette assignment), so identical
// source pixels always produce identical blocks - the converter relies on
// that for texture content dedup.
bool encodeBc1(uint32_t width, uint32_t height, const std::vector<uint8_t>& rgba,
               std::vector<uint8_t>* out);

// Encodes RGBA8 to BC7 using mode 6 only (one subset, 7-bit endpoints + a
// per-endpoint P-bit, 4-bit indices): the simplest BC7 mode that carries full
// alpha. Deterministic, like encodeBc1. Requires multiples of 4.
bool encodeBc7(uint32_t width, uint32_t height, const std::vector<uint8_t>& rgba,
               std::vector<uint8_t>* out);

} // namespace fvmconv
