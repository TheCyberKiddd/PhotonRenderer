#include <cyber/photon/sky.h>

#include <cmath>
#include <mutex>
#include <thread>

namespace cyber::photon
{

namespace
{

constexpr float kEarthRadius = 6360.0e3f;
constexpr float kAtmosphereRadius = 6420.0e3f;
constexpr float kRayleighHeight = 8000.0f;
constexpr float kMieHeight = 1200.0f;
constexpr float kMieG = 0.76f;
constexpr float kViewHeight = 2.0f;
const Vec3 kRayleighScatter{5.802e-6f, 13.558e-6f, 33.1e-6f};
const Vec3 kOzoneAbsorb{0.650e-6f, 1.881e-6f, 0.085e-6f};
// Twice the standard clear-sky aerosol density: a light haze that softens the
// horizon while the sky above stays a deep blue (three times turned it grey).
constexpr float kMieScatter = 3.996e-6f * 2.0f;
constexpr float kMieExtinction = kMieScatter * 1.11f;

// Distance along a ray from `origin` to the sphere of `radius` around the
// planet's centre, or a negative value when the ray misses it.
float RaySphereFar(Vec3 origin, Vec3 dir, float radius) noexcept
{
    const float b = Dot(origin, dir);
    const float c = Dot(origin, origin) - radius * radius;
    const float disc = b * b - c;
    if (disc < 0.0f)
        return -1.0f;
    return -b + std::sqrt(disc);
}

bool HitsGround(Vec3 origin, Vec3 dir) noexcept
{
    const float b = Dot(origin, dir);
    const float c = Dot(origin, origin) - kEarthRadius * kEarthRadius;
    const float disc = b * b - c;
    return disc >= 0.0f && (-b - std::sqrt(disc)) > 0.0f;
}

struct Density
{
    float rayleigh;
    float mie;
    float ozone;
};

Density DensityAt(float height) noexcept
{
    Density d;
    d.rayleigh = std::exp(-height / kRayleighHeight);
    d.mie = std::exp(-height / kMieHeight);
    d.ozone = std::fmax(0.0f, 1.0f - std::fabs(height - 25.0e3f) / 15.0e3f);
    return d;
}

Vec3 Extinction(const Density& d) noexcept
{
    return kRayleighScatter * d.rayleigh +
           Vec3{kMieExtinction, kMieExtinction, kMieExtinction} * d.mie + kOzoneAbsorb * d.ozone;
}

Vec3 Exp(Vec3 v) noexcept
{
    return {std::exp(v.x), std::exp(v.y), std::exp(v.z)};
}

// Transmittance from `p` to the top of the atmosphere towards `dir`.
Vec3 TransmittanceToSpaceExact(Vec3 p, Vec3 dir) noexcept
{
    if (HitsGround(p, dir))
        return {0.0f, 0.0f, 0.0f};
    const float length = RaySphereFar(p, dir, kAtmosphereRadius);
    if (length <= 0.0f)
        return {1.0f, 1.0f, 1.0f};
    constexpr int kSteps = 16;
    const float ds = length / kSteps;
    Vec3 opticalDepth{};
    for (int i = 0; i < kSteps; ++i)
    {
        const Vec3 q = p + dir * ((static_cast<float>(i) + 0.5f) * ds);
        const float h = Length(q) - kEarthRadius;
        opticalDepth += Extinction(DensityAt(h)) * ds;
    }
    return Exp(-opticalDepth);
}

// Transmittance depends only on altitude and the angle to the zenith, not on
// the sun, so it is tabulated once and looked up for every scattering sample.
constexpr int kTransHeights = 64;
constexpr int kTransAngles = 256;
Vec3 g_transmittance[kTransHeights][kTransAngles];
std::once_flag g_transmittanceOnce;

void BuildTransmittanceTable()
{
    std::call_once(g_transmittanceOnce,
                   []
                   {
                       const float top = kAtmosphereRadius - kEarthRadius;
                       for (int hi = 0; hi < kTransHeights; ++hi)
                       {
                           // Quadratic in altitude: most of the air is low.
                           const float s = static_cast<float>(hi) / (kTransHeights - 1);
                           const float h = s * s * top;
                           const Vec3 p{0.0f, kEarthRadius + h, 0.0f};
                           for (int ai = 0; ai < kTransAngles; ++ai)
                           {
                               const float mu =
                                   -1.0f + 2.0f * static_cast<float>(ai) / (kTransAngles - 1);
                               const float sinTheta = std::sqrt(std::fmax(0.0f, 1.0f - mu * mu));
                               g_transmittance[hi][ai] =
                                   TransmittanceToSpaceExact(p, V3(sinTheta, mu, 0.0f));
                           }
                       }
                   });
}

Vec3 TransmittanceToSpace(Vec3 p, Vec3 dir) noexcept
{
    const float r = Length(p);
    const float top = kAtmosphereRadius - kEarthRadius;
    const float s = std::sqrt(Clamp((r - kEarthRadius) / top, 0.0f, 1.0f)) * (kTransHeights - 1);
    const float mu = Clamp(Dot(p, dir) / r, -1.0f, 1.0f);
    const float a = (mu + 1.0f) * 0.5f * (kTransAngles - 1);
    const int h0 = static_cast<int>(s);
    const int a0 = static_cast<int>(a);
    const int h1 = h0 + 1 < kTransHeights ? h0 + 1 : h0;
    const int a1 = a0 + 1 < kTransAngles ? a0 + 1 : a0;
    const float fh = s - static_cast<float>(h0);
    const float fa = a - static_cast<float>(a0);
    const Vec3 lo = Lerp(g_transmittance[h0][a0], g_transmittance[h0][a1], fa);
    const Vec3 hi = Lerp(g_transmittance[h1][a0], g_transmittance[h1][a1], fa);
    return Lerp(lo, hi, fh);
}

float RayleighPhase(float c) noexcept
{
    return 3.0f / (16.0f * kPi) * (1.0f + c * c);
}

float MiePhase(float c) noexcept
{
    // Cornette-Shanks: Henyey-Greenstein with a better behaved back lobe.
    const float g = kMieG;
    const float k = 3.0f / (8.0f * kPi) * (1.0f - g * g) / (2.0f + g * g);
    return k * (1.0f + c * c) / std::pow(1.0f + g * g - 2.0f * g * c, 1.5f);
}

// `dir` and `sunDir` are unit vectors.
Vec3 SkyAlong(Vec3 dir, Vec3 sunDir, float sunIntensity) noexcept
{
    const Vec3 origin{0.0f, kEarthRadius + kViewHeight, 0.0f};
    float length = RaySphereFar(origin, dir, kAtmosphereRadius);
    if (HitsGround(origin, dir))
    {
        const float b = Dot(origin, dir);
        const float c = Dot(origin, origin) - kEarthRadius * kEarthRadius;
        length = -b - std::sqrt(b * b - c);
    }
    if (length <= 0.0f)
        return {};
    constexpr int kSteps = 24;
    const float cosTheta = Dot(dir, sunDir);
    const float phaseR = RayleighPhase(cosTheta);
    const float phaseM = MiePhase(cosTheta);
    Vec3 sum{};
    Vec3 opticalDepth{};
    // Quadratic step distribution: dense near the viewer, where the air is.
    float previousT = 0.0f;
    for (int i = 0; i < kSteps; ++i)
    {
        const float u = (static_cast<float>(i) + 1.0f) / kSteps;
        const float t = length * u * u;
        const float ds = t - previousT;
        const float mid = 0.5f * (t + previousT);
        previousT = t;
        const Vec3 p = origin + dir * mid;
        const float h = Length(p) - kEarthRadius;
        const Density d = DensityAt(h);
        opticalDepth += Extinction(d) * ds;
        const Vec3 viewT = Exp(-opticalDepth);
        const Vec3 sunT = TransmittanceToSpace(p, sunDir);  // sunDir is unit length
        const Vec3 scatter = kRayleighScatter * (d.rayleigh * phaseR) +
                             Vec3{kMieScatter, kMieScatter, kMieScatter} * (d.mie * phaseM);
        sum += viewT * sunT * scatter * ds;
    }
    // A single-scattering sky is too dark: higher orders of scattering roughly
    // double it (Hillaire, "A Scalable and Production Ready Sky and Atmosphere
    // Rendering Technique", 2020). The lift is calibrated so a 40 degree sun
    // gives a diffuse sky share of about 20% of the light on the ground, as
    // measured for clear skies, which is also what Unreal's Sky Atmosphere
    // and Sky Light deliver by default.
    return sum * (sunIntensity * 2.6f);
}

}  // namespace

void ComputeSky(Vec3 sunDirection, float sunIntensity, float angularRadius, SkyResult& out)
{
    BuildTransmittanceTable();
    out.texels.assign(static_cast<std::size_t>(kSkyLutWidth) * kSkyLutHeight * 4, 0.0f);
    const Vec3 sunDir = Normalize(sunDirection);

    auto writeTexel = [&out](std::uint32_t x, std::uint32_t y, Vec3 radiance)
    {
        float* texel = &out.texels[(static_cast<std::size_t>(y) * kSkyLutWidth + x) * 4];
        texel[0] = radiance.x;
        texel[1] = radiance.y;
        texel[2] = radiance.z;
        texel[3] = 1.0f;
    };
    auto direction = [](std::uint32_t x, std::uint32_t y)
    {
        const float theta = (static_cast<float>(y) + 0.5f) / kSkyLutHeight * kPi;
        const float phi = ((static_cast<float>(x) + 0.5f) / kSkyLutWidth - 0.5f) * 2.0f * kPi;
        // Matches the GPU lookup: u = atan2(d.x, -d.z) / 2pi + 0.5.
        return Vec3{std::sin(theta) * std::sin(phi), std::cos(theta),
                    -std::sin(theta) * std::cos(phi)};
    };

    // The upper hemisphere is integrated in parallel, a band of rows per core:
    // the time-of-day keys re-run this every frame they are held.
    constexpr std::uint32_t kUpperRows = kSkyLutHeight / 2;
    auto integrateRows = [&](std::uint32_t first, std::uint32_t last)
    {
        for (std::uint32_t y = first; y < last; ++y)
        {
            for (std::uint32_t x = 0; x < kSkyLutWidth; ++x)
            {
                Vec3 dir = direction(x, y);
                // Bias the lowest row up a hair so it never hits the planet.
                if (dir.y < 0.002f)
                    dir = Normalize(V3(dir.x, 0.002f, dir.z));
                writeTexel(x, y, SkyAlong(dir, sunDir, sunIntensity));
            }
        }
    };
    unsigned workers = std::thread::hardware_concurrency();
    workers = workers == 0 ? 1 : (workers > 8 ? 8 : workers);
    std::thread threads[8];
    const std::uint32_t band = (kUpperRows + workers - 1) / workers;
    for (unsigned i = 1; i < workers; ++i)
    {
        const std::uint32_t first = i * band;
        const std::uint32_t last = first + band < kUpperRows ? first + band : kUpperRows;
        if (first < last)
            threads[i] = std::thread(integrateRows, first, last);
    }
    integrateRows(0, band < kUpperRows ? band : kUpperRows);
    for (unsigned i = 1; i < workers; ++i)
    {
        if (threads[i].joinable())
            threads[i].join();
    }

    // Below the horizon: the haze over distant ground, from the horizon row.
    for (std::uint32_t y = kUpperRows; y < kSkyLutHeight; ++y)
    {
        for (std::uint32_t x = 0; x < kSkyLutWidth; ++x)
        {
            const float* h =
                &out.texels[(static_cast<std::size_t>(kUpperRows - 1) * kSkyLutWidth + x) * 4];
            const float fade = std::exp(direction(x, y).y * 6.0f);
            writeTexel(x, y, V3(h[0], h[1], h[2]) * (0.35f + 0.4f * fade));
        }
    }

    const Vec3 ground{0.0f, kEarthRadius + kViewHeight, 0.0f};
    const Vec3 transmittance = TransmittanceToSpaceExact(ground, sunDir);
    const float solidAngle = 2.0f * kPi * (1.0f - std::cos(angularRadius));
    out.sunRadiance = transmittance * (sunIntensity / solidAngle);
}

}  // namespace cyber::photon
