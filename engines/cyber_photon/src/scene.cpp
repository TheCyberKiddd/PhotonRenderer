#include <cyber/photon/scene.h>

#include <cmath>
#include <cstring>

namespace cyber::photon
{

namespace
{

constexpr float kDegrees = kPi / 180.0f;

Mat3 RotationOf(const Transform& t) noexcept
{
    return EulerYXZ(t.rotation.x, t.rotation.y, t.rotation.z);
}

// Intersection in object space; mirrors IntersectLocal in trace.hlsl.
bool IntersectLocal(Shape shape, Vec3 o, Vec3 d, float tMax, float& t) noexcept
{
    constexpr float kEps = 1.0e-3f;
    switch (shape)
    {
    case Shape::Sphere:
    {
        const float a = Dot(d, d);
        const float b = Dot(o, d);
        const float c = Dot(o, o) - 1.0f;
        const float disc = b * b - a * c;
        if (disc < 0.0f)
            return false;
        const float s = std::sqrt(disc);
        const float t0 = (-b - s) / a;
        const float t1 = (-b + s) / a;
        t = t0 > kEps ? t0 : t1;
        return t > kEps && t < tMax;
    }
    case Shape::Box:
    {
        float tNear = -1.0e30f;
        float tFar = 1.0e30f;
        const float oo[3] = {o.x, o.y, o.z};
        const float dd[3] = {d.x, d.y, d.z};
        for (int axis = 0; axis < 3; ++axis)
        {
            if (std::fabs(dd[axis]) < 1.0e-12f)
            {
                if (oo[axis] < -1.0f || oo[axis] > 1.0f)
                    return false;
                continue;
            }
            float ta = (-1.0f - oo[axis]) / dd[axis];
            float tb = (1.0f - oo[axis]) / dd[axis];
            if (ta > tb)
            {
                const float swap = ta;
                ta = tb;
                tb = swap;
            }
            tNear = ta > tNear ? ta : tNear;
            tFar = tb < tFar ? tb : tFar;
        }
        if (tFar < tNear || tFar <= kEps)
            return false;
        t = tNear > kEps ? tNear : tFar;
        return t < tMax;
    }
    case Shape::Plane:
    {
        // One-sided, as on the GPU: invisible from below.
        if (d.y > -1.0e-9f)
            return false;
        t = -o.y / d.y;
        return t > kEps && t < tMax;
    }
    case Shape::Cylinder:
    {
        bool found = false;
        float best = tMax;
        const float a = d.x * d.x + d.z * d.z;
        if (a > 1.0e-12f)
        {
            const float b = o.x * d.x + o.z * d.z;
            const float c = o.x * o.x + o.z * o.z - 1.0f;
            const float disc = b * b - a * c;
            if (disc >= 0.0f)
            {
                const float s = std::sqrt(disc);
                const float roots[2] = {(-b - s) / a, (-b + s) / a};
                for (float root : roots)
                {
                    const float y = o.y + d.y * root;
                    if (root > kEps && root < best && std::fabs(y) <= 1.0f)
                    {
                        best = root;
                        found = true;
                        break;
                    }
                }
            }
        }
        if (std::fabs(d.y) > 1.0e-9f)
        {
            for (float capY : {1.0f, -1.0f})
            {
                const float tc = (capY - o.y) / d.y;
                const float qx = o.x + d.x * tc;
                const float qz = o.z + d.z * tc;
                if (tc > kEps && tc < best && qx * qx + qz * qz <= 1.0f)
                {
                    best = tc;
                    found = true;
                }
            }
        }
        t = best;
        return found;
    }
    }
    return false;
}

SceneObject Make(const char* name, Shape shape, Vec3 position, Vec3 scale, const Material& material,
                 Vec3 rotation = Vec3{})
{
    SceneObject object;
    object.name = name;
    object.shape = shape;
    object.transform.position = position;
    object.transform.scale = scale;
    object.transform.rotation = rotation;
    object.material = material;
    return object;
}

// Axis-aligned box from its minimum and maximum corners.
SceneObject BoxFromBounds(const char* name, Vec3 lo, Vec3 hi, const Material& material)
{
    return Make(name, Shape::Box, (lo + hi) * 0.5f, (hi - lo) * 0.5f, material);
}

}  // namespace

Vec3 SunDirection(const Sun& sun) noexcept
{
    const float el = sun.elevationDegrees * kDegrees;
    const float az = sun.azimuthDegrees * kDegrees;
    return Normalize(V3(std::sin(az) * std::cos(el), std::sin(el), std::cos(az) * std::cos(el)));
}

Affine ObjectToWorld(const SceneObject& object) noexcept
{
    return Compose(object.transform.position, RotationOf(object.transform), object.transform.scale);
}

Affine WorldToObject(const SceneObject& object) noexcept
{
    return ComposeInverse(object.transform.position, RotationOf(object.transform),
                          object.transform.scale);
}

void BoundingSphere(const SceneObject& object, float out[4]) noexcept
{
    const Vec3 p = object.transform.position;
    const Vec3 s = object.transform.scale;
    out[0] = p.x;
    out[1] = p.y;
    out[2] = p.z;
    switch (object.shape)
    {
    case Shape::Sphere:
        out[3] = MaxComponent(V3(std::fabs(s.x), std::fabs(s.y), std::fabs(s.z))) * 1.001f;
        break;
    case Shape::Box:
        out[3] = Length(s) * 1.001f;
        break;
    case Shape::Cylinder:
    {
        const float r = std::fabs(s.x) > std::fabs(s.z) ? std::fabs(s.x) : std::fabs(s.z);
        out[3] = std::sqrt(r * r + s.y * s.y) * 1.001f;
        break;
    }
    case Shape::Plane:
        out[3] = -1.0f;
        break;
    }
}

RayHit Raycast(const Scene& scene, Vec3 origin, Vec3 direction) noexcept
{
    RayHit result;
    float best = 1.0e30f;
    for (std::uint32_t i = 0; i < scene.objects.size(); ++i)
    {
        const SceneObject& object = scene.objects[i];
        if (!object.visible)
            continue;
        const Affine inv = WorldToObject(object);
        float t = 0.0f;
        if (IntersectLocal(object.shape, TransformPoint(inv, origin), TransformDir(inv, direction),
                           best, t))
        {
            best = t;
            result.hit = true;
            result.t = t;
            result.object = i;
        }
    }
    if (result.hit)
        result.position = origin + direction * result.t;
    return result;
}

void BuildShowcaseScene(Scene& scene)
{
    scene.objects.clear();

    // ---- Materials ------------------------------------------------------
    Material tiles;
    tiles.baseColor = V3(0.62f, 0.6f, 0.56f);
    tiles.patternColor = V3(0.40f, 0.38f, 0.35f);
    tiles.roughness = 0.2f;
    tiles.pattern = Pattern::Tiles;
    tiles.patternScale = 1.25f;

    Material plaster;
    plaster.baseColor = V3(0.80f, 0.72f, 0.62f);
    plaster.roughness = 0.88f;
    plaster.pattern = Pattern::Plaster;
    plaster.patternScale = 1.6f;

    Material terracotta = plaster;
    terracotta.baseColor = V3(0.62f, 0.33f, 0.22f);

    Material marble;
    marble.baseColor = V3(0.92f, 0.91f, 0.88f);
    marble.patternColor = V3(0.38f, 0.39f, 0.42f);
    marble.roughness = 0.14f;
    marble.pattern = Pattern::Marble;
    marble.patternScale = 1.4f;

    Material blackMarble;
    blackMarble.baseColor = V3(0.035f, 0.035f, 0.04f);
    blackMarble.patternColor = V3(0.75f, 0.74f, 0.7f);
    blackMarble.roughness = 0.06f;
    blackMarble.specular = 1.3f;
    blackMarble.pattern = Pattern::Marble;
    blackMarble.patternScale = 1.8f;

    Material rimStone;
    rimStone.baseColor = V3(0.58f, 0.55f, 0.5f);
    rimStone.roughness = 0.65f;
    rimStone.pattern = Pattern::Plaster;
    rimStone.patternScale = 4.0f;

    Material water;
    water.baseColor = V3(0.012f, 0.035f, 0.04f);
    water.roughness = 0.02f;
    water.ior = 1.333f;
    water.pattern = Pattern::Water;
    water.patternScale = 1.0f;

    Material glass;
    glass.baseColor = V3(0.97f, 0.99f, 0.98f);
    glass.transmission = 1.0f;
    glass.ior = 1.5f;
    glass.roughness = 0.0f;

    Material greenGlass = glass;
    greenGlass.baseColor = V3(0.55f, 0.9f, 0.65f);

    Material amberGlass = glass;
    amberGlass.baseColor = V3(0.98f, 0.62f, 0.25f);

    Material chrome;
    chrome.baseColor = V3(0.96f, 0.96f, 0.97f);
    chrome.metallic = 1.0f;
    chrome.roughness = 0.03f;

    Material mirror = chrome;
    mirror.roughness = 0.0f;
    mirror.baseColor = V3(0.97f, 0.97f, 0.98f);

    Material gold;
    gold.baseColor = V3(1.0f, 0.77f, 0.33f);
    gold.metallic = 1.0f;
    gold.roughness = 0.2f;

    Material copper;
    copper.baseColor = V3(0.95f, 0.62f, 0.52f);
    copper.metallic = 1.0f;
    copper.roughness = 0.32f;
    copper.pattern = Pattern::Brushed;

    Material carPaint;
    carPaint.baseColor = V3(0.62f, 0.02f, 0.025f);
    carPaint.roughness = 0.07f;
    carPaint.specular = 1.6f;

    Material ceramic;
    ceramic.baseColor = V3(0.9f, 0.9f, 0.88f);
    ceramic.roughness = 0.25f;

    Material wood;
    wood.baseColor = V3(0.36f, 0.2f, 0.1f);
    wood.patternColor = V3(0.2f, 0.1f, 0.045f);
    wood.roughness = 0.42f;
    wood.pattern = Pattern::Wood;
    wood.patternScale = 1.0f;

    // ---- Ground ---------------------------------------------------------
    scene.Add(Make("ground", Shape::Plane, V3(0.0f, 0.0f, 0.0f), V3(1.0f, 1.0f, 1.0f), tiles));

    // ---- Back wall with four tall windows: the sun pours through them ---
    const float wallZ0 = -7.5f;
    const float wallZ1 = -7.0f;
    const float wallTop = 4.6f;
    const float sillTop = 0.9f;
    const float lintelBottom = 3.6f;
    const float pillarsX[6] = {-10.0f, -6.7f, -2.7f, 1.3f, 5.3f, 10.0f};
    const float windowWidth = 1.4f;
    for (int i = 0; i < 5; ++i)
    {
        const float x0 = i == 0 ? pillarsX[0] : pillarsX[i] + windowWidth * 0.5f;
        const float x1 = i == 4 ? pillarsX[5] : pillarsX[i + 1] - windowWidth * 0.5f;
        scene.Add(
            BoxFromBounds("wall_pillar", V3(x0, 0.0f, wallZ0), V3(x1, wallTop, wallZ1), plaster));
    }
    scene.Add(BoxFromBounds("wall_lintel", V3(-10.0f, lintelBottom, wallZ0),
                            V3(10.0f, wallTop, wallZ1), plaster));
    scene.Add(
        BoxFromBounds("wall_sill", V3(-10.0f, 0.0f, wallZ0), V3(10.0f, sillTop, wallZ1), plaster));
    scene.Add(BoxFromBounds("wall_cornice", V3(-10.3f, wallTop, wallZ0 - 0.15f),
                            V3(10.3f, wallTop + 0.22f, wallZ1 + 0.2f), marble));

    // ---- Left wall: warm terracotta, a big diffuse bounce ----------------
    scene.Add(BoxFromBounds("wall_left", V3(-10.5f, 0.0f, wallZ0), V3(-10.0f, wallTop, 4.0f),
                            terracotta));

    // ---- Colonnade on the right ------------------------------------------
    const float columnZ[4] = {-5.0f, -2.0f, 1.0f, 4.0f};
    for (float z : columnZ)
    {
        scene.Add(
            Make("column", Shape::Cylinder, V3(7.0f, 2.2f, z), V3(0.32f, 2.0f, 0.32f), marble));
        scene.Add(BoxFromBounds("column_base", V3(6.55f, 0.0f, z - 0.45f),
                                V3(7.45f, 0.22f, z + 0.45f), marble));
        scene.Add(BoxFromBounds("column_capital", V3(6.6f, 4.2f, z - 0.4f),
                                V3(7.4f, 4.42f, z + 0.4f), marble));
    }
    scene.Add(BoxFromBounds("architrave", V3(6.5f, 4.42f, -5.6f), V3(7.5f, 4.85f, 4.6f), marble));

    // ---- Reflecting pool ---------------------------------------------------
    const float poolX0 = -8.2f, poolX1 = -3.6f, poolZ0 = -4.6f, poolZ1 = 0.6f;
    const float rim = 0.3f, rimH = 0.28f;
    scene.Add(
        BoxFromBounds("pool_water", V3(poolX0, 0.0f, poolZ0), V3(poolX1, 0.2f, poolZ1), water));
    scene.Add(BoxFromBounds("pool_rim_n", V3(poolX0 - rim, 0.0f, poolZ0 - rim),
                            V3(poolX1 + rim, rimH, poolZ0), rimStone));
    scene.Add(BoxFromBounds("pool_rim_s", V3(poolX0 - rim, 0.0f, poolZ1),
                            V3(poolX1 + rim, rimH, poolZ1 + rim), rimStone));
    scene.Add(BoxFromBounds("pool_rim_w", V3(poolX0 - rim, 0.0f, poolZ0), V3(poolX0, rimH, poolZ1),
                            rimStone));
    scene.Add(BoxFromBounds("pool_rim_e", V3(poolX1, 0.0f, poolZ0), V3(poolX1 + rim, rimH, poolZ1),
                            rimStone));

    // ---- Hero pedestal: glass, chrome and gold on black marble ------------
    scene.Add(
        BoxFromBounds("pedestal", V3(-2.1f, 0.0f, -0.65f), V3(2.1f, 0.5f, 0.65f), blackMarble));
    scene.Add(
        Make("sphere_glass", Shape::Sphere, V3(-1.35f, 1.0f, 0.0f), V3(0.5f, 0.5f, 0.5f), glass));
    scene.Add(
        Make("sphere_chrome", Shape::Sphere, V3(0.0f, 1.0f, 0.0f), V3(0.5f, 0.5f, 0.5f), chrome));
    scene.Add(
        Make("sphere_gold", Shape::Sphere, V3(1.35f, 1.0f, 0.0f), V3(0.5f, 0.5f, 0.5f), gold));

    // ---- Statement pieces ---------------------------------------------------
    scene.Add(Make("mirror_ball", Shape::Sphere, V3(3.7f, 1.15f, -2.4f), V3(1.15f, 1.15f, 1.15f),
                   mirror));
    scene.Add(Make("car_paint_ball", Shape::Sphere, V3(-2.5f, 0.7f, 2.7f), V3(0.7f, 0.7f, 0.7f),
                   carPaint));
    scene.Add(
        Make("vase", Shape::Cylinder, V3(2.6f, 0.62f, 1.6f), V3(0.24f, 0.62f, 0.24f), greenGlass));
    scene.Add(
        Make("amber_orb", Shape::Sphere, V3(3.2f, 0.3f, 2.2f), V3(0.3f, 0.3f, 0.3f), amberGlass));
    scene.Add(Make("copper_cube", Shape::Box, V3(-1.0f, 0.36f, 2.1f), V3(0.36f, 0.36f, 0.36f),
                   copper, V3(0.5f, 0.0f, 0.0f)));
    scene.Add(Make("ceramic_capsule", Shape::Cylinder, V3(1.1f, 0.3f, 2.4f), V3(0.3f, 0.3f, 0.3f),
                   ceramic));

    // ---- Roughness study: seven steel spheres from mirror to matte ----------
    scene.Add(BoxFromBounds("bench", V3(-2.4f, 0.0f, 3.3f), V3(2.4f, 0.42f, 3.9f), wood));
    for (int i = 0; i < 7; ++i)
    {
        Material steel;
        steel.baseColor = V3(0.95f, 0.93f, 0.88f);
        steel.metallic = 1.0f;
        steel.roughness = static_cast<float>(i) / 6.0f;
        scene.Add(Make("roughness_sphere", Shape::Sphere,
                       V3(-1.8f + 0.6f * static_cast<float>(i), 0.42f + 0.25f, 3.6f),
                       V3(0.25f, 0.25f, 0.25f), steel));
    }

    // ---- Test pieces: each one stresses something specific ------------------
    Material leaf;
    leaf.baseColor = V3(0.10f, 0.26f, 0.07f);
    leaf.roughness = 0.75f;
    leaf.pattern = Pattern::Plaster;
    leaf.patternScale = 7.0f;

    // Staircase up to a terrace (right front): stepped contact shadows,
    // many parallel edges for the anti-aliasing.
    for (int i = 0; i < 6; ++i)
    {
        const float x0 = 8.2f + 0.45f * static_cast<float>(i);
        const float top = 0.18f * static_cast<float>(i + 1);
        scene.Add(BoxFromBounds("stair", V3(x0, 0.0f, 5.0f), V3(12.2f, top, 8.6f), rimStone));
    }
    scene.Add(
        BoxFromBounds("terrace_rail", V3(11.0f, 1.08f, 5.0f), V3(12.2f, 1.9f, 5.25f), marble));

    // Arch gate (right of the colonnade) with a swinging chrome pendulum: a
    // moving shadow and a moving mirror over still geometry.
    scene.Add(
        BoxFromBounds("gate_post_n", V3(10.2f, 0.0f, -2.0f), V3(10.8f, 3.2f, -1.4f), plaster));
    scene.Add(BoxFromBounds("gate_post_s", V3(10.2f, 0.0f, 1.4f), V3(10.8f, 3.2f, 2.0f), plaster));
    scene.Add(BoxFromBounds("gate_lintel", V3(10.1f, 3.2f, -2.3f), V3(10.9f, 3.75f, 2.3f), marble));
    scene.Add(Make("pendulum_rod", Shape::Cylinder, V3(10.5f, 2.55f, 0.0f),
                   V3(0.015f, 0.65f, 0.015f), chrome));
    scene.Add(
        Make("pendulum", Shape::Sphere, V3(10.5f, 1.7f, 0.0f), V3(0.22f, 0.22f, 0.22f), chrome));

    // Fountain in the reflecting pool.
    scene.Add(Make("fountain_base", Shape::Cylinder, V3(-5.9f, 0.35f, -2.0f),
                   V3(0.45f, 0.35f, 0.45f), marble));
    scene.Add(Make("fountain_stem", Shape::Cylinder, V3(-5.9f, 0.95f, -2.0f),
                   V3(0.12f, 0.3f, 0.12f), marble));
    scene.Add(
        Make("fountain_ball", Shape::Sphere, V3(-5.9f, 1.42f, -2.0f), V3(0.2f, 0.2f, 0.2f), gold));

    // Cafe table with glassware (left front): small glass and chrome objects
    // over a patterned top.
    scene.Add(BoxFromBounds("table_top", V3(-6.8f, 0.72f, 4.5f), V3(-5.2f, 0.78f, 5.5f), wood));
    const float legX[2] = {-6.7f, -5.3f};
    const float legZ[2] = {4.6f, 5.4f};
    for (float lx : legX)
        for (float lz : legZ)
            scene.Add(Make("table_leg", Shape::Cylinder, V3(lx, 0.36f, lz),
                           V3(0.035f, 0.36f, 0.035f), copper));
    scene.Add(
        Make("glass_small", Shape::Sphere, V3(-6.4f, 0.88f, 4.9f), V3(0.1f, 0.1f, 0.1f), glass));
    scene.Add(Make("glass_green", Shape::Sphere, V3(-6.05f, 0.86f, 5.15f), V3(0.08f, 0.08f, 0.08f),
                   greenGlass));
    scene.Add(
        Make("cup", Shape::Cylinder, V3(-5.65f, 0.84f, 4.85f), V3(0.06f, 0.06f, 0.06f), chrome));
    scene.Add(Make("amber_block", Shape::Box, V3(-5.5f, 0.84f, 5.25f), V3(0.07f, 0.06f, 0.07f),
                   amberGlass, V3(0.6f, 0.0f, 0.0f)));

    // Stacked crates against the left wall: rotated boxes, contact shadows.
    scene.Add(Make("crate", Shape::Box, V3(-9.3f, 0.4f, 2.6f), V3(0.4f, 0.4f, 0.4f), wood,
                   V3(0.2f, 0.0f, 0.0f)));
    scene.Add(Make("crate", Shape::Box, V3(-9.25f, 1.08f, 2.65f), V3(0.28f, 0.28f, 0.28f), wood,
                   V3(-0.35f, 0.0f, 0.0f)));
    scene.Add(Make("crate", Shape::Box, V3(-8.4f, 0.3f, 3.4f), V3(0.3f, 0.3f, 0.3f), wood,
                   V3(0.7f, 0.0f, 0.0f)));

    // Statue on a black marble plinth.
    scene.Add(BoxFromBounds("plinth", V3(-8.9f, 0.0f, 6.6f), V3(-8.1f, 0.9f, 7.4f), blackMarble));
    scene.Add(Make("statue_body", Shape::Cylinder, V3(-8.5f, 1.35f, 7.0f), V3(0.2f, 0.45f, 0.2f),
                   marble));
    scene.Add(
        Make("statue_head", Shape::Sphere, V3(-8.5f, 2.0f, 7.0f), V3(0.18f, 0.18f, 0.18f), marble));

    // Planters along the front edge: foliage spheres over terracotta pots.
    for (int i = 0; i < 5; ++i)
    {
        const float x = -8.0f + 4.0f * static_cast<float>(i);
        scene.Add(Make("planter", Shape::Cylinder, V3(x, 0.35f, 10.5f), V3(0.38f, 0.35f, 0.38f),
                       terracotta));
        scene.Add(Make("foliage", Shape::Sphere, V3(x, 1.05f, 10.5f), V3(0.5f, 0.45f, 0.5f), leaf));
        scene.Add(
            Make("foliage", Shape::Sphere, V3(x + 0.2f, 1.45f, 10.4f), V3(0.3f, 0.3f, 0.3f), leaf));
    }

    // A slowly turning obelisk: sharp moving shadow edges across stone.
    scene.Add(
        Make("obelisk", Shape::Box, V3(4.6f, 1.3f, -5.6f), V3(0.22f, 1.3f, 0.22f), blackMarble));

    // ---- Floating lights: the engine moves these every frame ----------------
    const Vec3 orbColors[3] = {V3(60.0f, 26.0f, 7.0f), V3(6.0f, 30.0f, 60.0f),
                               V3(50.0f, 8.0f, 40.0f)};
    for (int i = 0; i < 3; ++i)
    {
        Material light;
        light.baseColor = V3(0.0f, 0.0f, 0.0f);
        light.emission = orbColors[i];
        SceneObject orb =
            Make("orb", Shape::Sphere, V3(0.0f, 1.7f, 0.0f), V3(0.09f, 0.09f, 0.09f), light);
        orb.castsShadow = false;
        scene.Add(orb);
    }

    AnimateShowcaseScene(scene, 0.0f);
}

void AnimateShowcaseScene(Scene& scene, float seconds) noexcept
{
    int orbIndex = 0;
    for (SceneObject& object : scene.objects)
    {
        if (std::strcmp(object.name, "orb") == 0)
        {
            const float phase = static_cast<float>(orbIndex) * (2.0f * kPi / 3.0f);
            const float speed = 0.35f + 0.08f * static_cast<float>(orbIndex);
            const float angle = seconds * speed + phase;
            const float radius = 2.3f + 0.25f * std::sin(seconds * 0.7f + phase);
            object.transform.position =
                V3(std::cos(angle) * radius, 1.45f + 0.35f * std::sin(seconds * 1.3f + phase),
                   0.3f + std::sin(angle) * radius * 0.8f);
            ++orbIndex;
        }
        else if (std::strcmp(object.name, "copper_cube") == 0)
        {
            object.transform.rotation.x = 0.5f + seconds * 0.4f;
        }
        else if (std::strcmp(object.name, "amber_orb") == 0)
        {
            object.transform.position.y = 0.3f + 0.12f * (0.5f + 0.5f * std::sin(seconds * 1.7f));
        }
        else if (std::strcmp(object.name, "pendulum") == 0 ||
                 std::strcmp(object.name, "pendulum_rod") == 0)
        {
            // Swings about the lintel: rod and bob share one angle.
            const float angle = 0.55f * std::sin(seconds * 1.6f);
            const bool bob = std::strcmp(object.name, "pendulum") == 0;
            const float length = bob ? 1.85f : 0.92f;
            // The swing runs along z (the gate spans z), so the rod pitches about x.
            object.transform.position =
                V3(10.5f, 3.55f - std::cos(angle) * length, std::sin(angle) * length);
            object.transform.rotation.y = bob ? 0.0f : -angle;
        }
        else if (std::strcmp(object.name, "obelisk") == 0)
        {
            object.transform.rotation.x = seconds * 0.25f;
        }
    }
}

}  // namespace cyber::photon
