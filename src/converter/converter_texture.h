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

} // namespace fvmconv
