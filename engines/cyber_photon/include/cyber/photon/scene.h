#pragma once

// The scene contract between Cyber Engine and Photon.
//
// The engine owns the objects: it creates them, moves them and changes their
// materials every frame. Photon only reads this description and renders it.
// Nothing here knows about the GPU; `LiveRenderer` turns it into buffers.

#include <cyber/photon/math.h>

#include <cstdint>
#include <vector>

namespace cyber::photon
{

enum class Shape : std::uint32_t
{
    Sphere = 0,    // unit sphere, scaled by the transform
    Box = 1,       // [-1, 1]^3, so scale is the half extent
    Plane = 2,     // local y = 0, infinite
    Cylinder = 3,  // radius 1 around local y, from y = -1 to 1, capped
};

// Procedural surface detail evaluated on the GPU in world space.
enum class Pattern : std::uint32_t
{
    None = 0,
    Tiles = 1,    // polished stone tiles with grout, bevels and wet patches
    Plaster = 2,  // mottled render
    Marble = 3,   // veined stone
    Water = 4,    // animated ripples
    Wood = 5,     // planks with grain
    Brushed = 6,  // brushed-metal streaks
    Grid = 7,     // level-design grid: a line every patternScale metres, a strong one every fourth
};

// Metallic-roughness PBR, the same parameterisation as the forward renderer
// and the software reference.
struct Material
{
    Vec3 baseColor{0.8f, 0.8f, 0.8f};
    float roughness = 0.5f;
    float metallic = 0.0f;
    Vec3 emission{0.0f, 0.0f, 0.0f};  // radiance; a non-zero value makes it a light
    float transmission = 0.0f;        // 1 = smooth glass or liquid
    float ior = 1.5f;
    float specular = 1.0f;  // scales the dielectric F0 (clear coat look > 1)
    Pattern pattern = Pattern::None;
    float patternScale = 1.0f;
    Vec3 patternColor{0.5f, 0.5f, 0.5f};
};

struct Transform
{
    Vec3 position{0.0f, 0.0f, 0.0f};
    Vec3 rotation{0.0f, 0.0f, 0.0f};  // yaw, pitch, roll in radians
    Vec3 scale{1.0f, 1.0f, 1.0f};
};

enum class Selection : std::uint8_t
{
    None = 0,
    Selected = 1,
    Active = 2,  // selected, and the object the editor's tools act on
};

struct SceneObject
{
    const char* name = "object";
    Shape shape = Shape::Sphere;
    Transform transform{};
    Material material{};
    bool castsShadow = true;
    bool visible = true;
    // Editor selection (ADR 0042): outlined on screen, never lit differently.
    Selection selection = Selection::None;
};

struct Sun
{
    float elevationDegrees = 24.0f;
    float azimuthDegrees = 232.0f;  // compass direction the light comes from
    float angularRadiusDegrees =
        0.268f;               // the real sun (Unreal's default source angle, 0.5357 deg across)
    float intensity = 10.0f;  // irradiance at the top of the atmosphere
};

struct Scene
{
    std::vector<SceneObject> objects;
    Sun sun{};

    std::uint32_t Add(const SceneObject& object)
    {
        objects.push_back(object);
        return static_cast<std::uint32_t>(objects.size() - 1);
    }
};

// Direction towards the sun.
Vec3 SunDirection(const Sun& sun) noexcept;

// Local-to-world and world-to-local transforms of an object.
Affine ObjectToWorld(const SceneObject& object) noexcept;
Affine WorldToObject(const SceneObject& object) noexcept;

// World bounding sphere: xyz centre, w radius, or w < 0 for an unbounded shape.
void BoundingSphere(const SceneObject& object, float out[4]) noexcept;

struct RayHit
{
    bool hit = false;
    float t = 0.0f;
    std::uint32_t object = 0;
    Vec3 position{};
};

// CPU ray cast with the same intersection rules the GPU uses: picking, focus,
// and the orbit pivot.
RayHit Raycast(const Scene& scene, Vec3 origin, Vec3 direction) noexcept;

// The showcase courtyard: every feature of the renderer in one place.
void BuildShowcaseScene(Scene& scene);

// Moves the showcase's animated objects to time `seconds`.
void AnimateShowcaseScene(Scene& scene, float seconds) noexcept;

}  // namespace cyber::photon
