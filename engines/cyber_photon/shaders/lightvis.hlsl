// Photon -- analytic sun shadows and contact occlusion (render resolution).
//
// Every surface pixel gets, without a single random number:
//
//   1. Sun visibility with a physically sized soft penumbra. The sun is a
//      disc of angular radius A. For each object that can stand between the
//      point and the sun, the shader finds how far (as an angle) the ray
//      towards the sun's centre passes from the object, and turns it into the
//      share of the disc the object covers:
//        - spheres: the exact overlap of the sun's disc and the sphere's
//          disc as seen from the point;
//        - boxes: the exact angle to the box's outline, from a slab test of
//          the ray and the angles to its silhouette edges (BoxSunAngle);
//        - cylinders and ellipsoids: the smallest value of signed distance /
//          t along the ray (the tangent of the closest angular approach,
//          found by golden-section search: for a convex object the ratio has
//          a single minimum);
//        in both cases with the edge treated as straight across the disc.
//      Penumbrae widen with distance exactly as the sun's angular size
//      dictates and do not depend on any previous frame. Where that is
//      narrower than the pixel (near contact), the edge is filtered over
//      about one and a half pixels instead (FilteredSunAngle), so shadow
//      outlines never stair-step at any render resolution.
//   2. Contact occlusion: the share of the hemisphere above the point that
//      nearby objects cover, weighted by the cosine: exact for spheres
//      (Quilez's analytic sphere occlusion) and boxes (Lambert's polygon form
//      factor of the visible faces, clipped to the horizon), and a capsule
//      approximation for cylinders. It adds the small-scale darkening the
//      probe grid (about a metre apart) cannot resolve, faded out beyond
//      Footprint.w metres.
//
// Each 8x8 group first gathers the objects that can matter to its pixels (the
// swept volume of its points towards the sun, and the neighbourhood of its
// points) into shared memory, as the visibility pass does for primary rays.
//
// Output (uint2 per render pixel): sun visibility (10:10:10, tinted by glass),
// contact occlusion factor (half) in the low half of y.

#include "scene.hlsl"

StructuredBuffer<uint3> GNative : register(t4, space0);
RWStructuredBuffer<uint2> LightVisOut : register(u0, space0);

#define MAX_TILE_OBJECTS 128
// Contact occlusion counts this much of an object's covered share: the probes
// already hold part of the larger-scale occlusion.
#define CONTACT_STRENGTH 0.85

groupshared uint ShadowCount;
groupshared uint ShadowList[MAX_TILE_OBJECTS];
groupshared uint AoCount;
groupshared uint AoList[MAX_TILE_OBJECTS];
groupshared uint BoundsLo[3];
groupshared uint BoundsHi[3];

// Order-preserving float <-> uint, for shared-memory atomic min / max.
uint OrderedBits(float f)
{
    uint u = asuint(f);
    return (u & 0x80000000u) != 0u ? ~u : u | 0x80000000u;
}

float FromOrderedBits(uint u)
{
    return asfloat((u & 0x80000000u) != 0u ? u & 0x7FFFFFFFu : ~u);
}

// ---- Convex shapes in world units ------------------------------------------

struct Convex
{
    float4 r0;           // world -> unit-shape rows
    float4 r1;
    float4 r2;
    float3 extent;       // world half extents along the shape's own axes
    uint shape;
};

Convex LoadConvex(uint i)
{
    Object o = Objects[i];
    Convex c;
    c.r0 = o.inv0;
    c.r1 = o.inv1;
    c.r2 = o.inv2;
    c.extent = float3(1.0 / max(length(o.inv0.xyz), 1.0e-6), 1.0 / max(length(o.inv1.xyz), 1.0e-6),
                    1.0 / max(length(o.inv2.xyz), 1.0e-6));
    c.shape = (uint)o.shape.x;
    return c;
}

// The point in the shape's own (rotated, unscaled) frame, in world units.
float3 ConvexLocal(Convex c, float3 x)
{
    float4 h = float4(x, 1.0);
    return float3(dot(c.r0, h), dot(c.r1, h), dot(c.r2, h)) * c.extent;
}

// A world direction in the shape's own frame (a pure rotation).
float3 ConvexDirection(Convex c, float3 d)
{
    return float3(dot(c.r0.xyz, d) * c.extent.x, dot(c.r1.xyz, d) * c.extent.y, dot(c.r2.xyz, d) * c.extent.z);
}

// Signed distance to the shape in world units: exact for boxes, spheres and
// round cylinders; Quilez's bound for ellipsoids.
float ConvexDistance(Convex c, float3 x)
{
    float3 q = ConvexLocal(c, x);
    if (c.shape == SHAPE_BOX)
    {
        float3 d = abs(q) - c.extent;
        return length(max(d, 0.0)) + min(max(d.x, max(d.y, d.z)), 0.0);
    }
    if (c.shape == SHAPE_CYLINDER)
    {
        float r = 0.5 * (c.extent.x + c.extent.z);
        float2 d = float2(length(q.xz) - r, abs(q.y) - c.extent.y);
        return min(max(d.x, d.y), 0.0) + length(max(d, 0.0));
    }
    float3 u = q / c.extent;
    float k0 = length(u);
    float k1 = length(u / c.extent);
    return k1 > 1.0e-6 ? k0 * (k0 - 1.0) / k1 : -min(c.extent.x, min(c.extent.y, c.extent.z));
}

// ---- Sun visibility -----------------------------------------------------------

// The share of the sun's disc covered by an edge (taken as straight across the
// disc) lying `s` disc radii from the disc's centre; s > 0: the centre is
// uncovered.
float DiscCoverage(float s)
{
    s = clamp(s, -1.0, 1.0);
    return (acos(s) - s * sqrt(1.0 - s * s)) * INV_PI;
}

// Pixel-footprint filtering of the shadow edge. The sun is tiny (about a
// quarter of a degree), so where an object is close to the surface its
// penumbra is far narrower than a pixel and the edge would step from pixel to
// pixel. Every penumbra is made at least `filterWidth` wide on the surface
// (about one and a half pixels; see main) by widening the light's disc as seen
// from the point: a penumbra of angular radius a cast by an occluder at
// distance d is 2 a d wide on the surface. Wider penumbrae are unchanged, so
// this is the analytic shadow box-filtered over the pixel, not a blur.
float FilteredSunAngle(float sunAngle, float filterWidth, float occluderDistance)
{
    return max(sunAngle, 0.5 * filterWidth / max(occluderDistance, 1.0e-3));
}

// The share of the sun's disc (angular radius `sunAngle`) a sphere covers,
// seen from `p`: the overlap of the two discs (small-angle geometry), with the
// disc widened to the pixel footprint.
float SphereSunOcclusion(float3 centre, float radius, float3 p, float sunAngle, float filterWidth)
{
    float3 v = centre - p;
    float d = length(v);
    if (d <= radius)
        return 1.0;
    float beta = asin(saturate(radius / d));
    float theta = acos(clamp(dot(v / d, SunDir.xyz), -1.0, 1.0));
    // The silhouette is about sqrt(d^2 - r^2) away.
    float a = FilteredSunAngle(sunAngle, filterWidth, sqrt(max(d * d - radius * radius, 1.0e-6)));
    if (theta >= a + beta)
        return 0.0;
    if (theta <= abs(a - beta))
        return beta >= a ? 1.0 : (beta * beta) / (a * a);
    float t2 = theta * theta;
    float a1 = a * a * acos(clamp((t2 + a * a - beta * beta) / (2.0 * theta * a), -1.0, 1.0));
    float a2 = beta * beta * acos(clamp((t2 + beta * beta - a * a) / (2.0 * theta * beta), -1.0, 1.0));
    float k = 0.5 * sqrt(max((-theta + a + beta) * (theta + a - beta) * (theta - a + beta) * (theta + a + beta), 0.0));
    return saturate((a1 + a2 - k) / (PI * a * a));
}

// The angle between direction `l` and the segment a..b (both relative to the
// viewing point) as seen from that point, and the distance to the segment's
// point nearest in angle. The segment is a great-circle arc on the sphere of
// directions: the angle is to the arc's foot point when it lies inside the
// arc, else to the nearer end.
float2 AngleToSegment(float3 l, float3 a, float3 b)
{
    float3 na = normalize(a);
    float3 nb = normalize(b);
    float3 n = cross(na, nb);
    float len = length(n);
    if (len > 1.0e-6)
    {
        n /= len;
        float sd = dot(l, n);
        float3 f = l - n * sd;
        if (dot(cross(na, f), n) >= 0.0 && dot(cross(f, nb), n) >= 0.0)
        {
            // The point of the segment along f.
            float3 d = b - a;
            float3 cdf = cross(d, f);
            float u = saturate(-dot(cross(a, f), cdf) / max(dot(cdf, cdf), 1.0e-20));
            return float2(asin(saturate(abs(sd))), length(a + d * u));
        }
    }
    float angleA = acos(clamp(dot(l, na), -1.0, 1.0));
    float angleB = acos(clamp(dot(l, nb), -1.0, 1.0));
    return angleA < angleB ? float2(angleA, length(a)) : float2(angleB, length(b));
}

// Signed angle between the sun's centre and a box's outline as seen from `p`
// (negative: the ray towards the centre passes through the box), and the
// distance to the outline's nearest point. Exact: the ray is tested against
// the box's slabs, and the outline is made of the silhouette edges, those
// between a face turned towards the point and one turned away.
float2 BoxSunAngle(Convex c, float3 p)
{
    float3 q = ConvexLocal(c, p);
    float3 l = ConvexDirection(c, SunDir.xyz);
    float3 h = c.extent;

    float3 inv = 1.0 / (abs(l) > 1.0e-8 ? l : (l >= 0.0 ? 1.0e-8 : -1.0e-8));
    float3 t0 = (-h - q) * inv;
    float3 t1 = (h - q) * inv;
    float3 tNear = min(t0, t1);
    float3 tFar = max(t0, t1);
    float enter = max(tNear.x, max(tNear.y, tNear.z));
    float leave = min(tFar.x, min(tFar.y, tFar.z));
    bool through = leave >= max(enter, 0.0);

    float3 front = float3(abs(q.x) > h.x ? 1.0 : 0.0, abs(q.y) > h.y ? 1.0 : 0.0, abs(q.z) > h.z ? 1.0 : 0.0);
    float3 side = float3(q.x >= 0.0 ? 1.0 : -1.0, q.y >= 0.0 ? 1.0 : -1.0, q.z >= 0.0 ? 1.0 : -1.0);
    float2 best = float2(1.0e4, 1.0);
    [unroll] for (int axis = 0; axis < 3; ++axis)
    {
        int j = (axis + 1) % 3;
        int k = (axis + 2) % 3;
        [unroll] for (int e = 0; e < 4; ++e)
        {
            float sj = (e & 1) != 0 ? 1.0 : -1.0;
            float sk = (e & 2) != 0 ? 1.0 : -1.0;
            // A face faces the point when the point is beyond it.
            bool fj = front[j] > 0.5 && sj == side[j];
            bool fk = front[k] > 0.5 && sk == side[k];
            if (fj == fk)
                continue;
            float3 e0 = float3(0.0, 0.0, 0.0);
            e0[j] = sj * h[j];
            e0[k] = sk * h[k];
            float3 e1 = e0;
            e0[axis] = -h[axis];
            e1[axis] = h[axis];
            float2 r = AngleToSegment(l, e0 - q, e1 - q);
            if (r.x < best.x)
                best = r;
        }
    }
    return float2(through ? -best.x : best.x, best.y);
}

// The share of the sun's disc a convex object covers, seen from `p`.
float ConvexSunOcclusion(Convex c, float4 bound, float3 p, float tanA, float filterWidth)
{
    float3 L = SunDir.xyz;
    float3 v = bound.xyz - p;
    float tc = dot(v, L);
    float radius = bound.w;
    if (tc + radius <= 1.0e-3)
        return 0.0;  // entirely behind the point
    float perp2 = max(dot(v, v) - tc * tc, 0.0);
    float reach = radius + max(tc + radius, 0.0) * tanA * 1.5 + filterWidth + 1.0e-3;
    if (perp2 > reach * reach)
        return 0.0;  // the sun's cone misses the bounding sphere
    if (c.shape == SHAPE_BOX)
    {
        float2 edge = BoxSunAngle(c, p);
        return DiscCoverage(edge.x / FilteredSunAngle(tanA, filterWidth, edge.y));
    }
    // Golden-section search of min distance(t) / t over the bounding sphere's
    // span of the ray: distance along a line to a convex set is convex, so
    // the ratio is quasi-convex and has a single minimum there.
    float a = max(tc - radius, 1.0e-3);
    float b = max(tc + radius, a + 1.0e-3);
    const float g = 0.618034;
    float x1 = b - g * (b - a);
    float x2 = a + g * (b - a);
    float f1 = ConvexDistance(c, p + L * x1) / x1;
    float f2 = ConvexDistance(c, p + L * x2) / x2;
    // Where the ray grazes the outline, distance / t has a kink at its
    // minimum, so the found angle is off by about the final bracket over t:
    // 20 steps bring the bracket to 1/15000 of the span, well inside the
    // narrowest filtered penumbra.
    [loop] for (int k = 0; k < 20; ++k)
    {
        if (f1 < f2)
        {
            b = x2;
            x2 = x1;
            f2 = f1;
            x1 = b - g * (b - a);
            f1 = ConvexDistance(c, p + L * x1) / x1;
        }
        else
        {
            a = x1;
            x1 = x2;
            f1 = f2;
            x2 = a + g * (b - a);
            f2 = ConvexDistance(c, p + L * x2) / x2;
        }
    }
    float angle = min(f1, f2);  // tangent of the closest approach; negative: through the object
    float closest = f1 < f2 ? x1 : x2;  // how far along the ray the occluder's edge is
    return DiscCoverage(angle / FilteredSunAngle(tanA, filterWidth, closest));
}

// Sun visibility through object `i` (1 = unoccluded, glass tints), filtered
// to a penumbra at least `filterWidth` wide.
float3 OccluderVisibility(uint i, float3 p, float tanA, float sunAngle, float filterWidth)
{
    Object o = Objects[i];
    if (((uint)o.shape.y & OBJ_FLAG_NO_SHADOW) != 0u)
        return float3(1.0, 1.0, 1.0);
    Convex c = LoadConvex(i);
    float covered;
    bool roundSphere = c.shape == SHAPE_SPHERE && abs(c.extent.x - c.extent.y) < 1.0e-3 * c.extent.x &&
                       abs(c.extent.x - c.extent.z) < 1.0e-3 * c.extent.x;
    if (roundSphere)
    {
        covered = SphereSunOcclusion(o.bound.xyz, c.extent.x, p, sunAngle, filterWidth);
    }
    else
    {
        covered = ConvexSunOcclusion(c, o.bound, p, tanA, filterWidth);
    }
    if (covered <= 0.0)
        return float3(1.0, 1.0, 1.0);
    // Clear glass lets tinted light through (a stand-in for its caustic).
    float3 passes = o.mat.x > 0.5 ? o.baseRough.rgb * 0.85 : float3(0.0, 0.0, 0.0);
    return 1.0 - covered * (1.0 - passes);
}

// ---- Contact occlusion ----------------------------------------------------------

// Quilez, "Sphere ambient occlusion": the cosine-weighted share of the
// hemisphere above (pos, nor) a sphere covers, clipped by the horizon.
float SphereOcclusion(float3 pos, float3 nor, float3 centre, float radius)
{
    float3 di = centre - pos;
    float l = length(di);
    float h = l / radius;
    if (h <= 1.0)
        return 1.0;
    float nl = dot(nor, di / l);
    float h2 = h * h;
    float k2 = 1.0 - h2 * nl * nl;
    float res = max(0.0, nl) / h2;
    if (k2 > 0.001)
    {
        res = nl * acos(clamp(-nl * sqrt((h2 - 1.0) / max(1.0 - nl * nl, 1.0e-6)), -1.0, 1.0)) - sqrt(k2 * (h2 - 1.0));
        res = res / h2 + atan(sqrt(k2 / (h2 - 1.0)));
        res *= INV_PI;
    }
    return saturate(res);
}

// One edge of Lambert's polygon form factor, for corners relative to the point.
float EdgeTerm(float3 a, float3 b, float3 n)
{
    float3 ua = a * rsqrt(max(dot(a, a), 1.0e-20));
    float3 ub = b * rsqrt(max(dot(b, b), 1.0e-20));
    float3 cr = cross(ua, ub);
    float len = length(cr);
    return len > 1.0e-7 ? acos(clamp(dot(ua, ub), -1.0, 1.0)) * dot(n, cr) / len : 0.0;
}

// Streams the polygon clipped to the hemisphere dot(x, n) >= 0 through the
// edge integral without storing it (no indexable arrays on the GPU).
void EmitVertex(float3 x, float3 n, inout bool have, inout float3 first, inout float3 prev, inout float sum)
{
    if (!have)
    {
        first = x;
        have = true;
    }
    else
    {
        sum += EdgeTerm(prev, x, n);
    }
    prev = x;
}

void ClipEdge(float3 a, float3 b, float3 n, inout bool have, inout float3 first, inout float3 prev, inout float sum)
{
    float da = dot(a, n);
    float db = dot(b, n);
    if (da >= 0.0)
        EmitVertex(a, n, have, first, prev, sum);
    if ((da >= 0.0) != (db >= 0.0))
        EmitVertex(lerp(a, b, da / (da - db)), n, have, first, prev, sum);
}

// Cosine-weighted share of the hemisphere covered by the quad a, b, c, d
// (corners relative to the point), clipped to the horizon.
float QuadFormFactor(float3 a, float3 b, float3 c, float3 d, float3 n)
{
    bool have = false;
    float3 first = float3(0.0, 0.0, 0.0);
    float3 prev = float3(0.0, 0.0, 0.0);
    float sum = 0.0;
    ClipEdge(a, b, n, have, first, prev, sum);
    ClipEdge(b, c, n, have, first, prev, sum);
    ClipEdge(c, d, n, have, first, prev, sum);
    ClipEdge(d, a, n, have, first, prev, sum);
    if (have)
        sum += EdgeTerm(prev, first, n);
    return abs(sum) * (0.5 * INV_PI);
}

// Exact box occlusion: the form factors of the (at most three) faces turned
// towards the point. A convex box's faces never overlap as seen from outside.
float BoxOcclusion(Convex c, float3 pos, float3 nor)
{
    float3 q = ConvexLocal(c, pos);
    float3 n = normalize(ConvexDirection(c, nor));
    float3 h = c.extent;
    float total = 0.0;
    if (abs(q.x) > h.x)
    {
        float x = (q.x > 0.0 ? h.x : -h.x) - q.x;
        total += QuadFormFactor(float3(x, h.y - q.y, h.z - q.z), float3(x, -h.y - q.y, h.z - q.z),
                                float3(x, -h.y - q.y, -h.z - q.z), float3(x, h.y - q.y, -h.z - q.z), n);
    }
    if (abs(q.y) > h.y)
    {
        float y = (q.y > 0.0 ? h.y : -h.y) - q.y;
        total += QuadFormFactor(float3(h.x - q.x, y, h.z - q.z), float3(-h.x - q.x, y, h.z - q.z),
                                float3(-h.x - q.x, y, -h.z - q.z), float3(h.x - q.x, y, -h.z - q.z), n);
    }
    if (abs(q.z) > h.z)
    {
        float z = (q.z > 0.0 ? h.z : -h.z) - q.z;
        total += QuadFormFactor(float3(h.x - q.x, h.y - q.y, z), float3(-h.x - q.x, h.y - q.y, z),
                                float3(-h.x - q.x, -h.y - q.y, z), float3(h.x - q.x, -h.y - q.y, z), n);
    }
    return saturate(total);
}

// A capped cylinder as a capsule: the sphere of its radius centred on the
// nearest point of its (shortened) axis.
float CylinderOcclusion(Convex c, float4 bound, float3 pos, float3 nor)
{
    float r = 0.5 * (c.extent.x + c.extent.z);
    float3 axis = normalize(c.r1.xyz);
    float reach = max(c.extent.y - 0.5 * r, 0.0);
    float t = clamp(dot(pos - bound.xyz, axis), -reach, reach);
    return SphereOcclusion(pos, nor, bound.xyz + axis * t, r);
}

float ContactOcclusion(uint i, float3 pos, float3 nor, float range)
{
    Object o = Objects[i];
    Convex c = LoadConvex(i);
    float gap = max(ConvexDistance(c, pos), 0.0);
    if (gap >= range)
        return 0.0;
    float fade = 1.0 - gap / range;
    fade *= fade;
    float covered;
    if (c.shape == SHAPE_BOX)
        covered = BoxOcclusion(c, pos, nor);
    else if (c.shape == SHAPE_CYLINDER)
        covered = CylinderOcclusion(c, o.bound, pos, nor);
    else
        covered = SphereOcclusion(pos, nor, o.bound.xyz, (c.extent.x + c.extent.y + c.extent.z) * (1.0 / 3.0));
    // Glass blocks less of the light around it.
    float opacity = o.mat.x > 0.5 ? 0.35 : 1.0;
    return covered * fade * opacity * CONTACT_STRENGTH;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    uint rw = (uint)Render.x;
    uint rh = (uint)Render.y;
    bool inside = id.x < rw && id.y < rh;
    uint first = Bvh.x;
    uint count = Counts.x;
    float3 eye = CamPosTime.xyz;
    if (gi == 0u)
    {
        ShadowCount = 0u;
        AoCount = 0u;
    }
    if (gi < 3u)
    {
        BoundsLo[gi] = 0xFFFFFFFFu;
        BoundsHi[gi] = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    // ---- This pixel's surface ------------------------------------------------
    uint index = id.y * rw + id.x;
    GSample g = (GSample)0;
    bool lit = false;
    float3 p = eye;
    float3 ng = float3(0.0, 1.0, 0.0);
    if (inside)
    {
        g = DecodeG(GNative[index]);
        if (g.hit)
        {
            Object o = Objects[g.obj];
            lit = o.mat.x <= 0.5 && MaxOf(o.emitMetal.rgb) <= 0.0;
            float3 rd = RenderRayDir(float2(id.xy) + 0.5);
            p = eye + rd * (g.depth / max(dot(rd, CamFwd.xyz), 1.0e-4));
            ng = NormalToWorld(o, LocalNormalAt((uint)o.shape.x, ToLocalPoint(o, p)));
            if (dot(ng, rd) > 0.0)
                ng = -ng;
            if (lit)
            {
                InterlockedMin(BoundsLo[0], OrderedBits(p.x));
                InterlockedMin(BoundsLo[1], OrderedBits(p.y));
                InterlockedMin(BoundsLo[2], OrderedBits(p.z));
                InterlockedMax(BoundsHi[0], OrderedBits(p.x));
                InterlockedMax(BoundsHi[1], OrderedBits(p.y));
                InterlockedMax(BoundsHi[2], OrderedBits(p.z));
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // ---- The tile's candidate objects -------------------------------------------
    float tanA = Footprint.z;
    float range = Footprint.w;
    if (BoundsHi[0] != 0u)
    {
        float3 lo = float3(FromOrderedBits(BoundsLo[0]), FromOrderedBits(BoundsLo[1]), FromOrderedBits(BoundsLo[2]));
        float3 hi = float3(FromOrderedBits(BoundsHi[0]), FromOrderedBits(BoundsHi[1]), FromOrderedBits(BoundsHi[2]));
        float3 m = 0.5 * (lo + hi);
        float radius = 0.5 * length(hi - lo) + 0.01;
        for (uint j = first + gi; j < count; j += 64u)
        {
            float4 b = Objects[j].bound;
            float3 v = b.xyz - m;
            // Between the points and the sun (swept, widened by the disc).
            float along = max(dot(v, SunDir.xyz), 0.0);
            float d = length(v - SunDir.xyz * along);
            // The margin covers the penumbrae widened to the pixel footprint.
            if (d <= radius * 1.25 + b.w + along * tanA * 1.5)
            {
                uint slot;
                InterlockedAdd(ShadowCount, 1u, slot);
                if (slot < MAX_TILE_OBJECTS)
                    ShadowList[slot] = j;
            }
            // Close enough to occlude the points' hemispheres.
            if (length(v) <= radius + b.w + range)
            {
                uint slot;
                InterlockedAdd(AoCount, 1u, slot);
                if (slot < MAX_TILE_OBJECTS)
                    AoList[slot] = j;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (!inside)
        return;
    if (!lit)
    {
        LightVisOut[index] = uint2(PackSunVisibility(float3(1.0, 1.0, 1.0)), f32tof16(1.0));
        return;
    }

    // ---- Sun visibility -----------------------------------------------------------
    // Objects are convex: a surface facing away from the sun is in its own
    // shadow, and one facing it is never shadowed by its own object.
    float sunAngle = acos(clamp(SunDir.w, -1.0, 1.0));
    // At least a pixel and a half of this surface, measured across the
    // steepest direction (a surface seen at a grazing angle stretches a pixel;
    // the stretch is capped at 4x). Without temporal upscaling, render pixels
    // are upscaled to blocks of screen pixels and a narrow transition shows
    // the render grid as stair steps: two and a half pixels then (ADR 0038).
    // With it, the jittered frames resolve the outline below a pixel.
    float3 viewDir = RenderRayDir(float2(id.xy) + 0.5);
    float viewDistance = g.depth / max(dot(viewDir, CamFwd.xyz), 1.0e-4);
    float filterPixels = (Counts.w & FLAG_TEMPORAL) != 0u ? 1.5 : 2.5;
    float filterWidth = filterPixels * viewDistance * Footprint.x / max(abs(dot(ng, viewDir)), 0.25);
    float3 visibility = float3(0.0, 0.0, 0.0);
    float3 shadowPoint = p + ng * (2.0e-4 * g.depth + 1.0e-3);
    if (dot(ng, SunDir.xyz) > 0.0)
    {
        visibility = float3(1.0, 1.0, 1.0);
        uint listed = min(ShadowCount, (uint)MAX_TILE_OBJECTS);
        [loop] for (uint k = 0u; k < listed && MaxOf(visibility) > 0.0; ++k)
        {
            uint i = ShadowList[k];
            if (i == g.obj)
                continue;
            visibility *= OccluderVisibility(i, shadowPoint, tanA, sunAngle, filterWidth);
        }
    }

    // ---- Contact occlusion ---------------------------------------------------------
    float open = 1.0;
    uint near = min(AoCount, (uint)MAX_TILE_OBJECTS);
    float3 aoPoint = p + ng * 1.0e-3;
    [loop] for (uint a = 0u; a < near; ++a)
    {
        uint i = AoList[a];
        if (i == g.obj)
            continue;
        open *= 1.0 - ContactOcclusion(i, aoPoint, ng, range);
    }
    LightVisOut[index] = uint2(PackSunVisibility(visibility), f32tof16(saturate(open)));
}
