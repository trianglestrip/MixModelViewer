#include "converter_texture.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>

#include <cstdio>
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

} // namespace fvmconv
