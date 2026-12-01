#pragma once

// Physically based sky: single Rayleigh + Mie scattering with ozone absorption
// through a spherical atmosphere, integrated on the CPU into a small
// latitude-longitude table the path tracer samples for every ray that escapes.

#include <cyber/photon/math.h>

#include <cstdint>
#include <vector>

namespace cyber::photon
{

constexpr std::uint32_t kSkyLutWidth = 128;
constexpr std::uint32_t kSkyLutHeight = 64;

struct SkyResult
{
    // kSkyLutWidth * kSkyLutHeight RGBA radiance texels, row 0 at the zenith.
    std::vector<float> texels;
    // Radiance of the sun's disc as seen from the ground.
    Vec3 sunRadiance{};
};

// `sunDirection` points towards the sun; `sunIntensity` is the irradiance at
// the top of the atmosphere; `angularRadius` is the disc's radius in radians.
void ComputeSky(Vec3 sunDirection, float sunIntensity, float angularRadius, SkyResult& out);

}  // namespace cyber::photon
