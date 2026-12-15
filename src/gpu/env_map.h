// Environment images for IBL: a small set of deterministic procedural
// equirectangular HDR presets, a Radiance .hdr loader, and the 3rd-order SH
// projection used for diffuse irradiance.
//
// World convention is z-up (the FVM world and the camera are z-up). Pixel
// centers map to directions as:
//   u = (x + 0.5) / w      -> phi   = 2*pi*u - pi
//   v = (y + 0.5) / h      -> theta = pi*v   (v = 0 is +Z, the zenith)
//   dir = (sin(theta)cos(phi), sin(theta)sin(phi), cos(theta))
// The background shader uses the exact inverse mapping.
#pragma once

#include <string>
#include <vector>

namespace gpu {

struct EnvImage {
    int width = 0;
    int height = 0;
    // Linear HDR radiance, width * height * 3 floats.
    std::vector<float> rgb;
    bool valid() const
    {
        return width > 0 && height > 0 &&
               rgb.size() == static_cast<size_t>(width) * height * 3;
    }
};

// Names of the built-in procedural presets.
const std::vector<std::string>& envPresetNames();
bool isEnvPreset(const std::string& name);

// Deterministic procedural environments: studio / sunset / overcast / night.
bool generateEnvPreset(const std::string& name, int width, int height, EnvImage* out);

// Radiance RGBE (.hdr) equirectangular loader (scanline RLE and flat).
bool loadEnvHdr(const std::string& path, EnvImage* out);

// 3rd-order SH irradiance projection (bands convolved with pi, 2pi/3, pi/4),
// matching Pipeline::setSkyAmbient's convention.
void projectEnvSh(const EnvImage& image, float sh[27]);

} // namespace gpu
