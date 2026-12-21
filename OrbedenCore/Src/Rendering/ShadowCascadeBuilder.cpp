#include "Rendering/ShadowCascadeBuilder.h"
#include "Rendering/Math.h"
#include <algorithm>
#include <cmath>

namespace
{
    //限制有限浮点参数
    float32 ClampFinite(float32 value, float32 minimum, float32 maximum, float32 defaultValue)
    {
        return std::isfinite(value) ? std::clamp(value, minimum, maximum) : defaultValue;
    }
}

ShadowCascadeSettings ShadowCascadeBuilder::ValidateSettings(const ShadowCascadeSettings& source)
{
    ShadowCascadeSettings settings = source;
    settings.count = std::clamp(settings.count, 0, MaximumShadowCascades);
    int32 requested = std::clamp(settings.resolution, 256, 4096);
    settings.resolution = 256;
    while (settings.resolution * 2 <= requested) settings.resolution *= 2;
    settings.blendRatio = ClampFinite(settings.blendRatio, 0.0f, 0.3f, 0.1f);
    settings.depthBias = ClampFinite(settings.depthBias, 0.0f, 10.0f, 0.0005f);
    settings.normalBias = ClampFinite(settings.normalBias, 0.0f, 4.0f, 0.25f);
    return settings;
}

//裁剪手动结束距离并跳过空区间
int32 ShadowCascadeBuilder::BuildSplits(std::span<const float32> cascadeEnds, float32 nearPlane, float32 farPlane,
    std::span<float32> splits)
{
    if (!std::isfinite(nearPlane) || !std::isfinite(farPlane) || nearPlane <= 0.0f || farPlane <= nearPlane)
    {
        return 0;
    }

    int32 count = 0;
    float32 start = nearPlane;
    for (float32 end : cascadeEnds.first(std::min<usize>(cascadeEnds.size(), MaximumShadowCascades)))
    {
        if (!std::isfinite(end) || end <= start)
        {
            continue;
        }
        if (static_cast<usize>(count) == splits.size())
        {
            break;
        }

        start = std::min(end, farPlane);
        splits[count++] = start;
        if (start == farPlane)
        {
            break;
        }
    }
    return count;
}

//建立各级接收区域并合并上游投射物深度
void ShadowCascadeBuilder::BuildCascades(const matrix4x4& cameraWorld, const matrix4x4& projection,
    const vector3& lightDirection, float32 nearPlane, const float32* splits,
    const ShadowCascadeSettings& settings, std::span<const bounds3> casterBounds, ShadowCascade* cascades)
{
    //共用相机四角射线和太阳坐标基
    const matrix4x4 inverseProjection = Orbeden::Math::Inverse(projection);
    vector3 rays[4];
    for (int32 i = 0; i < 4; ++i)
    {
        rays[i] = Orbeden::Math::TransformPoint(inverseProjection,
            { (i & 1) ? 1.0f : -1.0f, (i & 2) ? 1.0f : -1.0f, 0.0f });
    }
    vector3 direction = Orbeden::Math::Normalize(lightDirection);
    if (!std::isfinite(direction.x) || !std::isfinite(direction.y) || !std::isfinite(direction.z) ||
        Orbeden::Math::Dot(direction, direction) < 0.5f)
        direction = Orbeden::Math::Normalize({ -0.35f, -1.0f, -0.45f });
    vector3 up = std::abs(direction.y) > 0.9f ? vector3{ 0.0f, 0.0f, 1.0f } : vector3{ 0.0f, 1.0f, 0.0f };
    matrix4x4 lightView = Orbeden::Math::LookAt({}, direction, up);
    //计算各级包围球和对齐纹素的光源空间范围
    struct Slice
    {
        float32 left, right, bottom, top, minZ, maxZ;
    };
    Slice slices[MaximumShadowCascades];
    for (int32 i = 0; i < settings.count; ++i)
    {
        ShadowCascade& cascade = cascades[i];
        float32 sliceNear = i == 0 ? nearPlane : cascades[i - 1].blendStart;
        float32 logicalNear = i == 0 ? nearPlane : splits[i - 1];
        cascade.splitDepth = splits[i];
        cascade.blendStart = splits[i] - (splits[i] - logicalNear) * settings.blendRatio;

        vector3 corners[8];
        vector3 center{};
        for (int32 j = 0; j < 4; ++j)
        {
            const vector3& ray = rays[j];
            float32 depth = std::max(-ray.z, 0.000001f);
            for (int32 end = 0; end < 2; ++end)
            {
                float32 scale = (end ? splits[i] : sliceNear) / depth;
                vector3 point{ ray.x * scale, ray.y * scale, ray.z * scale };
                corners[j + end * 4] = point;
                center.x += point.x / 8.0f;
                center.y += point.y / 8.0f;
                center.z += point.z / 8.0f;
            }
        }
        float32 radius = 0.0f;
        for (const vector3& point : corners)
        {
            vector3 offset{ point.x - center.x, point.y - center.y, point.z - center.z };
            radius = std::max(radius, std::sqrt(Orbeden::Math::Dot(offset, offset)));
        }
        radius = std::max(std::ceil(radius * 16.0f) / 16.0f, 0.0625f);
        center = Orbeden::Math::TransformPoint(cameraWorld, center);
        vector3 lightCenter = Orbeden::Math::TransformPoint(lightView, center);
        float32 halfSize = radius / (1.0f - 8.0f / settings.resolution);
        float32 texel = 2.0f * halfSize / settings.resolution;
        cascade.texelWorldSize = texel;
        float32 x = std::floor(lightCenter.x / texel + 0.5f) * texel;
        float32 y = std::floor(lightCenter.y / texel + 0.5f) * texel;
        slices[i] = { x - halfSize, x + halfSize, y - halfSize, y + halfSize,
            lightCenter.z - radius, lightCenter.z + radius };
    }

    //用同一份光源包围盒更新各级上游深度
    for (const bounds3& bounds : casterBounds)
    {
        if (!bounds.valid) continue;
        bounds3 projected = Orbeden::Math::TransformBounds(lightView, bounds);
        float32 left = projected.center.x - projected.extents.x;
        float32 right = projected.center.x + projected.extents.x;
        float32 bottom = projected.center.y - projected.extents.y;
        float32 top = projected.center.y + projected.extents.y;
        float32 farthest = projected.center.z + projected.extents.z;
        for (int32 i = 0; i < settings.count; ++i)
        {
            Slice& slice = slices[i];
            if (right < slice.left || left > slice.right || top < slice.bottom || bottom > slice.top ||
                farthest < slice.minZ) continue;
            slice.maxZ = std::max(slice.maxZ, farthest);
        }
    }

    //生成各级光源投影和裁剪视锥
    for (int32 i = 0; i < settings.count; ++i)
    {
        ShadowCascade& cascade = cascades[i];
        const Slice& slice = slices[i];
        float32 padding = std::max(0.01f, cascade.texelWorldSize * (settings.normalBias + 1.0f) + settings.depthBias);
        float32 minZ = slice.minZ - padding;
        float32 maxZ = slice.maxZ + padding;
        matrix4x4 ortho = Orbeden::Math::Orthographic(slice.left, slice.right, slice.bottom, slice.top, -maxZ, -minZ);
        cascade.worldToShadow = Orbeden::Math::Mul(ortho, lightView);
        cascade.lightFrustum = Orbeden::Math::BuildFrustum(cascade.worldToShadow);
        cascade.depthRange = maxZ - minZ;
    }
}
