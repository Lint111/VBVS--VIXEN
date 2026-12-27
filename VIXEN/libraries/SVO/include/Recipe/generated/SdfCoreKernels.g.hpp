#pragma once
// GENERATED from SdfCoreKernels.cs by the kernel-framework C++ emitter.
// Do not edit; regenerate via --recipe-kernels-cpp.
#include <glm/glm.hpp>
#include <cstdint>
#include <bit>
#include "GlyphOutlineInstance.g.hpp"
#include "PathInstance.g.hpp"

namespace Yeroket::Sdf::Generated {}
namespace Yeroket::Sdf::Kernels {
using namespace Yeroket::Sdf::Generated;

inline float RecipeRootProbe(float beforeD, float d, float afterD, float span) noexcept {
    float slope = (afterD - beforeD) / (2.0f * span);
    float curvature = (afterD - 2.0f * d + beforeD) / (span * span);
    if (curvature > 1e-8f && slope < 0.0f) {
        float disc = slope * slope - 2.0f * curvature * d;
        if (disc >= 0.0f) return (-slope - std::sqrt(disc)) / curvature;
    }
    return 0.0f;
}
inline float RecipeBracketRoot(float loT, float hiT, float loD, float hiD) noexcept {
    float t = glm::clamp(loD / (loD - hiD), 0.0f, 1.0f);
    return glm::mix(loT, hiT, t);
}
inline float RecipeLength(glm::vec2 v) noexcept {
    float squared = v.x * v.x + v.y * v.y;
    return std::sqrt(squared);
}
inline float RecipeLength(glm::vec3 v) noexcept {
    float squared = v.x * v.x + v.y * v.y + v.z * v.z;
    return std::sqrt(squared);
}
inline float SdfCore_GlyphOutline(glm::vec3 p, GlyphOutlineInstance glyph) noexcept {
    float minimumDistance = 1.0e20f;
    uint32_t crossings = 0u;
    int32_t winding = 0;
    int32_t segmentCount = (int32_t)glm::min(glyph.SegmentCount, (uint32_t)static_cast<int32_t>(64));
    bool checkWinding = p.x >= glyph.BoundsMin.X && p.x <= glyph.BoundsMax.X && p.y >= glyph.BoundsMin.Y && p.y <= glyph.BoundsMax.Y;
    for (int32_t segmentIndex = 0; segmentIndex < static_cast<int32_t>(64); ++segmentIndex)
    {
        if (segmentIndex < segmentCount)
        {
            PathSegment segment = glyph.Segments[segmentIndex];
            glm::vec2 p0 = glm::vec2(segment.P0.X, segment.P0.Y);
            glm::vec2 p1 = glm::vec2(segment.P1.X, segment.P1.Y);
            glm::vec2 p2 = glm::vec2(segment.P2.X, segment.P2.Y);
            glm::vec2 p3 = glm::vec2(segment.P3.X, segment.P3.Y);
            glm::vec2 previous = p0;
            for (int32_t sampleIndex = 1; sampleIndex <= 16; ++sampleIndex)
            {
                float t = (float)sampleIndex / 16.0f;
                float u = 1.0f - t;
                glm::vec2 current = glm::vec2(0.0f, 0.0f);
                if (segment.Kind == 0u)
                {
                    current = p0 * u + p1 * t;
                }
                else
                {
                    if (segment.Kind == 1u)
                    {
                        current = p0 * (u * u) + p1 * (2.0f * u * t) + p2 * (t * t);
                    }
                    else
                    {
                        current = p0 * (u * u * u) + p1 * (3.0f * u * u * t) + p2 * (3.0f * u * t * t) + p3 * (t * t * t);
                    }
                }
                glm::vec2 edge = current - previous;
                float edgeLengthSquared = edge.x * edge.x + edge.y * edge.y;
                float projection = (edgeLengthSquared > 0.0f ? ((p.x - previous.x) * edge.x + (p.y - previous.y) * edge.y) / edgeLengthSquared : 0.0f);
                if (projection < 0.0f)
                {
                    projection = 0.0f;
                }
                if (projection > 1.0f)
                {
                    projection = 1.0f;
                }
                glm::vec2 closest = previous + edge * projection;
                float distance = RecipeLength(glm::vec2(p.x - closest.x, p.y - closest.y));
                if (distance < minimumDistance)
                {
                    minimumDistance = distance;
                }
                if (checkWinding && ((previous.y <= p.y && current.y > p.y) || (previous.y > p.y && current.y <= p.y)))
                {
                    float crossingX = previous.x + (p.y - previous.y) * (current.x - previous.x) / (current.y - previous.y);
                    if (crossingX > p.x)
                    {
                        crossings += 1u;
                        winding += (current.y > previous.y ? 1 : -1);
                    }
                }
                previous = current;
            }
        }
    }
    bool inside = checkWinding && ((glyph.FillRule == 1u ? (crossings & 1u) != 0u : winding != 0));
    return (inside ? -minimumDistance : minimumDistance);
}

inline float SdfCore_PathDistance(glm::vec3 p, PathInstance path) noexcept {
    glm::vec3 query = p;
    if (path.Dimension == 2u)
    {
        query.z = 0.0f;
    }
    int32_t segmentCount = (int32_t)path.SegmentCount;
    if (segmentCount > static_cast<int32_t>(256))
    {
        segmentCount = static_cast<int32_t>(256);
    }
    float bestDistanceSquared = 1.0e20f;
    glm::vec3 bestPoint = glm::vec3(0.0f, 0.0f, 0.0f);
    for (int32_t segmentIndex = 0; segmentIndex < static_cast<int32_t>(256); ++segmentIndex)
    {
        if (segmentIndex < segmentCount)
        {
            PathSegment segment = path.Segments[segmentIndex];
            glm::vec3 p0 = glm::vec3(segment.P0.X, segment.P0.Y, segment.P0.Z);
            glm::vec3 p1 = glm::vec3(segment.P1.X, segment.P1.Y, segment.P1.Z);
            glm::vec3 p2 = glm::vec3(segment.P2.X, segment.P2.Y, segment.P2.Z);
            glm::vec3 p3 = glm::vec3(segment.P3.X, segment.P3.Y, segment.P3.Z);
            for (int32_t seedIndex = 0; seedIndex < 5; ++seedIndex)
            {
                float t = (float)seedIndex * 0.25f;
                for (int32_t iteration = 0; iteration < 8; ++iteration)
                {
                    float u = 1.0f - t;
                    glm::vec3 point = glm::vec3(0.0f, 0.0f, 0.0f);
                    glm::vec3 tangent = glm::vec3(0.0f, 0.0f, 0.0f);
                    glm::vec3 secondDerivative = glm::vec3(0.0f, 0.0f, 0.0f);
                    if (segment.Kind == static_cast<uint32_t>(0))
                    {
                        point = p0 * u + p1 * t;
                        tangent = p1 - p0;
                        secondDerivative = glm::vec3(0.0f, 0.0f, 0.0f);
                    }
                    else
                    {
                        if (segment.Kind == static_cast<uint32_t>(1))
                        {
                            point = p0 * (u * u) + p1 * (2.0f * u * t) + p2 * (t * t);
                            tangent = (p1 - p0) * (2.0f * u) + (p2 - p1) * (2.0f * t);
                            secondDerivative = (p0 - p1 * 2.0f + p2) * 2.0f;
                        }
                        else
                        {
                            point = p0 * (u * u * u) + p1 * (3.0f * u * u * t) + p2 * (3.0f * u * t * t) + p3 * (t * t * t);
                            tangent = (p1 - p0) * (3.0f * u * u) + (p2 - p1) * (6.0f * u * t) + (p3 - p2) * (3.0f * t * t);
                            secondDerivative = (p0 - p1 * 2.0f + p2) * (6.0f * u) + (p1 - p2 * 2.0f + p3) * (6.0f * t);
                        }
                    }
                    glm::vec3 offset = point - query;
                    float numerator = offset.x * tangent.x + offset.y * tangent.y + offset.z * tangent.z;
                    float denominator = tangent.x * tangent.x + tangent.y * tangent.y + tangent.z * tangent.z + offset.x * secondDerivative.x + offset.y * secondDerivative.y + offset.z * secondDerivative.z;
                    if (denominator > 1.0e-12f || denominator < -1.0e-12f)
                    {
                        float nextT = t - numerator / denominator;
                        if (nextT < 0.0f)
                        {
                            nextT = 0.0f;
                        }
                        if (nextT > 1.0f)
                        {
                            nextT = 1.0f;
                        }
                        t = nextT;
                    }
                }
                float oneMinusT = 1.0f - t;
                glm::vec3 candidate = glm::vec3(0.0f, 0.0f, 0.0f);
                if (segment.Kind == static_cast<uint32_t>(0))
                {
                    candidate = p0 * oneMinusT + p1 * t;
                }
                else
                {
                    if (segment.Kind == static_cast<uint32_t>(1))
                    {
                        candidate = p0 * (oneMinusT * oneMinusT) + p1 * (2.0f * oneMinusT * t) + p2 * (t * t);
                    }
                    else
                    {
                        candidate = p0 * (oneMinusT * oneMinusT * oneMinusT) + p1 * (3.0f * oneMinusT * oneMinusT * t) + p2 * (3.0f * oneMinusT * t * t) + p3 * (t * t * t);
                    }
                }
                glm::vec3 difference = query - candidate;
                float distanceSquared = difference.x * difference.x + difference.y * difference.y + difference.z * difference.z;
                if (distanceSquared < bestDistanceSquared)
                {
                    bestDistanceSquared = distanceSquared;
                    bestPoint = candidate;
                }
            }
        }
    }
    if (path.Closed != 0u && segmentCount > 0)
    {
        PathSegment firstSegment = path.Segments[0];
        PathSegment lastSegment = path.Segments[segmentCount - 1];
        glm::vec3 firstPoint = glm::vec3(firstSegment.P0.X, firstSegment.P0.Y, firstSegment.P0.Z);
        glm::vec3 lastPoint = glm::vec3(0.0f, 0.0f, 0.0f);
        if (lastSegment.Kind == static_cast<uint32_t>(0))
        {
            lastPoint = glm::vec3(lastSegment.P1.X, lastSegment.P1.Y, lastSegment.P1.Z);
        }
        else
        {
            if (lastSegment.Kind == static_cast<uint32_t>(1))
            {
                lastPoint = glm::vec3(lastSegment.P2.X, lastSegment.P2.Y, lastSegment.P2.Z);
            }
            else
            {
                lastPoint = glm::vec3(lastSegment.P3.X, lastSegment.P3.Y, lastSegment.P3.Z);
            }
        }
        glm::vec3 closingEdge = firstPoint - lastPoint;
        float edgeLengthSquared = closingEdge.x * closingEdge.x + closingEdge.y * closingEdge.y + closingEdge.z * closingEdge.z;
        float projection = (edgeLengthSquared > 0.0f ? ((query.x - lastPoint.x) * closingEdge.x + (query.y - lastPoint.y) * closingEdge.y + (query.z - lastPoint.z) * closingEdge.z) / edgeLengthSquared : 0.0f);
        if (projection < 0.0f)
        {
            projection = 0.0f;
        }
        if (projection > 1.0f)
        {
            projection = 1.0f;
        }
        glm::vec3 closingPoint = lastPoint + closingEdge * projection;
        glm::vec3 closingDifference = query - closingPoint;
        float closingDistanceSquared = closingDifference.x * closingDifference.x + closingDifference.y * closingDifference.y + closingDifference.z * closingDifference.z;
        if (closingDistanceSquared < bestDistanceSquared)
        {
            bestDistanceSquared = closingDistanceSquared;
            bestPoint = closingPoint;
        }
    }
    glm::vec3 nearestDifference = query - bestPoint;
    float minimumDistance = RecipeLength(nearestDifference);
    if (path.Dimension != 2u || path.Closed == 0u)
    {
        return minimumDistance;
    }
    uint32_t crossings = 0u;
    int32_t winding = 0;
    for (int32_t segmentIndex = 0; segmentIndex < static_cast<int32_t>(256); ++segmentIndex)
    {
        if (segmentIndex < segmentCount)
        {
            PathSegment segment = path.Segments[segmentIndex];
            glm::vec2 p0 = glm::vec2(segment.P0.X, segment.P0.Y);
            glm::vec2 p1 = glm::vec2(segment.P1.X, segment.P1.Y);
            glm::vec2 p2 = glm::vec2(segment.P2.X, segment.P2.Y);
            glm::vec2 p3 = glm::vec2(segment.P3.X, segment.P3.Y);
            glm::vec2 previous = p0;
            for (int32_t sampleIndex = 1; sampleIndex <= 16; ++sampleIndex)
            {
                float t = (float)sampleIndex / 16.0f;
                float u = 1.0f - t;
                glm::vec2 current = glm::vec2(0.0f, 0.0f);
                if (segment.Kind == static_cast<uint32_t>(0))
                {
                    current = p0 * u + p1 * t;
                }
                else
                {
                    if (segment.Kind == static_cast<uint32_t>(1))
                    {
                        current = p0 * (u * u) + p1 * (2.0f * u * t) + p2 * (t * t);
                    }
                    else
                    {
                        current = p0 * (u * u * u) + p1 * (3.0f * u * u * t) + p2 * (3.0f * u * t * t) + p3 * (t * t * t);
                    }
                }
                if ((previous.y <= query.y && current.y > query.y) || (previous.y > query.y && current.y <= query.y))
                {
                    float crossingX = previous.x + (query.y - previous.y) * (current.x - previous.x) / (current.y - previous.y);
                    if (crossingX > query.x)
                    {
                        crossings += 1u;
                        winding += (current.y > previous.y ? 1 : -1);
                    }
                }
                previous = current;
            }
        }
    }
    if (segmentCount > 0)
    {
        PathSegment firstSegment = path.Segments[0];
        PathSegment lastSegment = path.Segments[segmentCount - 1];
        glm::vec2 previous = glm::vec2((lastSegment.Kind == static_cast<uint32_t>(0) ? lastSegment.P1.X : (lastSegment.Kind == static_cast<uint32_t>(1) ? lastSegment.P2.X : lastSegment.P3.X)), (lastSegment.Kind == static_cast<uint32_t>(0) ? lastSegment.P1.Y : (lastSegment.Kind == static_cast<uint32_t>(1) ? lastSegment.P2.Y : lastSegment.P3.Y)));
        glm::vec2 current = glm::vec2(firstSegment.P0.X, firstSegment.P0.Y);
        if ((previous.y <= query.y && current.y > query.y) || (previous.y > query.y && current.y <= query.y))
        {
            float crossingX = previous.x + (query.y - previous.y) * (current.x - previous.x) / (current.y - previous.y);
            if (crossingX > query.x)
            {
                crossings += 1u;
                winding += (current.y > previous.y ? 1 : -1);
            }
        }
    }
    bool inside = (path.FillRule == 1u ? (crossings & 1u) != 0u : winding != 0);
    return (inside ? -minimumDistance : minimumDistance);
}

inline float SdfCore_Sphere(glm::vec3 p, glm::vec3 center, float radius) noexcept {
    return RecipeLength(p - center) - radius;
}

inline float SdfCore_Union(float a, float b) noexcept {
    return glm::min(a, b);
}

inline float SdfCore_Box(glm::vec3 p, glm::vec3 b) noexcept {
    glm::vec3 q = glm::abs(p) - b;
    return RecipeLength(glm::max(q, 0.0f)) + glm::min(glm::max(q.x, glm::max(q.y, q.z)), 0.0f);
}

inline float SdfCore_SmoothUnion(float a, float b, float k) noexcept {
    float h = glm::clamp(0.5f + 0.5f * (b - a) / k, 0.0f, 1.0f);
    return glm::mix(b, a, h) - k * h * (1.0f - h);
}

inline glm::vec3 SdfCore_MirrorX(glm::vec3 p) noexcept {
    return glm::vec3(glm::abs(p.x), p.y, p.z);
}

inline glm::vec3 SdfCore_MirrorY(glm::vec3 p) noexcept {
    return glm::vec3(p.x, glm::abs(p.y), p.z);
}

inline glm::vec3 SdfCore_MirrorZ(glm::vec3 p) noexcept {
    return glm::vec3(p.x, p.y, glm::abs(p.z));
}

inline glm::vec3 SdfCore_Elongate(glm::vec3 p, glm::vec3 h) noexcept {
    return p - glm::clamp(p, -h, h);
}

inline glm::vec3 SdfCore_Revolution(glm::vec3 p, glm::vec3 center, float offset) noexcept {
    glm::vec3 pp = p - center;
    glm::vec2 q = glm::vec2(RecipeLength(glm::vec2(pp.x, pp.z)) - offset, pp.y);
    return glm::vec3(q.x, q.y, 0) + center;
}

inline glm::vec3 SdfCore_Twist(glm::vec3 p, float k) noexcept {
    float c = glm::cos(k * p.y);
    float s = glm::sin(k * p.y);
    glm::vec2 q = glm::vec2(c * p.x - s * p.z, s * p.x + c * p.z);
    return glm::vec3(q.x, p.y, q.y);
}

inline glm::vec3 SdfCore_Bend(glm::vec3 p, float k) noexcept {
    float c = glm::cos(k * p.x);
    float s = glm::sin(k * p.x);
    glm::vec2 q = glm::vec2(c * p.x - s * p.y, s * p.x + c * p.y);
    return glm::vec3(q.x, q.y, p.z);
}

inline glm::vec3 SdfCore_RepeatInfinite(glm::vec3 p, glm::vec3 spacing) noexcept {
    return glm::mod(glm::abs(p) + spacing * 0.5f, spacing) - spacing * 0.5f;
}

inline glm::vec3 SdfCore_RepeatLimited(glm::vec3 p, float spacing, glm::vec3 limit) noexcept {
    return p - spacing * glm::clamp(glm::round(p / spacing), -limit, limit);
}

inline glm::vec3 SdfCore_Transform(glm::vec3 p, glm::vec3 translation, glm::vec4 invRotXYZW, glm::vec3 invScale) noexcept {
    glm::vec3 v = p - translation;
    glm::vec3 qv = glm::vec3(invRotXYZW.x, invRotXYZW.y, invRotXYZW.z);
    float qw = invRotXYZW.w;
    glm::vec3 t = 2.0f * glm::cross(qv, v);
    glm::vec3 rotated = v + qw * t + glm::cross(qv, t);
    return rotated * invScale;
}

inline glm::vec3 SdfCore_TransformTurnedByStack(glm::vec3 p, glm::vec3 translation, float rotationX, float rotationY, float rotationZ, float rotationW, glm::vec3 invScale) noexcept {
    float lengthSquared = rotationX * rotationX + rotationY * rotationY + rotationZ * rotationZ + rotationW * rotationW;
    float unit = ((lengthSquared > 1e-12f) ? 1.0f / glm::sqrt(glm::max(lengthSquared, 1e-12f)) : 0.0f);
    glm::vec3 qv = glm::vec3(-rotationX * unit, -rotationY * unit, -rotationZ * unit);
    float qw = rotationW * unit;
    glm::vec3 v = p - translation;
    glm::vec3 t = 2.0f * glm::cross(qv, v);
    glm::vec3 rotated = v + qw * t + glm::cross(qv, t);
    return rotated * invScale;
}

inline glm::vec3 SdfCore_InterpolateTransform(glm::vec3 p, float t, glm::vec3 fromPosition, glm::vec4 fromRotation, glm::vec3 fromScale, glm::vec3 toPosition, glm::vec4 toRotation, glm::vec3 toScale) noexcept {
    float s = ((t > 0.0f) ? glm::min(t, 1.0f) : 0.0f);
    float r = 1.0f - s;
    float a2 = fromRotation.x * fromRotation.x + fromRotation.y * fromRotation.y + fromRotation.z * fromRotation.z + fromRotation.w * fromRotation.w;
    float b2 = toRotation.x * toRotation.x + toRotation.y * toRotation.y + toRotation.z * toRotation.z + toRotation.w * toRotation.w;
    float aIs = glm::step(1e-12f, a2);
    float bIs = glm::step(1e-12f, b2);
    float ax = fromRotation.x * aIs;
    float ay = fromRotation.y * aIs;
    float az = fromRotation.z * aIs;
    float aw = fromRotation.w * aIs + (1.0f - aIs);
    float bx = toRotation.x * bIs;
    float by = toRotation.y * bIs;
    float bz = toRotation.z * bIs;
    float bw = toRotation.w * bIs + (1.0f - bIs);
    float along = ax * bx + ay * by + az * bz + aw * bw;
    float shortWay = 2.0f * glm::step(-1e-30f, along) - 1.0f;
    float aUnit = 1.0f / glm::sqrt(a2 * aIs + (1.0f - aIs));
    float bUnit = shortWay / glm::sqrt(b2 * bIs + (1.0f - bIs));
    float c = glm::min(along * aUnit * bUnit, 1.0f) - 1.0f;
    glm::vec2 part = glm::vec2(r, s);
    glm::vec2 squared = part * part;
    glm::vec2 w = 1.0f + ((1.8529811f / 136.0f) * squared - 1.8529811f * 8.0f / 17.0f) * c;
    w = 1.0f + ((1.0f / 105.0f) * squared - 7.0f / 15.0f) * (c * w);
    w = 1.0f + ((1.0f / 78.0f) * squared - 6.0f / 13.0f) * (c * w);
    w = 1.0f + ((1.0f / 55.0f) * squared - 5.0f / 11.0f) * (c * w);
    w = 1.0f + ((1.0f / 36.0f) * squared - 4.0f / 9.0f) * (c * w);
    w = 1.0f + ((1.0f / 21.0f) * squared - 3.0f / 7.0f) * (c * w);
    w = 1.0f + ((1.0f / 10.0f) * squared - 2.0f / 5.0f) * (c * w);
    w = 1.0f + ((1.0f / 3.0f) * squared - 1.0f / 3.0f) * (c * w);
    w = w * part;
    float wa = w.x * aUnit;
    float wb = w.y * bUnit;
    glm::vec3 qv = glm::vec3(-(ax * wa + bx * wb), -(ay * wa + by * wb), -(az * wa + bz * wb));
    float qw = aw * wa + bw * wb;
    glm::vec3 at = glm::vec3(fromPosition.x * r + toPosition.x * s, fromPosition.y * r + toPosition.y * s, fromPosition.z * r + toPosition.z * s);
    glm::vec3 scale = glm::vec3(fromScale.x * r + toScale.x * s, fromScale.y * r + toScale.y * s, fromScale.z * r + toScale.z * s);
    glm::vec3 v = p - at;
    glm::vec3 u = (2.0f / (qv.x * qv.x + qv.y * qv.y + qv.z * qv.z + qw * qw)) * glm::cross(qv, v);
    glm::vec3 rotated = v + qw * u + glm::cross(qv, u);
    return rotated / scale;
}

inline float SdfCore_Intersect(float a, float b) noexcept {
    return glm::max(a, b);
}

inline float SdfCore_Subtract(float a, float b) noexcept {
    return glm::max(a, -b);
}

inline float SdfCore_Xor(float a, float b) noexcept {
    return glm::max(glm::min(a, b), -glm::max(a, b));
}

inline float SdfCore_SmoothIntersect(float a, float b, float k) noexcept {
    float h = glm::clamp(0.5f - 0.5f * (b - a) / k, 0.0f, 1.0f);
    return glm::mix(b, a, h) + k * h * (1.0f - h);
}

inline float SdfCore_SmoothSubtract(float a, float b, float k) noexcept {
    float h = glm::clamp(0.5f - 0.5f * (b + a) / k, 0.0f, 1.0f);
    return glm::mix(a, -b, h) + k * h * (1.0f - h);
}

inline float SdfCore_SmoothMax(float a, float b, float k) noexcept {
    float h = glm::max(k - glm::abs(a - b), 0.0f) / k;
    return glm::max(a, b) + h * h * h * k * (1.0f / 6.0f);
}

inline float SdfCore_SmoothUnionCubic(float a, float b, float k) noexcept {
    float h = glm::max(k - glm::abs(a - b), 0.0f) / k;
    return glm::min(a, b) - h * h * h * k * (1.0f / 6.0f);
}

inline float SdfCore_SmoothIntersectCubic(float a, float b, float k) noexcept {
    float h = glm::max(k - glm::abs(a - b), 0.0f) / k;
    return glm::max(a, b) + h * h * h * k * (1.0f / 6.0f);
}

inline float SdfCore_SmoothSubtractCubic(float a, float b, float k) noexcept {
    float h = glm::max(k - glm::abs(-b - a), 0.0f) / k;
    return glm::max(a, -b) + h * h * h * k * (1.0f / 6.0f);
}

inline float SdfCore_Round(float d, float r) noexcept {
    return d - r;
}

inline float SdfCore_Onion(float d, float r) noexcept {
    return glm::abs(d) - r;
}

inline float SdfCore_BoxRounded(glm::vec3 p, glm::vec3 halfExtents, float roundRadius) noexcept {
    glm::vec3 q = glm::abs(p) - halfExtents + roundRadius;
    return RecipeLength(glm::max(q, 0.0f)) + glm::min(glm::max(q.x, glm::max(q.y, q.z)), 0.0f) - roundRadius;
}

inline float SdfCore_Capsule(glm::vec3 p, float height, float radius) noexcept {
    glm::vec3 localP = p;
    localP.y -= glm::clamp(localP.y, -height, height);
    return RecipeLength(localP) - radius;
}

inline float SdfCore_Cylinder(glm::vec3 p, float height, float radius) noexcept {
    glm::vec2 d = glm::vec2(RecipeLength(glm::vec2(p.x, p.z)) - radius, glm::abs(p.y) - height);
    return glm::min(glm::max(d.x, d.y), 0.0f) + RecipeLength(glm::max(d, 0.0f));
}

inline float SdfCore_Plane(glm::vec3 p, glm::vec3 normal, float distance) noexcept {
    return glm::dot(p, normal) + distance;
}

inline float SdfCore_Torus(glm::vec3 p, float majorRadius, float minorRadius) noexcept {
    glm::vec2 q = glm::vec2(RecipeLength(glm::vec2(p.x, p.z)) - majorRadius, p.y);
    return RecipeLength(q) - minorRadius;
}

inline float SdfCore_Ellipsoid(glm::vec3 p, glm::vec3 radii) noexcept {
    glm::vec3 safeRadii = glm::max(radii, 0.0001f);
    float k0 = RecipeLength(p / safeRadii);
    float k1 = RecipeLength(p / (safeRadii * safeRadii));
    return k0 * (k0 - 1.0f) / glm::max(k1, 0.0001f);
}

inline float SdfCore_HollowCylinder(glm::vec3 p, float halfLen, float outerR, float wall) noexcept {
    glm::vec2 d = glm::vec2(RecipeLength(glm::vec2(p.x, p.z)) - outerR, glm::abs(p.y) - halfLen);
    float cyl = glm::min(glm::max(d.x, d.y), 0.0f) + RecipeLength(glm::max(d, 0.0f));
    return glm::abs(cyl) - wall;
}

inline float SdfCore_TaperedCylinder(glm::vec3 p, float height, float r1, float r2) noexcept {
    glm::vec2 q = glm::vec2(RecipeLength(glm::vec2(p.x, p.z)), p.y);
    glm::vec2 k1 = glm::vec2(r2, height);
    glm::vec2 k2 = glm::vec2(r2 - r1, 2.0f * height);
    glm::vec2 ca = glm::vec2(q.x - glm::min(q.x, ((q.y < 0.0f) ? r1 : r2)), glm::abs(q.y) - height);
    glm::vec2 cb = q - k1 + k2 * glm::clamp(glm::dot(k1 - q, k2) / glm::dot(k2, k2), 0.0f, 1.0f);
    float s = ((cb.x < 0.0f && ca.y < 0.0f) ? -1.0f : 1.0f);
    return s * glm::sqrt(glm::min(glm::dot(ca, ca), glm::dot(cb, cb)));
}

inline float SdfCore_Cone(glm::vec3 p, glm::vec2 angle, float height) noexcept {
    glm::vec2 q = height * glm::vec2(angle.x / angle.y, -1.0f);
    glm::vec2 w = glm::vec2(RecipeLength(glm::vec2(p.x, p.z)), p.y);
    glm::vec2 a = w - q * glm::clamp(glm::dot(w, q) / glm::dot(q, q), 0.0f, 1.0f);
    glm::vec2 b = w - q * glm::vec2(glm::clamp(w.x / q.x, 0.0f, 1.0f), 1.0f);
    float k = glm::sign(q.y);
    float d = glm::min(glm::dot(a, a), glm::dot(b, b));
    float s = glm::max(k * (w.x * q.y - w.y * q.x), k * (w.y - q.y));
    return glm::sqrt(d) * glm::sign(s);
}

inline float SdfCore_CappedTorus(glm::vec3 p, glm::vec2 sc, float majorRadius, float minorRadius) noexcept {
    glm::vec3 localP = p;
    localP.x = glm::abs(localP.x);
    float k = ((sc.y * localP.x > sc.x * localP.z) ? glm::dot(glm::vec2(localP.x, localP.z), sc) : RecipeLength(glm::vec2(localP.x, localP.z)));
    return glm::sqrt(glm::dot(localP, localP) + majorRadius * majorRadius - 2.0f * majorRadius * k) - minorRadius;
}

inline float SdfCore_Link(glm::vec3 p, float halfLength, float majorRadius, float minorRadius) noexcept {
    glm::vec3 q = glm::vec3(p.x, glm::max(glm::abs(p.y) - halfLength, 0.0f), p.z);
    return RecipeLength(glm::vec2(RecipeLength(glm::vec2(q.x, q.y)) - majorRadius, q.z)) - minorRadius;
}

inline float SdfCore_TriangularPrism(glm::vec3 p, glm::vec2 h) noexcept {
    glm::vec3 q = glm::abs(p);
    return glm::max(q.z - h.y, glm::max(q.x * 0.866025f + p.y * 0.5f, -p.y) - h.x * 0.5f);
}

inline float SdfCore_HexPrism(glm::vec3 p, glm::vec2 h) noexcept {
    float k0 = 0.8660254f;
    float kz = 0.57735f;
    glm::vec3 q = glm::abs(p);
    float dotVal = glm::min(glm::dot(glm::vec2(-k0, 0.5f), glm::vec2(q.x, q.z)), 0.0f);
    q.x -= 2.0f * dotVal * (-k0);
    q.z -= 2.0f * dotVal * 0.5f;
    glm::vec2 d = glm::vec2(RecipeLength(glm::vec2(q.x, q.z) - glm::vec2(glm::clamp(q.x, -kz * h.x, kz * h.x), h.x)) * glm::sign(q.z - h.x), q.y - h.y);
    return glm::min(glm::max(d.x, d.y), 0.0f) + RecipeLength(glm::max(d, 0.0f));
}

inline float SdfCore_Pyramid(glm::vec3 p, float height) noexcept {
    float m2 = height * height + 0.25f;
    glm::vec3 q = glm::vec3(glm::abs(p.x), p.y, glm::abs(p.z));
    q = ((q.z > q.x) ? glm::vec3(q.z, q.y, q.x) : q);
    q.x -= 0.5f;
    q.z -= 0.5f;
    glm::vec3 a = glm::vec3(q.z, height * q.y - 0.5f * q.x, height * q.x + 0.5f * q.y);
    float s = glm::max(-a.x, 0.0f);
    float t = glm::clamp((a.y - 0.5f * q.z) / (m2 + 0.25f), 0.0f, 1.0f);
    float da = m2 * (a.x + s) * (a.x + s) + a.y * a.y;
    float db = m2 * (a.x + 0.5f * t) * (a.x + 0.5f * t) + (a.y - m2 * t) * (a.y - m2 * t);
    float d2 = ((glm::min(a.y, -a.x * m2 - a.y * 0.5f) > 0.0f) ? 0.0f : glm::min(da, db));
    return glm::sqrt((d2 + a.z * a.z) / m2) * glm::sign(glm::max(a.z, -q.y));
}

inline float SdfCore_Segment(glm::vec3 p, glm::vec3 a, glm::vec3 b, float radius) noexcept {
    glm::vec3 pa = p - a;
    glm::vec3 ba = b - a;
    float h = glm::clamp(glm::dot(pa, ba) / glm::dot(ba, ba), 0.0f, 1.0f);
    return RecipeLength(pa - ba * h) - radius;
}

inline float SdfCore_FakeRoundCone(glm::vec3 p, float r1, float r2, float height) noexcept {
    glm::vec2 q = glm::vec2(RecipeLength(glm::vec2(p.x, p.z)), p.y);
    float h = glm::clamp(q.y / height, 0.0f, 1.0f);
    float r = glm::mix(r1, r2, h);
    return RecipeLength(glm::vec2(q.x, q.y - height * h)) - r;
}

inline float SdfCore_RoundCone(glm::vec3 p, float r1, float r2, float height) noexcept {
    glm::vec2 q = glm::vec2(RecipeLength(glm::vec2(p.x, p.z)), p.y);
    float b = (r1 - r2) / height;
    float a = glm::sqrt(1.0f - b * b);
    float k = glm::dot(q, glm::vec2(-b, a));
    float regionA = RecipeLength(q) - r1;
    float regionB = RecipeLength(q - glm::vec2(0.0f, height)) - r2;
    float regionC = glm::dot(q, glm::vec2(a, b)) - r1;
    float d = ((k < 0.0f) ? regionA : regionC);
    d = ((k > a * height) ? regionB : d);
    return d;
}

inline float SdfCore_MathSin(float x, float frequency, float phase, float amplitude) noexcept {
    return glm::sin(x * frequency + phase) * amplitude;
}

inline float SdfCore_MathCos(float x, float frequency, float phase, float amplitude) noexcept {
    return glm::cos(x * frequency + phase) * amplitude;
}

inline float SdfCore_MathSmoothstep(float x, float edge0, float edge1) noexcept {
    return glm::smoothstep(edge0, edge1, x);
}

inline float SdfCore_MathRemap(float x, float inMin, float inMax, float outMin, float outMax) noexcept {
    return outMin + (x - inMin) / glm::max(inMax - inMin, 1e-8f) * (outMax - outMin);
}

inline float SdfCore_MathClamp(float x, float lo, float hi) noexcept {
    return glm::clamp(x, lo, hi);
}

inline float SdfCore_MathAbs(float x) noexcept {
    return glm::abs(x);
}

inline float SdfCore_MathFrac(float x) noexcept {
    return glm::fract(x);
}

inline float SdfCore_MathPow(float x, float power) noexcept {
    return glm::pow(glm::abs(x), power) * glm::sign(x);
}

inline float SdfCore_MathSqrt(float x) noexcept {
    return glm::sqrt(glm::abs(x));
}

inline float SdfCore_MathNegate(float x) noexcept {
    return -x;
}

inline float SdfCore_MathStep(float x, float edge) noexcept {
    return glm::step(edge, x);
}

inline float SdfCore_MathSign(float x) noexcept {
    return glm::sign(x);
}

inline float SdfCore_MathSaturate(float x) noexcept {
    return glm::clamp(x, 0.0f, 1.0f);
}

inline float SdfCore_MathExp(float x) noexcept {
    return glm::exp(x);
}

inline float SdfCore_MathLog(float x) noexcept {
    return glm::log(glm::max(x, 1e-30f));
}

inline float SdfCore_MathLog2(float x) noexcept {
    return glm::log2(glm::max(x, 1e-30f));
}

inline float SdfCore_MathAdd(float a, float b) noexcept {
    return a + b;
}

inline float SdfCore_MathSub(float a, float b) noexcept {
    return a - b;
}

inline float SdfCore_MathMul(float a, float b) noexcept {
    return a * b;
}

inline float SdfCore_MathDiv(float a, float b) noexcept {
    return (b != 0.0f ? a / b : 0.0f);
}

inline float SdfCore_MathMin(float a, float b) noexcept {
    return glm::min(a, b);
}

inline float SdfCore_MathMax(float a, float b) noexcept {
    return glm::max(a, b);
}

inline float SdfCore_MathLerp(float a, float b, float t) noexcept {
    return glm::mix(a, b, t);
}

inline float SdfCore_Select(float cond, float a, float b, float thr) noexcept {
    return (cond > thr ? a : b);
}

inline float SdfCore_Displacement(float sdf, float disp, float scale) noexcept {
    return sdf + disp * scale;
}

inline glm::vec3 SdfCore_InterpolateFloat3(float t, glm::vec3 from, glm::vec3 to) noexcept {
    float s = ((t > 0.0f) ? glm::min(t, 1.0f) : 0.0f);
    float r = 1.0f - s;
    return glm::vec3(from.x * r + to.x * s, from.y * r + to.y * s, from.z * r + to.z * s);
}

inline glm::vec3 SdfCore_Float3Add(glm::vec3 a, glm::vec3 b) noexcept {
    return a + b;
}

inline glm::vec3 SdfCore_Float3Sub(glm::vec3 a, glm::vec3 b) noexcept {
    return a - b;
}

inline glm::vec3 SdfCore_Float3MulComponentWise(glm::vec3 a, glm::vec3 b) noexcept {
    return a * b;
}

inline glm::vec3 SdfCore_Float3Min(glm::vec3 a, glm::vec3 b) noexcept {
    return glm::min(a, b);
}

inline glm::vec3 SdfCore_Float3Max(glm::vec3 a, glm::vec3 b) noexcept {
    return glm::max(a, b);
}

inline glm::vec3 SdfCore_Float3ScalarMul(glm::vec3 v, float s) noexcept {
    return v * s;
}

inline float SdfCore_Float3Dot(glm::vec3 a, glm::vec3 b) noexcept {
    return glm::dot(a, b);
}

inline glm::vec3 SdfCore_Float3Normalize(glm::vec3 v) noexcept {
    float lenSq = v.x * v.x + v.y * v.y + v.z * v.z;
    float invLen = (lenSq < 1e-14f ? 0.0f : 1.0f / glm::sqrt(lenSq));
    return v * invLen;
}

inline uint32_t SdfCore_Hash32(uint32_t valueBits) noexcept {
    uint32_t x = valueBits;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

inline uint32_t SdfCore_Hash32Combine(uint32_t stateBits, uint32_t valueBits) noexcept {
    uint32_t x = (stateBits ^ valueBits) + 0x9e3779b9u;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

inline uint32_t SdfCore_U32Add(uint32_t a, uint32_t b) noexcept {
    return a + b;
}

inline uint32_t SdfCore_U32Sub(uint32_t a, uint32_t b) noexcept {
    return a - b;
}

inline uint32_t SdfCore_U32Mul(uint32_t a, uint32_t b) noexcept {
    return a * b;
}

inline uint32_t SdfCore_U32Min(uint32_t a, uint32_t b) noexcept {
    return glm::min(a, b);
}

inline uint32_t SdfCore_U32Max(uint32_t a, uint32_t b) noexcept {
    return glm::max(a, b);
}

inline uint32_t SdfCore_U32Equal(uint32_t a, uint32_t b) noexcept {
    return (a == b ? 1u : 0u);
}

inline uint32_t SdfCore_U32NotEqual(uint32_t a, uint32_t b) noexcept {
    return (a != b ? 1u : 0u);
}

inline uint32_t SdfCore_U32Less(uint32_t a, uint32_t b) noexcept {
    return (a < b ? 1u : 0u);
}

inline uint32_t SdfCore_U32LessEqual(uint32_t a, uint32_t b) noexcept {
    return (a <= b ? 1u : 0u);
}

inline uint32_t SdfCore_U32Greater(uint32_t a, uint32_t b) noexcept {
    return (a > b ? 1u : 0u);
}

inline uint32_t SdfCore_U32GreaterEqual(uint32_t a, uint32_t b) noexcept {
    return (a >= b ? 1u : 0u);
}

inline int32_t SdfCore_Q16Add(int32_t a, int32_t b) noexcept {
    if (b > 0 && a > 2147483647 - b)
    {
        return 2147483647;
    }
    if (b < 0 && a < -2147483647 - 1 - b)
    {
        return -2147483647 - 1;
    }
    return a + b;
}

inline int32_t SdfCore_Q16Sub(int32_t a, int32_t b) noexcept {
    if (b < 0 && a > 2147483647 + b)
    {
        return 2147483647;
    }
    if (b > 0 && a < -2147483647 - 1 + b)
    {
        return -2147483647 - 1;
    }
    return a - b;
}

inline int32_t SdfCore_Q16Mul(int32_t a, int32_t b) noexcept {
    bool negative = (a < 0) != (b < 0);
    uint32_t aMagnitude = (a < 0 ? (uint32_t)(-(a + 1)) + 1u : (uint32_t)a);
    uint32_t bMagnitude = (b < 0 ? (uint32_t)(-(b + 1)) + 1u : (uint32_t)b);
    uint32_t aLow = aMagnitude & 0xffffu;
    uint32_t aHigh = aMagnitude >> 16;
    uint32_t bLow = bMagnitude & 0xffffu;
    uint32_t bHigh = bMagnitude >> 16;
    uint32_t lowProduct = aLow * bLow;
    uint32_t middle = aHigh * bLow + (lowProduct >> 16);
    uint32_t middleLow = middle & 0xffffu;
    uint32_t middleHigh = middle >> 16;
    middle = aLow * bHigh + middleLow;
    uint32_t productLow = (middle << 16) | (lowProduct & 0xffffu);
    uint32_t productHigh = aHigh * bHigh + middleHigh + (middle >> 16);
    uint32_t remainder = productLow & 0xffffu;
    uint32_t roundedLow = (productHigh << 16) | (productLow >> 16);
    uint32_t roundedHigh = productHigh >> 16;
    if (remainder > 0x8000u || (remainder == 0x8000u && (roundedLow & 1u) != 0u))
    {
        roundedLow++;
        if (roundedLow == 0u)
        {
            roundedHigh++;
        }
    }
    uint32_t limit = (negative ? 0x80000000u : 0x7fffffffu);
    if (roundedHigh != 0u || roundedLow > limit)
    {
        return (negative ? -2147483647 - 1 : 2147483647);
    }
    if (!negative)
    {
        return (int32_t)roundedLow;
    }
    if (roundedLow == 0x80000000u)
    {
        return -2147483647 - 1;
    }
    return -(int32_t)roundedLow;
}

inline int32_t SdfCore_Q16Min(int32_t a, int32_t b) noexcept {
    return glm::min(a, b);
}

inline int32_t SdfCore_Q16Max(int32_t a, int32_t b) noexcept {
    return glm::max(a, b);
}

inline uint32_t SdfCore_Q16Equal(int32_t a, int32_t b) noexcept {
    return (a == b ? 1u : 0u);
}

inline uint32_t SdfCore_Q16NotEqual(int32_t a, int32_t b) noexcept {
    return (a != b ? 1u : 0u);
}

inline uint32_t SdfCore_Q16Less(int32_t a, int32_t b) noexcept {
    return (a < b ? 1u : 0u);
}

inline uint32_t SdfCore_Q16LessEqual(int32_t a, int32_t b) noexcept {
    return (a <= b ? 1u : 0u);
}

inline uint32_t SdfCore_Q16Greater(int32_t a, int32_t b) noexcept {
    return (a > b ? 1u : 0u);
}

inline uint32_t SdfCore_Q16GreaterEqual(int32_t a, int32_t b) noexcept {
    return (a >= b ? 1u : 0u);
}

inline int32_t SdfCore_FloatToQ16(float value) noexcept {
    uint32_t bits = std::bit_cast<std::uint32_t>(value);
    bool negative = (bits & 0x80000000u) != 0u;
    uint32_t exponent = (bits >> 23) & 0xffu;
    uint32_t mantissa = bits & 0x7fffffu;
    if (exponent == 0xffu)
    {
        if (mantissa != 0u)
        {
            return 0;
        }
        return (negative ? -2147483647 - 1 : 2147483647);
    }
    if (exponent == 0u)
    {
        return 0;
    }
    mantissa |= 0x800000u;
    if (exponent >= 142u)
    {
        return (negative ? -2147483647 - 1 : 2147483647);
    }
    int32_t shift = (int32_t)exponent - 134;
    uint32_t magnitude = 0;
    if (shift >= 0)
    {
        magnitude = mantissa << shift;
    }
    else
    {
        int32_t rightShift = -shift;
        if (rightShift > 24)
        {
            magnitude = 0u;
        }
        else
        {
            uint32_t quotient = mantissa >> rightShift;
            uint32_t remainder = mantissa & ((1u << rightShift) - 1u);
            uint32_t halfway = 1u << (rightShift - 1);
            if (remainder > halfway || (remainder == halfway && (quotient & 1u) != 0u))
            {
                quotient++;
            }
            magnitude = quotient;
        }
    }
    if (!negative)
    {
        return (int32_t)magnitude;
    }
    if (magnitude == 0x80000000u)
    {
        return -2147483647 - 1;
    }
    return -(int32_t)magnitude;
}

inline float SdfCore_Q16ToFloat(int32_t value) noexcept {
    return (float)value * (1.0f / 65536.0f);
}

inline int32_t SdfCore_U32ToQ16(uint32_t value) noexcept {
    if (value > 32767u)
    {
        return 2147483647;
    }
    return (int32_t)(value << 16);
}

inline uint32_t SdfCore_Q16ToU32(int32_t value) noexcept {
    if (value < 0)
    {
        return 0u;
    }
    uint32_t whole = (uint32_t)value >> 16;
    uint32_t remainder = (uint32_t)value & 0xffffu;
    if (remainder > 0x8000u || (remainder == 0x8000u && (whole & 1u) != 0u))
    {
        whole++;
    }
    if (whole > 0xffffffffu)
    {
        return 0xffffffffu;
    }
    return whole;
}

inline float SdfCore_U32ToFloat(uint32_t value) noexcept {
    return (float)value;
}

} // namespace Yeroket::Sdf::Kernels
