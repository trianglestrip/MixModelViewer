#include "converter_texture.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>
#include <string>

namespace fvmconv {
namespace {

std::wstring utf8ToWide(const std::string& text)
{
    if (text.empty()) return std::wstring();
    const int count = MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                                          static_cast<int>(text.size()), nullptr, 0);
    if (count <= 0) return std::wstring();
    std::wstring wide(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                        wide.data(), count);
    return wide;
}

void setError(std::string* error, const char* what, HRESULT hr)
{
    if (!error) return;
    char buffer[192];
    std::snprintf(buffer, sizeof(buffer), "%s (hr=0x%08lx)", what,
                  static_cast<unsigned long>(hr));
    *error = buffer;
}

// One process-wide WIC factory. COM is initialized on first use; the
// converter is a short-lived command-line tool, so the apartment is never
// explicitly uninitialized.
IWICImagingFactory* wicFactory()
{
    static IWICImagingFactory* factory = nullptr;
    static bool tried = false;
    if (tried) return factory;
    tried = true;

    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com) && com != RPC_E_CHANGED_MODE) return nullptr;

    IWICImagingFactory* created = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                   CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&created))))
        factory = created;
    return factory;
}

bool decodeDecoder(IWICImagingFactory* factory, IWICBitmapDecoder* decoder,
                   DecodedImage* out, std::string* error)
{
    IWICBitmapFrameDecode* frame = nullptr;
    HRESULT hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr))
    {
        setError(error, "WIC GetFrame failed", hr);
        return false;
    }

    IWICFormatConverter* converter = nullptr;
    hr = factory->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr))
        hr = converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom);

    UINT width = 0, height = 0;
    if (SUCCEEDED(hr)) hr = frame->GetSize(&width, &height);
    if (SUCCEEDED(hr) && width > 0 && height > 0)
    {
        out->width = width;
        out->height = height;
        out->rgba.resize(static_cast<size_t>(width) * height * 4);
        hr = converter->CopyPixels(nullptr, width * 4,
                                   static_cast<UINT>(out->rgba.size()),
                                   out->rgba.data());
    }
    else if (SUCCEEDED(hr))
    {
        hr = E_FAIL;
    }

    if (converter) converter->Release();
    frame->Release();
    if (FAILED(hr))
    {
        setError(error, "WIC decode failed", hr);
        return false;
    }
    return true;
}

} // namespace

bool decodeImageMemory(const void* data, size_t size, DecodedImage* out,
                       std::string* error)
{
    if (!data || size == 0 || !out)
    {
        if (error) *error = "empty image payload";
        return false;
    }
    IWICImagingFactory* factory = wicFactory();
    if (!factory)
    {
        if (error) *error = "WIC factory unavailable";
        return false;
    }

    IWICStream* stream = nullptr;
    HRESULT hr = factory->CreateStream(&stream);
    if (SUCCEEDED(hr))
        hr = stream->InitializeFromMemory(
            const_cast<BYTE*>(static_cast<const BYTE*>(data)),
            static_cast<DWORD>(size));

    IWICBitmapDecoder* decoder = nullptr;
    if (SUCCEEDED(hr))
        hr = factory->CreateDecoderFromStream(stream, nullptr,
                                              WICDecodeMetadataCacheOnDemand,
                                              &decoder);

    bool ok = false;
    if (SUCCEEDED(hr))
        ok = decodeDecoder(factory, decoder, out, error);
    else
        setError(error, "WIC stream/decode failed", hr);

    if (decoder) decoder->Release();
    if (stream) stream->Release();
    return ok;
}

bool decodeImageFile(const std::string& path, DecodedImage* out,
                     std::string* error)
{
    if (path.empty() || !out)
    {
        if (error) *error = "empty image path";
        return false;
    }
    IWICImagingFactory* factory = wicFactory();
    if (!factory)
    {
        if (error) *error = "WIC factory unavailable";
        return false;
    }

    const std::wstring wide = utf8ToWide(path);
    IWICBitmapDecoder* decoder = nullptr;
    const HRESULT hr = factory->CreateDecoderFromFilename(
        wide.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
        &decoder);
    if (FAILED(hr))
    {
        setError(error, "WIC open failed", hr);
        return false;
    }
    const bool ok = decodeDecoder(factory, decoder, out, error);
    decoder->Release();
    return ok;
}

namespace {

inline uint16_t rgb565(int r, int g, int b)
{
    return static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

inline void unpack565(uint16_t c, int* r, int* g, int* b)
{
    *r = (c >> 11) & 0x1f;
    *g = (c >> 5) & 0x3f;
    *b = c & 0x1f;
    *r = (*r << 3) | (*r >> 2);
    *g = (*g << 2) | (*g >> 4);
    *b = (*b << 3) | (*b >> 2);
}

inline int colorDist2(int r, int g, int b, int r2, int g2, int b2)
{
    const int dr = r - r2, dg = g - g2, db = b - b2;
    return dr * dr + dg * dg + db * db;
}

} // namespace

bool encodeBc1(uint32_t width, uint32_t height, const std::vector<uint8_t>& rgba,
               std::vector<uint8_t>* out)
{
    if (!out) return false;
    if (width == 0 || height == 0 || (width % 4u) != 0 || (height % 4u) != 0)
        return false;
    if (rgba.size() < static_cast<size_t>(width) * height * 4u)
        return false;
    out->clear();
    out->reserve(static_cast<size_t>(width / 4u) * (height / 4u) * 8u);
    for (uint32_t by = 0; by < height; by += 4)
    {
        for (uint32_t bx = 0; bx < width; bx += 4)
        {
            int minC[3] = {255, 255, 255};
            int maxC[3] = {0, 0, 0};
            for (uint32_t y = 0; y < 4; ++y)
            {
                for (uint32_t x = 0; x < 4; ++x)
                {
                    const uint8_t* px = &rgba[((by + y) * width + (bx + x)) * 4u];
                    for (int c = 0; c < 3; ++c)
                    {
                        minC[c] = std::min<int>(minC[c], px[c]);
                        maxC[c] = std::max<int>(maxC[c], px[c]);
                    }
                }
            }
            // Inset the endpoints slightly: pure min/max often loses the
            // extremes after 565 quantization, the classic DXT1 trick.
            for (int c = 0; c < 3; ++c)
            {
                minC[c] = std::max(0, std::min(255, minC[c]));
                maxC[c] = std::max(0, std::min(255, maxC[c]));
            }
            uint16_t c0 = rgb565(maxC[0], maxC[1], maxC[2]);
            uint16_t c1 = rgb565(minC[0], minC[1], minC[2]);
            if (c0 == c1)
            {
                // Single color: 4-color mode with equal endpoints is invalid
                // (c0 > c1 selects 3-color mode), so emit c0=color, c1=0.
                if (c0 == 0) c1 = 0xffff; // degenerate black block
                else c1 = 0;
            }
            int pal[4][3];
            unpack565(c0, &pal[0][0], &pal[0][1], &pal[0][2]);
            unpack565(c1, &pal[1][0], &pal[1][1], &pal[1][2]);
            if (c0 > c1)
            {
                for (int c = 0; c < 3; ++c)
                {
                    pal[2][c] = (2 * pal[0][c] + pal[1][c]) / 3;
                    pal[3][c] = (pal[0][c] + 2 * pal[1][c]) / 3;
                }
            }
            else
            {
                for (int c = 0; c < 3; ++c)
                {
                    pal[2][c] = (pal[0][c] + pal[1][c]) / 2;
                    pal[3][c] = 0;
                }
            }
            uint32_t bits = 0;
            for (uint32_t y = 0; y < 4; ++y)
            {
                for (uint32_t x = 0; x < 4; ++x)
                {
                    const uint8_t* px = &rgba[((by + y) * width + (bx + x)) * 4u];
                    int best = 0, bestD = INT_MAX;
                    const int n = (c0 > c1) ? 4 : 3;
                    for (int k = 0; k < n; ++k)
                    {
                        const int d = colorDist2(px[0], px[1], px[2],
                                                 pal[k][0], pal[k][1], pal[k][2]);
                        if (d < bestD) { bestD = d; best = k; }
                    }
                    bits |= static_cast<uint32_t>(best) << (2u * (y * 4u + x));
                }
            }
            const uint16_t ends[2] = {c0, c1};
            out->insert(out->end(), reinterpret_cast<const uint8_t*>(ends),
                        reinterpret_cast<const uint8_t*>(ends) + 4);
            const uint8_t* bp = reinterpret_cast<const uint8_t*>(&bits);
            out->insert(out->end(), bp, bp + 4);
        }
    }
    return true;
}

// BC7 mode 6: 7-bit endpoints per channel + one P-bit per endpoint, 4-bit
// indices (3 for the anchor texel 0). Bit fields follow the BPTC spec order:
// mode, color (R0 R1 G0 G1 B0 B1), alpha (A0 A1), P0 P1, indices x-major.
namespace {

// 6-bit interpolation weights for 4-bit indices (BPTC spec).
const int kWeights4[16] = {0, 4, 9, 13, 17, 21, 26, 30,
                           34, 38, 43, 47, 51, 55, 60, 64};

struct Bc7Bits
{
    uint64_t lo = 0;
    uint64_t hi = 0;
    uint32_t pos = 0;
    void put(uint32_t value, uint32_t bits)
    {
        for (uint32_t i = 0; i < bits; ++i)
        {
            const uint64_t bit = (value >> i) & 1u;
            if (pos < 64) lo |= bit << pos;
            else hi |= bit << (pos - 64);
            ++pos;
        }
    }
    void bytes(uint8_t* out) const
    {
        for (int i = 0; i < 8; ++i) out[i] = static_cast<uint8_t>((lo >> (8 * i)) & 0xff);
        for (int i = 0; i < 8; ++i) out[8 + i] = static_cast<uint8_t>((hi >> (8 * i)) & 0xff);
    }
};

} // namespace

bool encodeBc7(uint32_t width, uint32_t height, const std::vector<uint8_t>& rgba,
               std::vector<uint8_t>* out)
{
    if (!out) return false;
    if (width == 0 || height == 0 || (width % 4u) != 0 || (height % 4u) != 0)
        return false;
    if (rgba.size() < static_cast<size_t>(width) * height * 4u)
        return false;
    out->clear();
    out->reserve(static_cast<size_t>(width / 4u) * (height / 4u) * 16u);
    for (uint32_t by = 0; by < height; by += 4)
    {
        for (uint32_t bx = 0; bx < width; bx += 4)
        {
            uint8_t texel[16][4];
            int mn[4] = {255, 255, 255, 255};
            int mx[4] = {0, 0, 0, 0};
            for (uint32_t y = 0; y < 4; ++y)
                for (uint32_t x = 0; x < 4; ++x)
                {
                    const uint32_t k = y * 4 + x;
                    for (int c = 0; c < 4; ++c)
                    {
                        texel[k][c] = rgba[((by + y) * width + (bx + x)) * 4u + c];
                        mn[c] = std::min<int>(mn[c], texel[k][c]);
                        mx[c] = std::max<int>(mx[c], texel[k][c]);
                    }
                }

            // Endpoint search over the four P-bit combinations; the palette
            // that minimizes the summed squared error wins.
            int bestErr = INT_MAX;
            uint8_t bestE[2][4];
            uint8_t bestP[2] = {0, 0};
            uint8_t bestIdx[16] = {};
            for (int p0 = 0; p0 <= 1; ++p0)
                for (int p1 = 0; p1 <= 1; ++p1)
                {
                    uint8_t e[2][4];
                    for (int c = 0; c < 4; ++c)
                    {
                        e[0][c] = static_cast<uint8_t>(std::clamp((mx[c] - p0) / 2, 0, 127));
                        e[1][c] = static_cast<uint8_t>(std::clamp((mn[c] - p1) / 2, 0, 127));
                    }
                    int pal[16][4];
                    for (int k = 0; k < 16; ++k)
                    {
                        const int w = kWeights4[k];
                        for (int c = 0; c < 4; ++c)
                        {
                            const int a = (e[0][c] << 1) | p0;
                            const int b = (e[1][c] << 1) | p1;
                            pal[k][c] = (a * (64 - w) + b * w + 32) >> 6;
                        }
                    }
                    int err = 0;
                    uint8_t idx[16];
                    for (int k = 0; k < 16; ++k)
                    {
                        int best = 0, bestD = INT_MAX;
                        for (int j = 0; j < 16; ++j)
                        {
                            int d = 0;
                            for (int c = 0; c < 4; ++c)
                            {
                                const int dd = texel[k][c] - pal[j][c];
                                d += dd * dd;
                            }
                            if (d < bestD) { bestD = d; best = j; }
                        }
                        idx[k] = static_cast<uint8_t>(best);
                        err += bestD;
                    }
                    if (err < bestErr)
                    {
                        bestErr = err;
                        for (int c = 0; c < 4; ++c) { bestE[0][c] = e[0][c]; bestE[1][c] = e[1][c]; }
                        bestP[0] = static_cast<uint8_t>(p0);
                        bestP[1] = static_cast<uint8_t>(p1);
                        for (int k = 0; k < 16; ++k) bestIdx[k] = idx[k];
                    }
                }

            // Anchor texel 0 must carry the high index bit as 0. Swapping the
            // endpoints and inverting every index keeps the image identical.
            if (bestIdx[0] >= 8)
            {
                std::swap(bestE[0][0], bestE[1][0]);
                std::swap(bestE[0][1], bestE[1][1]);
                std::swap(bestE[0][2], bestE[1][2]);
                std::swap(bestE[0][3], bestE[1][3]);
                std::swap(bestP[0], bestP[1]);
                for (int k = 0; k < 16; ++k) bestIdx[k] = static_cast<uint8_t>(15 - bestIdx[k]);
            }

            Bc7Bits bits;
            bits.put(0x40u, 7); // mode 6 = 7 bits, LSB-first "0000001"
            // Color: R0 R1 G0 G1 B0 B1 (endpoint-major per component).
            for (int c = 0; c < 3; ++c)
                for (int e = 0; e < 2; ++e) bits.put(bestE[e][c], 7);
            // Alpha: A0 A1.
            for (int e = 0; e < 2; ++e) bits.put(bestE[e][3], 7);
            // Per-endpoint P-bits.
            bits.put(bestP[0], 1);
            bits.put(bestP[1], 1);
            // Indices, x-major; the anchor texel has one bit fewer.
            for (int k = 0; k < 16; ++k)
                bits.put(bestIdx[k], k == 0 ? 3u : 4u);

            uint8_t block[16];
            bits.bytes(block);
            out->insert(out->end(), block, block + 16);
        }
    }
    return true;
}

} // namespace fvmconv
