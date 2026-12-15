#include "env_map.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace gpu {
namespace {

constexpr double kPi = 3.14159265358979323846;

struct V3 {
    double x = 0.0, y = 0.0, z = 0.0;
};

inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator*(V3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }

inline double clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }

inline double smoothstep(double edge0, double edge1, double x)
{
    const double t = clamp01((x - edge0) / (edge1 - edge0));
    return t * t * (3.0 - 2.0 * t);
}

inline double mix(double a, double b, double t) { return a + (b - a) * t; }

inline V3 normalize(V3 v)
{
    const double len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (len < 1e-12) return {0.0, 0.0, 1.0};
    return {v.x / len, v.y / len, v.z / len};
}

inline double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// 1 inside a cone of angular radius `size`, fading out over `soft` radians.
double softbox(V3 d, V3 dir, double size, double soft)
{
    const double ca = dot(d, dir);
    const double angle = std::acos(ca < -1.0 ? -1.0 : (ca > 1.0 ? 1.0 : ca));
    return 1.0 - smoothstep(size - soft, size, angle);
}

uint32_t hash32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

void directionForPixel(int x, int y, int w, int h, V3* out)
{
    const double u = (x + 0.5) / static_cast<double>(w);
    const double v = (y + 0.5) / static_cast<double>(h);
    const double phi = 2.0 * kPi * u - kPi;
    const double theta = kPi * v;
    out->x = std::sin(theta) * std::cos(phi);
    out->y = std::sin(theta) * std::sin(phi);
    out->z = std::cos(theta);
}

void evaluatePreset(const std::string& name, V3 d, int x, int y, double rgb[3])
{
    if (name == "studio")
    {
        const double up = smoothstep(-0.15, 0.65, d.z);
        double r = mix(0.16, 0.55, up);
        double g = mix(0.16, 0.56, up);
        double b = mix(0.18, 0.60, up);
        if (d.z < 0.0)
        {
            const double t = smoothstep(-0.90, 0.0, d.z);
            r = mix(0.015, r, t);
            g = mix(0.015, g, t);
            b = mix(0.017, b, t);
        }
        const double key = softbox(d, normalize({0.35, -0.55, 0.75}), 0.55, 0.18);
        r += key * 9.0;  g += key * 8.7;  b += key * 8.2;
        const double fill = softbox(d, normalize({-0.85, 0.25, 0.30}), 0.40, 0.15);
        r += fill * 2.8; g += fill * 2.9; b += fill * 3.0;
        const double rim = softbox(d, normalize({0.70, 0.55, 0.15}), 0.30, 0.12);
        r += rim * 1.6;  g += rim * 1.35; b += rim * 1.1;
        rgb[0] = r; rgb[1] = g; rgb[2] = b;
    }
    else if (name == "sunset")
    {
        const double t = smoothstep(-0.08, 0.50, d.z);
        double r = mix(1.50, 0.06, t);
        double g = mix(0.55, 0.09, t);
        double b = mix(0.16, 0.24, t);
        if (d.z < 0.0)
        {
            const double t2 = smoothstep(-0.35, 0.02, d.z);
            r = mix(0.02, r, t2);
            g = mix(0.015, g, t2);
            b = mix(0.012, b, t2);
        }
        const V3 sun = normalize({0.90, -0.42, 0.06});
        const double ca = dot(d, sun) < 0.0 ? 0.0 : dot(d, sun);
        const double disc = std::pow(ca, 900.0);
        r += 14.0 * disc; g += 8.0 * disc; b += 3.5 * disc;
        const double glow = std::pow(ca, 10.0) * 0.55;
        r += 1.1 * glow; g += 0.45 * glow; b += 0.14 * glow;
        rgb[0] = r; rgb[1] = g; rgb[2] = b;
    }
    else if (name == "overcast")
    {
        const double t = smoothstep(-0.20, 0.90, d.z);
        double r = mix(0.52, 0.86, t);
        double g = mix(0.54, 0.88, t);
        double b = mix(0.58, 0.92, t);
        const double n = 0.030 * std::sin(d.x * 9.0 + 1.3) * std::sin(d.y * 7.0 + 0.6) +
                         0.015 * std::sin(d.x * 23.0 + 2.1) * std::sin(d.y * 19.0 + 0.4);
        r += n; g += n; b += n;
        if (d.z < 0.0)
        {
            const double t2 = smoothstep(-0.80, 0.0, d.z);
            r = mix(0.10, r, t2);
            g = mix(0.10, g, t2);
            b = mix(0.10, b, t2);
        }
        rgb[0] = r; rgb[1] = g; rgb[2] = b;
    }
    else // night
    {
        const double t = smoothstep(-0.25, 0.90, d.z);
        double r = mix(0.004, 0.016, t);
        double g = mix(0.006, 0.024, t);
        double b = mix(0.012, 0.055, t);
        const V3 moon = normalize({-0.45, 0.55, 0.52});
        const double ca = dot(d, moon) < 0.0 ? 0.0 : dot(d, moon);
        const double disc = std::pow(ca, 4000.0);
        r += 2.4 * disc; g += 2.4 * disc; b += 2.2 * disc;
        const double halo = std::pow(ca, 80.0) * 0.10;
        r += halo; g += halo; b += halo * 1.2;
        if (d.z > 0.02)
        {
            const uint32_t h = hash32(static_cast<uint32_t>(x) * 1973u +
                                      static_cast<uint32_t>(y) * 9277u + 0x9e3779b9u);
            if ((h & 0x3FFu) == 0u)
            {
                const double s = 0.4 + 2.2 * static_cast<double>((h >> 10) & 0x3FFu) / 1023.0;
                r += s; g += s; b += s;
            }
        }
        rgb[0] = r; rgb[1] = g; rgb[2] = b;
    }
}

bool readLine(std::FILE* f, std::string* line)
{
    line->clear();
    for (;;)
    {
        const int c = std::fgetc(f);
        if (c == EOF) return !line->empty();
        if (c == '\n') return true;
        if (c != '\r') line->push_back(static_cast<char>(c));
    }
}

} // namespace

const std::vector<std::string>& envPresetNames()
{
    static const std::vector<std::string> names = {"studio", "sunset", "overcast", "night"};
    return names;
}

bool isEnvPreset(const std::string& name)
{
    for (const std::string& n : envPresetNames())
        if (n == name) return true;
    return false;
}

bool generateEnvPreset(const std::string& name, int width, int height, EnvImage* out)
{
    if (!out || width < 8 || height < 4 || !isEnvPreset(name)) return false;
    out->width = width;
    out->height = height;
    out->rgb.assign(static_cast<size_t>(width) * height * 3, 0.0f);
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            V3 d;
            directionForPixel(x, y, width, height, &d);
            double rgb[3] = {0.0, 0.0, 0.0};
            evaluatePreset(name, d, x, y, rgb);
            float* dst = &out->rgb[(static_cast<size_t>(y) * width + x) * 3];
            dst[0] = static_cast<float>(rgb[0]);
            dst[1] = static_cast<float>(rgb[1]);
            dst[2] = static_cast<float>(rgb[2]);
        }
    }
    return true;
}

bool loadEnvHdr(const std::string& path, EnvImage* out)
{
    if (!out) return false;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    bool formatOk = false;
    std::string line;
    // Header ends at the first empty line.
    for (;;)
    {
        if (!readLine(f, &line)) { std::fclose(f); return false; }
        if (line.empty()) break;
        if (line.rfind("FORMAT=", 0) == 0)
            formatOk = line.find("32-bit_rle_rgbe") != std::string::npos ||
                       line.find("32-bit_rle_xyze") != std::string::npos;
    }
    if (!formatOk) { std::fclose(f); return false; }

    // Resolution line: "-Y height +X width" (the common latlong layout).
    if (!readLine(f, &line)) { std::fclose(f); return false; }
    int h = 0, w = 0;
    {
        int values[2] = {0, 0};
        char signs[2] = {0, 0};
        char axes[2] = {0, 0};
        const int parsed = std::sscanf(line.c_str(), " %c%c %d %c%c %d",
                                       &signs[0], &axes[0], &values[0],
                                       &signs[1], &axes[1], &values[1]);
        if (parsed != 6 || signs[0] != '-' || axes[0] != 'Y' ||
            axes[1] != 'X' || values[0] <= 0 || values[1] <= 0)
        {
            std::fclose(f);
            return false;
        }
        h = values[0];
        w = values[1];
    }
    if (w < 8 || h < 4 || w > 32768 || h > 32768) { std::fclose(f); return false; }

    out->width = w;
    out->height = h;
    out->rgb.assign(static_cast<size_t>(w) * h * 3, 0.0f);
    std::vector<unsigned char> scan(static_cast<size_t>(w) * 4, 0);
    for (int y = 0; y < h; ++y)
    {
        unsigned char head[4];
        if (std::fread(head, 1, 4, f) != 4) { std::fclose(f); return false; }
        const bool rle = head[0] == 2 && head[1] == 2 &&
                         ((static_cast<int>(head[2]) << 8) | head[3]) == w && w >= 8;
        if (rle)
        {
            for (int c = 0; c < 4; ++c)
            {
                int x = 0;
                while (x < w)
                {
                    const int count = std::fgetc(f);
                    if (count == EOF) { std::fclose(f); return false; }
                    if (count > 128)
                    {
                        const int repeat = count - 128;
                        const int value = std::fgetc(f);
                        if (value == EOF || x + repeat > w) { std::fclose(f); return false; }
                        for (int i = 0; i < repeat; ++i)
                            scan[static_cast<size_t>(x++) * 4 + c] = static_cast<unsigned char>(value);
                    }
                    else
                    {
                        if (count <= 0 || x + count > w) { std::fclose(f); return false; }
                        for (int i = 0; i < count; ++i)
                        {
                            const int value = std::fgetc(f);
                            if (value == EOF) { std::fclose(f); return false; }
                            scan[static_cast<size_t>(x++) * 4 + c] = static_cast<unsigned char>(value);
                        }
                    }
                }
            }
        }
        else
        {
            std::memcpy(&scan[0], head, 4);
            if (w > 1 && std::fread(&scan[4], 4, static_cast<size_t>(w - 1), f) !=
                             static_cast<size_t>(w - 1))
            {
                std::fclose(f);
                return false;
            }
        }
        for (int x = 0; x < w; ++x)
        {
            const unsigned char* p = &scan[static_cast<size_t>(x) * 4];
            float* dst = &out->rgb[(static_cast<size_t>(y) * w + x) * 3];
            if (p[3] == 0)
            {
                dst[0] = dst[1] = dst[2] = 0.0f;
            }
            else
            {
                const float scale = std::ldexp(1.0f, static_cast<int>(p[3]) - (128 + 8));
                dst[0] = p[0] * scale;
                dst[1] = p[1] * scale;
                dst[2] = p[2] * scale;
            }
        }
    }
    std::fclose(f);
    return out->valid();
}

void projectEnvSh(const EnvImage& image, float sh[27])
{
    for (int i = 0; i < 27; ++i) sh[i] = 0.0f;
    if (!image.valid()) return;
    double acc[9][3] = {};
    const int w = image.width, h = image.height;
    const double dTheta = kPi / h;
    const double dPhi = 2.0 * kPi / w;
    for (int y = 0; y < h; ++y)
    {
        const double theta = kPi * (y + 0.5) / h;
        const double sinTheta = std::sin(theta);
        const double dw = sinTheta * dTheta * dPhi;
        for (int x = 0; x < w; ++x)
        {
            V3 d;
            directionForPixel(x, y, w, h, &d);
            const float* c = &image.rgb[(static_cast<size_t>(y) * w + x) * 3];
            const double bands[9] = {
                0.282095,
                0.488603 * d.y, 0.488603 * d.z, 0.488603 * d.x,
                1.092548 * d.x * d.y, 1.092548 * d.y * d.z,
                0.315392 * (3.0 * d.z * d.z - 1.0),
                1.092548 * d.x * d.z,
                0.546274 * (d.x * d.x - d.y * d.y)};
            for (int k = 0; k < 9; ++k)
                for (int ch = 0; ch < 3; ++ch)
                    acc[k][ch] += bands[k] * static_cast<double>(c[ch]) * dw;
        }
    }
    const double band[9] = {kPi, 2.0 * kPi / 3.0, 2.0 * kPi / 3.0, 2.0 * kPi / 3.0,
                            kPi / 4.0, kPi / 4.0, kPi / 4.0, kPi / 4.0, kPi / 4.0};
    for (int k = 0; k < 9; ++k)
        for (int ch = 0; ch < 3; ++ch)
            sh[k * 3 + ch] = static_cast<float>(acc[k][ch] * band[k]);
}

} // namespace gpu
