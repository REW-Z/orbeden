#include "Rendering/AtmosphereRenderer.h"

#include "Log/Log.h"
#include "Profiler/Profiler.h"
#include "Rendering/GpuResourceManager.h"
#include "Rendering/Math.h"
#include "Rendering/RenderScene.h"
#include "ResourceManager/ResourceManager.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace
{
    //内置 Shader 的固定资源 Key
    constexpr const char* TransmittanceShaderKey = "Builtin/Shaders/atmosphere_transmittance.orbshader";
    constexpr const char* MultipleScatteringShaderKey = "Builtin/Shaders/atmosphere_multiple_scattering.orbshader";
    constexpr const char* AerialShaderKey = "Builtin/Shaders/atmosphere_aerial.orbshader";
    constexpr const char* SkyLutShaderKey = "Builtin/Shaders/atmosphere_sky_lut.orbshader";
    constexpr const char* SkyShaderKey = "Builtin/Shaders/atmosphere_sky.orbshader";

    //将单位漫反射美术强度换算为太阳辐照度
    constexpr float32 DirectionalLightToIrradiance = 3.14159265358979323846f;

    //按MOR的5%透射阈值换算浓雾消光系数
    constexpr float64 VisibilityExtinctionFactor = 2.995732273553991;

    //大气要求的最低片元纹理槽数量：材质纹理之外还要放阴影、相机纹理、环境反射与两张图集
    constexpr uint32 MinimumFragmentTextureUnits = 16;

    //经纬反射贴图尺寸与观察位置的更新阈值
    constexpr int32 SkyReflectionWidth = 256;
    constexpr int32 SkyReflectionHeight = 128;
    constexpr float32 SkyReflectionHeightStepKm = 0.02f;
    constexpr float32 SkyReflectionUpCos = 0.9999976f;

    constexpr int32 OverlayWidth = SkyReflectionWidth / 2;
    constexpr int32 OverlayHeight = SkyReflectionHeight / 2;
    constexpr int32 OverlayStrips = 4;
    constexpr float32 OverlayPeriodSeconds = 1.0f / 3.0f;
    constexpr float32 OverlayFadeSeconds = 0.28f;
    constexpr float32 ReflectionInterval = 1.0f / 15.0f;

    //按局部向上方向构造天空和覆盖层共用的经纬坐标基
    matrix4x4 ReflectionBasis(const vector3& up)
    {
        const vector3 axis = std::abs(up.z) < 0.99f ? vector3{ 0.0f, 0.0f, 1.0f } : vector3{ 1.0f, 0.0f, 0.0f };
        const vector3 east = Orbeden::Math::Normalize(Orbeden::Math::Cross(up, axis));
        const vector3 north = Orbeden::Math::Cross(east, up);
        return { {
            east.x, east.y, east.z, 0.0f,
            up.x, up.y, up.z, 0.0f,
            north.x, north.y, north.z, 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f,
        } };
    }

    //读取矩阵一列的前三个分量
    vector3 GetMatrixColumn(const matrix4x4& matrix, int32 column)
    {
        return { matrix.m[column * 4 + 0], matrix.m[column * 4 + 1], matrix.m[column * 4 + 2] };
    }
}

AtmosphereQualityDesc AtmosphereRenderer::GetQualityDesc(AtmosphereQuality quality)
{
    AtmosphereQualityDesc desc;
    if (quality == AtmosphereQuality::Balanced)
    {
        desc.transWidth = 256;
        desc.transHeight = 64;
        desc.aerialWidth = 48;
        desc.aerialHeight = 28;
        desc.aerialSlices = 24;
        desc.atlasColumns = 6;
        desc.skyWidth = 192;
        desc.skyHeight = 96;
        desc.viewSteps = 48;
        desc.skySteps = 48;
        return desc;
    }

    desc.transWidth = 128;
    desc.transHeight = 64;
    desc.aerialWidth = 24;
    desc.aerialHeight = 14;
    desc.aerialSlices = 16;
    desc.atlasColumns = 4;
    desc.skyWidth = 96;
    desc.skyHeight = 48;
    desc.viewSteps = 24;
    desc.skySteps = 24;
    return desc;
}

//记录一次资源错误，同一代资源只报一次
void AtmosphereRenderer::ReportResourceError(const std::string& message)
{
    if (reportedResourceError) return;

    reportedResourceError = true;
    Log::Error(message.c_str());
}

//记录一次非法设置，启用大气期间只报一次
void AtmosphereRenderer::ReportConfigError(const std::string& message)
{
    if (reportedConfigError) return;

    reportedConfigError = true;
    Log::Error(message.c_str());
}

void AtmosphereRenderer::Initialize(RenderBackend* renderBackend)
{
    if (backend == renderBackend) return;

    //换后端时旧资源的句柄已经失效，直接丢弃
    Shutdown();
    backend = renderBackend;
    quad.Initialize(backend);
    if (!backend) return;

    //材质纹理槽在关闭空气透视时要有一个有效句柄，1×1 零值即可
    const uint8 zeroPixel[4] = { 0, 0, 0, 0 };
    GpuTextureDesc desc;
    desc.width = 1;
    desc.height = 1;
    desc.channels = 4;
    desc.pixels = zeroPixel;
    neutralTexture = backend->CreateTexture(desc);
    if (!neutralTexture.IsValid()) Log::Error("Atmosphere neutral texture creation failed.");
}

void AtmosphereRenderer::Shutdown()
{
    InvalidateResources();
    if (backend && neutralTexture.IsValid()) backend->DeleteTexture(neutralTexture);

    neutralTexture = GpuTextureID();
    quad.Shutdown();
    backend = nullptr;
}

//释放查找表目标，保留四边形与占位纹理
void AtmosphereRenderer::ReleaseTargets()
{
    if (backend)
    {
        backend->DeleteRenderTarget(transmittanceTarget);
        backend->DeleteRenderTarget(multipleScatteringTarget);
        backend->DeleteRenderTarget(aerialRadianceTarget);
        backend->DeleteRenderTarget(aerialOpticalDepthTarget);
        backend->DeleteRenderTarget(skyTarget);
        backend->DeleteRenderTarget(skyReflectionTarget);
        backend->DeleteRenderTarget(lightTarget);
        for (int32 i = 0; i < 3; ++i)
        {
            backend->DeleteRenderTarget(overlayTargets[i]);
            overlayTargets[i] = {};
            overlayTextures[i] = {};
        }
    }

    transmittanceTarget = GpuRenderTargetID();
    multipleScatteringTarget = GpuRenderTargetID();
    aerialRadianceTarget = GpuRenderTargetID();
    aerialOpticalDepthTarget = GpuRenderTargetID();
    skyTarget = GpuRenderTargetID();
    skyReflectionTarget = GpuRenderTargetID();
    lightTarget = {};
    lightTexture = {};
    lightActive = false;
    overlayFront = overlayPrevious = -1;
    overlaySource = overlayProgram = overlayStrip = 0;
    overlayFrameTime = overlayStart = overlayPublished = reflectionTime = -1.0f;
    overlayBlend = 0.0f;
    overlayActive = cachedOverlay = overlayDirty = false;
    overlayFloats.clear();
    overlayTexturesKey.clear();
    transmittanceTexture = GpuTextureID();
    multipleScatteringTexture = GpuTextureID();
    aerialRadianceTexture = GpuTextureID();
    aerialOpticalDepthTexture = GpuTextureID();
    skyTexture = GpuTextureID();
    skyReflectionTexture = GpuTextureID();
    skyReflectionActive = false;
    cachedSkyReflectionProgram = GpuShaderProgramID();
    cachedSkyReflectionLutProgram = GpuShaderProgramID();
    targetsCreated = false;
    transmittanceValid = false;
    multipleScatteringValid = false;
    aerialValid = false;
    skyValid = false;
}

void AtmosphereRenderer::InvalidateResources()
{
    ReleaseTargets();
    transmittanceShader.Set(nullptr);
    multipleScatteringShader.Set(nullptr);
    aerialShader.Set(nullptr);
    skyLutShader.Set(nullptr);
    skyShader.Set(nullptr);
    shadersResolved = false;
    transmittancePass = GpuShaderProgramID();
    multipleScatteringPass = GpuShaderProgramID();
    aerialPass = GpuShaderProgramID();
    skyLutPass = GpuShaderProgramID();
    skyPass = GpuShaderProgramID();
    cachedTransmittanceProgram = 0;
    cachedMultipleScatteringProgram = 0;
    cachedAerialProgram = 0;
    cachedSkyProgram = 0;
    aerialKey = AtmosphereFrame();
    skyKey = AtmosphereFrame();
    skyValid = false;
    transmittanceQuality = AtmosphereQuality::Low;
    transmittanceDensity = -1.0f;
    reportedResourceError = false;
    reportedConfigError = false;
    reportedFrameState = false;
}

//创建一张无深度颜色目标并取回颜色纹理
bool AtmosphereRenderer::CreateLutTarget(int32 width, int32 height, GpuRenderTargetID& target, GpuTextureID& texture, bool reflectionSampling)
{
    GpuRenderTargetDesc desc;
    desc.width = width;
    desc.height = height;
    desc.colorOnly = true;
    desc.linearColorFilter = true;
    desc.colorMipmaps = reflectionSampling;
    desc.repeatColor = reflectionSampling;
    desc.format = GpuRenderTargetFormat::RGBA16F;
    target = backend->CreateRenderTarget(desc);
    texture = backend->GetRenderTargetColorTexture(target);
    if (target.IsValid() && texture.IsValid()) return true;

    //半成品立刻回收，避免留下没有颜色纹理的目标
    backend->DeleteRenderTarget(target);
    target = GpuRenderTargetID();
    texture = GpuTextureID();
    return false;
}

bool AtmosphereRenderer::PrepareResources(GpuResourceManager& gpuResourceManager, const AtmosphereQualityDesc& quality,
    bool needFog, bool needSky)
{
    PROFILE("Render/Atmosphere/PrepareResources");
    if (!backend || !quad.EnsureReady())
    {
        ReportResourceError("Atmosphere setup failed: the fullscreen quad is unavailable.");
        return false;
    }

    //能力门槛：片元纹理槽不足时两种大气功能整体停用，贴图天空盒仍可用
    if (backend->GetFragmentTextureUnitCount() < MinimumFragmentTextureUnits)
    {
        ReportResourceError("Atmosphere is disabled: the backend exposes fewer than 16 fragment texture units.");
        return false;
    }

    //按固定资源 Key 加载内置 Shader，每次资源失效后只解析一次
    if (!shadersResolved)
    {
        shadersResolved = true;
        transmittanceShader.Set(ResourceManager::Load<Shader>(TransmittanceShaderKey));
        multipleScatteringShader.Set(ResourceManager::Load<Shader>(MultipleScatteringShaderKey));
        aerialShader.Set(ResourceManager::Load<Shader>(AerialShaderKey));
        skyLutShader.Set(ResourceManager::Load<Shader>(SkyLutShaderKey));
        skyShader.Set(ResourceManager::Load<Shader>(SkyShaderKey));
    }

    //解析本帧需要的 program，缺少任何一项都不进入大气路径
    const GpuShader* transmittance = gpuResourceManager.GetShader(transmittanceShader.Get());
    if (!transmittance || transmittance->passes.empty() || !transmittance->passes[0].shaderProgram.IsValid())
    {
        ReportResourceError(std::string("Atmosphere shader is unavailable: ") + TransmittanceShaderKey);
        return false;
    }
    transmittancePass = transmittance->passes[0].shaderProgram;
    const GpuShader* multiple = gpuResourceManager.GetShader(multipleScatteringShader.Get());
    if (!multiple || multiple->passes.empty() || !multiple->passes[0].shaderProgram.IsValid())
    {
        ReportResourceError(std::string("Atmosphere shader is unavailable: ") + MultipleScatteringShaderKey);
        return false;
    }
    multipleScatteringPass = multiple->passes[0].shaderProgram;


    if (needFog)
    {
        const GpuShader* aerial = gpuResourceManager.GetShader(aerialShader.Get());
        if (!aerial || aerial->passes.empty() || !aerial->passes[0].shaderProgram.IsValid())
        {
            ReportResourceError(std::string("Atmosphere shader is unavailable: ") + AerialShaderKey);
            return false;
        }
        aerialPass = aerial->passes[0].shaderProgram;
    }

    if (needSky)
    {
        const GpuShader* skyLut = gpuResourceManager.GetShader(skyLutShader.Get());
        const GpuShader* sky = gpuResourceManager.GetShader(skyShader.Get());
        if (!skyLut || skyLut->passes.empty() || !skyLut->passes[0].shaderProgram.IsValid())
        {
            ReportResourceError(std::string("Atmosphere shader is unavailable: ") + SkyLutShaderKey);
            return false;
        }
        if (!sky || sky->passes.empty() || !sky->passes[0].shaderProgram.IsValid())
        {
            ReportResourceError(std::string("Atmosphere shader is unavailable: ") + SkyShaderKey);
            return false;
        }
        skyLutPass = skyLut->passes[0].shaderProgram;
        skyPass = sky->passes[0].shaderProgram;
    }

    //质量档位改变时先释放旧尺寸目标
    if (targetsCreated && createdQuality != frame.quality) ReleaseTargets();
    if (!targetsCreated)
    {
        createdQuality = frame.quality;
        targetsCreated = true;
    }

    //只创建缺失的目标，已分配的保留供再次启用
    const int32 atlasWidth = quality.aerialWidth * quality.atlasColumns;
    const int32 atlasHeight = quality.aerialHeight * (quality.aerialSlices / quality.atlasColumns);
    if (!transmittanceTarget.IsValid() &&
        !CreateLutTarget(quality.transWidth, quality.transHeight, transmittanceTarget, transmittanceTexture))
    {
        ReportResourceError("Atmosphere transmittance target creation failed.");
        return false;
    }
    if (!multipleScatteringTarget.IsValid()
        && !CreateLutTarget(32, 32, multipleScatteringTarget, multipleScatteringTexture))
    {
        ReportResourceError("Atmosphere multiple scattering target creation failed.");
        return false;
    }
    if (needFog && !aerialRadianceTarget.IsValid() &&
        !CreateLutTarget(atlasWidth, atlasHeight, aerialRadianceTarget, aerialRadianceTexture))
    {
        ReportResourceError("Atmosphere aerial radiance target creation failed.");
        return false;
    }
    if (needFog && !aerialOpticalDepthTarget.IsValid() &&
        !CreateLutTarget(atlasWidth, atlasHeight, aerialOpticalDepthTarget, aerialOpticalDepthTexture))
    {
        ReportResourceError("Atmosphere aerial optical depth target creation failed.");
        return false;
    }
    if (needSky && !skyTarget.IsValid() &&
        !CreateLutTarget(quality.skyWidth, quality.skyHeight, skyTarget, skyTexture))
    {
        ReportResourceError("Atmosphere sky target creation failed.");
        return false;
    }

    return true;
}

void AtmosphereRenderer::BindLutUniforms()
{
    const AtmosphereQualityDesc quality = GetQualityDesc(frame.quality);
    const float32 atlasWidth = static_cast<float32>(quality.aerialWidth * quality.atlasColumns);
    const float32 atlasHeight = static_cast<float32>(quality.aerialHeight * (quality.aerialSlices / quality.atlasColumns));

    backend->GetParameters().SetFloat("u_AtmosphereGroundRadiusKm", static_cast<float32>(frame.settings.planetRadiusMeters / 1000.0));
    backend->GetParameters().SetFloat("u_AtmosphereCameraHeightKm", frame.cameraHeightKm);
    backend->GetParameters().SetVector3("u_AtmosphereCameraUp", frame.cameraUp);
    backend->GetParameters().SetVector3("u_AtmosphereSunDirection", frame.sunDirection);
    backend->GetParameters().SetColor("u_AtmosphereSunRadiance", frame.sunRadiance);
    backend->GetParameters().SetFloat("u_AtmosphereAerosolDensity", frame.settings.aerosolDensity);
    backend->GetParameters().SetFloat("u_AtmosphereMaxDistanceKm", frame.maxDistanceKm);
    backend->GetParameters().SetMatrix4("u_AtmosphereInverseProjection", frame.inverseProjection);
    backend->GetParameters().SetMatrix4("u_AtmosphereCameraWorldRotation", frame.cameraWorldRotation);
    backend->GetParameters().SetColor("u_AtmosphereAtlas",
        { static_cast<float32>(quality.aerialWidth), static_cast<float32>(quality.aerialHeight),
          static_cast<float32>(quality.aerialSlices), static_cast<float32>(quality.atlasColumns) });
    backend->GetParameters().SetColor("u_AtmosphereTransSize",
        { static_cast<float32>(quality.transWidth), static_cast<float32>(quality.transHeight), 0.0f, 0.0f });
    backend->GetParameters().SetColor("u_AtmosphereSkySize",
        { static_cast<float32>(quality.skyWidth), static_cast<float32>(quality.skyHeight), 0.0f, 0.0f });
}

bool AtmosphereRenderer::RenderLut(GpuRenderTargetID target, int32 width, int32 height,
    GpuShaderProgramID program, int32 stepCount, int32 outputKind)
{
    PROFILE("Render/Atmosphere/RenderLut");
    if (!backend || !target.IsValid() || !program.IsValid() || width <= 0 || height <= 0) return false;
    if (!quad.GetVertexInput().IsValid()) return false;

    RenderPassDesc passDesc;
    passDesc.x = 0;
    passDesc.y = 0;
    passDesc.width = width;
    passDesc.height = height;
    passDesc.renderTarget = target;
    passDesc.clearMode = ClearMode::ColorOnly;
    passDesc.clearColor = { 0.0f, 0.0f, 0.0f, 1.0f };
    backend->BeginPass(passDesc);

    //查找表是线性数据，不需要深度测试、混合与剔除
    backend->GetPipelineState().depthTest = false;
    backend->GetPipelineState().depthWrite = false;
    backend->GetPipelineState().blend = false;
    backend->GetPipelineState().cull = CullMode::None;
    backend->BindShaderProgram(program);
    backend->GetParameters().SetInt("u_AtmosphereStepCount", stepCount);
    backend->GetParameters().SetInt("u_AtmosphereOutputKind", outputKind);
    backend->GetParameters().SetInt("u_AtmosphereMultipleDirections", frame.quality == AtmosphereQuality::Balanced ? 64 : 32);
    BindLutUniforms();

    //太阳透光率供图集与天空查询；生成它自己的那一趟不能采样自身
    if (target.id != transmittanceTarget.id && transmittanceTexture.IsValid())
    {
        backend->GetParameters().SetInt("u_AtmosphereTransmittanceTexture", 0);
        backend->BindTexture(0, transmittanceTexture);
    }

    if (target.id != multipleScatteringTarget.id && target.id != transmittanceTarget.id)
    {
        backend->GetParameters().SetInt("u_AtmosphereMultipleScatteringTexture", 1);
        backend->BindTexture(1, multipleScatteringTexture);
    }
    backend->BindVertexInput(quad.GetVertexInput());
    backend->DrawIndexed(0, 6);

    backend->BindVertexInput(GpuVertexInputID());
    backend->BindShaderProgram(GpuShaderProgramID());
    backend->EndPass();
    return true;
}

bool AtmosphereRenderer::UpdateTransmittance(const AtmosphereQualityDesc& quality)
{
    PROFILE("Render/Atmosphere/UpdateTransmittance");
    if (!transmittancePass.IsValid() || !transmittanceTarget.IsValid()) return false;

    //键一致且查找表仍有效时跳过重建
    if (transmittanceValid && cachedTransmittanceProgram == transmittancePass.id &&
        transmittanceQuality == frame.quality && transmittanceDensity == frame.settings.aerosolDensity && transmittanceRadius == frame.settings.planetRadiusMeters)
    {
        return true;
    }

    if (!RenderLut(transmittanceTarget, quality.transWidth, quality.transHeight, transmittancePass, 64, 1))
    {
        return false;
    }

    transmittanceValid = true;
    multipleScatteringValid = false;
    aerialValid = false;
    skyValid = false;
    cachedTransmittanceProgram = transmittancePass.id;
    transmittanceQuality = frame.quality;
    transmittanceDensity = frame.settings.aerosolDensity;
    transmittanceRadius = frame.settings.planetRadiusMeters;
    return true;
}

//按大气介质参数缓存多次散射查找表
bool AtmosphereRenderer::UpdateMultipleScattering()
{
    PROFILE("Render/Atmosphere/UpdateMultipleScattering");
    if (multipleScatteringValid && cachedMultipleScatteringProgram == multipleScatteringPass.id)
    {
        return true;
    }
    const int32 steps = frame.quality == AtmosphereQuality::Balanced ? 24 : 16;
    if (!RenderLut(multipleScatteringTarget, 32, 32, multipleScatteringPass, steps, 0))
    {
        return false;
    }
    multipleScatteringValid = true;
    cachedMultipleScatteringProgram = multipleScatteringPass.id;
    aerialValid = false;
    skyValid = false;
    return true;
}

bool AtmosphereRenderer::UpdateAerial(const AtmosphereQualityDesc& quality)
{
    PROFILE("Render/Atmosphere/UpdateAerial");
    if (!aerialPass.IsValid() || !aerialRadianceTarget.IsValid() || !aerialOpticalDepthTarget.IsValid()) return false;

    //视线、太阳与参数全部不变时复用上一帧的图集
    if (aerialValid && cachedAerialProgram == aerialPass.id && MatchesFrame(aerialKey, frame)) return true;

    const int32 atlasWidth = quality.aerialWidth * quality.atlasColumns;
    const int32 atlasHeight = quality.aerialHeight * (quality.aerialSlices / quality.atlasColumns);
    {
        PROFILE("Render/Atmosphere/AerialRadiance");
        if (!RenderLut(aerialRadianceTarget, atlasWidth, atlasHeight, aerialPass, quality.viewSteps, 0)) return false;
    }
    {
        PROFILE("Render/Atmosphere/AerialOpticalDepth");
        if (!RenderLut(aerialOpticalDepthTarget, atlasWidth, atlasHeight, aerialPass, quality.viewSteps, 1)) return false;
    }

    aerialValid = true;
    cachedAerialProgram = aerialPass.id;
    aerialKey = frame;
    return true;
}

bool AtmosphereRenderer::UpdateSky(const AtmosphereQualityDesc& quality)
{
    PROFILE("Render/Atmosphere/UpdateSkyLut");
    if (!skyLutPass.IsValid() || !skyTarget.IsValid()) return false;

    //天空查找表与图集各自记录缓存键，两者可以单独重建
    if (skyValid && cachedSkyProgram == skyLutPass.id && MatchesSky(skyKey, frame)) return true;

    if (!RenderLut(skyTarget, quality.skyWidth, quality.skyHeight, skyLutPass, quality.skySteps, 0)) return false;

    skyValid = true;
    cachedSkyProgram = skyLutPass.id;
    skyKey = frame;
    return true;
}

//在独立目标上逐帧捕获天空覆盖层，完成整轮后轮换三张纹理
void AtmosphereRenderer::UpdateSkyOverlay(const GpuMaterial& layer, const RenderCamera& camera, const RenderDirectionalLight* light)
{
    const GpuShaderProgramID program = layer.shader->passes.front().shaderProgram;
    const auto found = layer.shader->programBindings.find(program.id);
    if (found == layer.shader->programBindings.end() || found->second.textureCount > backend->GetFragmentTextureUnitCount())
    {
        return;
    }

    //世界、材质、着色器或光照突变时丢弃旧视图
    float32 time = camera.elapsedTime;
    int32 source = layer.source->GetObjectId();
    if (overlayProgram != program.id || overlaySource != source || time < overlayFrameTime
        || time - overlayFrameTime > 1.0f || std::abs(frame.cameraHeightKm - overlayHeight) > 2.0f
        || Orbeden::Math::Dot(overlaySun, frame.sunDirection) < 0.985f)
    {
        overlayProgram = program.id;
        overlaySource = source;
        overlayStrip = 0;
        overlayFront = overlayPrevious = -1;
        overlayStart = overlayFrameTime = -1.0f;
        overlayBlend = 0.0f;
        overlayDirty = true;
    }

    //同一帧的多个视口共用已经完成的快照
    overlayActive = overlayFront >= 0;
    if (time == overlayFrameTime)
    {
        return;
    }
    overlayFrameTime = time;
    if (overlayActive)
    {
        float32 blend = std::clamp((time - overlayPublished) / OverlayFadeSeconds, 0.0f, 1.0f);
        overlayDirty |= blend != overlayBlend;
        overlayBlend = blend;
    }

    //整点图集或纹理换代时从头开始一轮，上一幅完整结果仍可采样
    const auto& textures = layer.textureBindings;
    bool changed = overlayTexturesKey.size() != 2 * textures.size();
    overlayTexturesKey.resize(2 * textures.size());
    for (usize i = 0; i < textures.size(); ++i)
    {
        Texture2D* texture = textures[i].sourceTexture;
        uint64 revision = texture ? texture->GetRevision() : 0;
        changed |= overlayTexturesKey[2 * i] != textures[i].texture.id || overlayTexturesKey[2 * i + 1] != revision;
        overlayTexturesKey[2 * i] = textures[i].texture.id;
        overlayTexturesKey[2 * i + 1] = revision;
    }
    if (changed || overlayFloats.size() != layer.floatBindings.size())
    {
        overlayStrip = 0;
        overlayStart = -1.0f;
    }

    //把四条带均匀安排在三分之一秒内，每帧只处理一条
    if (overlayStrip > 0 && time - overlayStart < overlayStrip * (OverlayPeriodSeconds / OverlayStrips))
    {
        return;
    }
    const color sunlight = light ? light->color : color{};
    const float32 intensity = light ? light->intensity : 0.0f;
    //静止视图和暂停的天气复用完整结果
    if (overlayStrip == 0)
    {
        if (time - overlayStart < OverlayPeriodSeconds)
        {
            return;
        }
        const vector3& eye = camera.position;
        bool same = !changed && overlayActive && overlayHeight == frame.cameraHeightKm
            && overlayIntensity == intensity && overlayLight.r == sunlight.r && overlayLight.g == sunlight.g
            && overlayLight.b == sunlight.b && eye.x == overlayEye.x && eye.y == overlayEye.y && eye.z == overlayEye.z
            && frame.sunDirection.x == overlaySun.x && frame.sunDirection.y == overlaySun.y && frame.sunDirection.z == overlaySun.z
            && overlayFloats.size() == layer.floatBindings.size();
        for (usize i = 0; same && i < overlayFloats.size(); ++i)
        {
            same = overlayFloats[i] == layer.floatBindings[i].value;
        }
        overlayStart = time;
        if (same)
        {
            return;
        }

        //冻结各条带共用的位置、太阳和天气插值参数
        overlayEye = eye;
        overlayHeight = frame.cameraHeightKm;
        overlayUp = frame.cameraUp;
        overlaySun = frame.sunDirection;
        overlayLight = sunlight;
        overlayIntensity = intensity;
        overlayFloats.resize(layer.floatBindings.size());
        for (usize i = 0; i < overlayFloats.size(); ++i)
        {
            overlayFloats[i] = layer.floatBindings[i].value;
        }
    }

    //只写后台纹理，纵向条带均摊地平线附近的积分负载
    int32 target = (overlayFront + 1) % 3;
    if (!overlayTargets[target].IsValid()
        && !CreateLutTarget(OverlayWidth, OverlayHeight, overlayTargets[target], overlayTextures[target]))
    {
        ReportResourceError("Failed to allocate a sky overlay target.");
        return;
    }

    PROFILE("Render/Atmosphere/SkyOverlayStrip");
    backend->ProfileGpuStage("Render/GpuStage/AtmosphereLuts");
    RenderPassDesc pass;
    pass.width = OverlayWidth / OverlayStrips;
    pass.height = OverlayHeight;
    pass.x = overlayStrip * pass.width;
    pass.renderTarget = overlayTargets[target];
    pass.clearMode = ClearMode::ColorOnly;
    pass.clearColor = { 0, 0, 0, 0 };
    backend->BeginPass(pass);
    auto& state = backend->GetPipelineState();
    state.depthTest = state.depthWrite = state.blend = false;
    state.cull = CullMode::None;
    backend->BindShaderProgram(program);
    const GpuShaderBindings& bindings = found->second;
    layer.BindProperties(*backend, bindings);
    BindLight(bindings.atmosphereLightSlot);
    BindMaterialUniforms();
    BindMaterialTextures(bindings.atmosphereRadianceSlot, bindings.atmosphereOpticalDepthSlot,
        bindings.atmosphereTransmittanceSlot, bindings.atmosphereMultipleScatteringSlot);

    //覆盖层直接按经纬方向积分，不读取当前相机颜色或深度
    auto& parameters = backend->GetParameters();
    for (uint32 index : bindings.floatBindingIndices)
    {
        parameters.SetFloat(layer.floatBindings[index].uniformName.c_str(), overlayFloats[index]);
    }
    parameters.SetMatrix4("u_ViewProjection", camera.gpuViewProjectionMatrix);
    parameters.SetVector3("u_CameraPosition", overlayEye);
    parameters.SetVector3("u_AtmosphereCameraUp", overlayUp);
    parameters.SetFloat("u_AtmosphereCameraHeightKm", overlayHeight);
    parameters.SetVector3("u_AtmosphereSunDirection", overlaySun);
    parameters.SetVector3("u_LightDirection", { -overlaySun.x, -overlaySun.y, -overlaySun.z });
    parameters.SetColor("u_LightColor", overlayLight);
    parameters.SetFloat("u_LightIntensity", overlayIntensity);
    parameters.SetInt("u_UseCameraTextures", 0);
    if (bindings.cameraDepthSlot >= 0)
    {
        parameters.SetInt("u_CameraDepthTexture", bindings.cameraDepthSlot);
        backend->BindDepthTexture(bindings.cameraDepthSlot, {});
    }
    if (bindings.cameraColorSlot >= 0)
    {
        parameters.SetInt("u_CameraColorTexture", bindings.cameraColorSlot);
        backend->BindTexture(bindings.cameraColorSlot, neutralTexture);
    }
    parameters.SetMatrix4("u_AtmosphereReflectionBasis", ReflectionBasis(overlayUp));
    parameters.SetInt("u_AtmosphereOverlayCapture", 1);
    parameters.SetColor("u_AtmosphereOverlayRegion", { float32(overlayStrip) / OverlayStrips,
        1.0f / OverlayStrips, 1.0f / OverlayWidth, 1.0f / OverlayHeight });
    backend->BindVertexInput(quad.GetVertexInput());
    backend->DrawIndexed(0, 6);
    parameters.SetInt("u_AtmosphereOverlayCapture", 0);
    backend->EndPass();
    backend->ProfileGpuStage("Render/GpuStage/SkyOverlay");
    overlayDrawn = true;

    //首轮从透明层淡入，后续在相邻两轮的预乘颜色与不透明度之间插值
    if (++overlayStrip == OverlayStrips)
    {
        overlayPrevious = overlayFront;
        overlayFront = target;
        overlayStrip = 0;
        overlayPublished = time;
        overlayBlend = 0.0f;
        overlayActive = true;
        overlayDirty = true;
    }
}


//准备全局二维透光数据和局部体积缓存
void AtmosphereRenderer::UpdateLight(const GpuMaterial& layer, const RenderCamera& camera, const RenderDirectionalLight& light)
{
    const auto program = layer.shader->passes.back().shaderProgram;
    const auto found = layer.shader->programBindings.find(program.id);
    if (found == layer.shader->programBindings.end() || found->second.textureCount > backend->GetFragmentTextureUnitCount()
        || !quad.EnsureReady())
    {
        return;
    }

    //从覆盖层读取球面参考系、局部半径和四层边界
    const Material& material = *layer.source;
    float32 range = material.GetFloat("u_LightRange");
    lightVolume = { material.GetFloat("u_PlanetRadius"), material.GetFloat("u_OriginHeight"), range, 0.7f * range };
    lightBands = { material.GetFloat("u_LightTop0"), material.GetFloat("u_LightTop1"),
        material.GetFloat("u_LightTop2"), material.GetFloat("u_LightTop3") };
    if (!(lightVolume.r > 0 && lightVolume.b > 0 && lightBands.r > 0 && lightBands.r < lightBands.g
        && lightBands.g < lightBands.b && lightBands.b < lightBands.a))
    {
        return;
    }

    //左侧为全局盘面，右侧纵向排列四组局部切片
    constexpr int32 size = 768;
    constexpr int32 width = size + size / 4;
    if (!lightTarget.IsValid() && !CreateLutTarget(width, size, lightTarget, lightTexture))
    {
        ReportResourceError("Failed to allocate the atmosphere light cache.");
        return;
    }
    PROFILE("Render/Atmosphere/Light");
    backend->ProfileGpuStage("Render/GpuStage/AtmosphereLuts");
    RenderPassDesc pass;
    pass.width = width;
    pass.height = size;
    pass.renderTarget = lightTarget;
    pass.clearMode = ClearMode::ColorOnly;
    pass.clearColor = { 0, 0, 0, 0 };
    backend->BeginPass(pass);
    auto& state = backend->GetPipelineState();
    state.depthTest = state.depthWrite = state.blend = false;
    state.cull = CullMode::None;
    backend->BindShaderProgram(program);
    layer.BindProperties(*backend, found->second);
    lightEye = camera.position;
    lightDirection = light.direction;
    auto& parameters = backend->GetParameters();
    parameters.SetVector3("u_CameraPosition", lightEye);
    parameters.SetVector3("u_LightDirection", lightDirection);
    parameters.SetFloat("u_AtmosphereLightSize", float32(size));
    backend->BindVertexInput(quad.GetVertexInput());
    backend->DrawIndexed(0, 6);
    backend->EndPass();
    backend->ProfileGpuStage("Render/GpuStage/AtmosphereLight");
    lightActive = true;
}

//按当前相机绑定光照参数，未启用时使用占位纹理
void AtmosphereRenderer::BindLight(int32 slot)
{
    if (slot < 0)
    {
        return;
    }
    auto& parameters = backend->GetParameters();
    parameters.SetInt("u_AtmosphereLightTexture", slot);
    backend->BindTexture(slot, lightActive ? lightTexture : neutralTexture);
    parameters.SetInt("u_AtmosphereLightEnabled", lightActive ? 1 : 0);
    if (lightActive)
    {
        parameters.SetColor("u_AtmosphereLightVolume", lightVolume);
        parameters.SetColor("u_AtmosphereLightBands", lightBands);
        parameters.SetVector3("u_AtmosphereLightEye", lightEye);
        parameters.SetVector3("u_AtmosphereLightDirection", lightDirection);
    }
}

//按当前大气状态生成全方向 HDR 反射贴图
bool AtmosphereRenderer::UpdateSkyReflection(float32 time)
{
    PROFILE("Render/Atmosphere/UpdateSkyReflection");
    if (!backend->HasShaderParameter(skyPass, "u_AtmosphereReflectionCapture")) return false;

    const AtmosphereFrame& previous = skyReflectionKey;
    bool sameProgram = cachedSkyReflectionProgram.id == skyPass.id && cachedSkyReflectionLutProgram.id == skyLutPass.id;
    //限频刷新合成图与粗糙度层，转场或日照突变立即更新
    if (sameProgram && overlayActive && cachedOverlay && time >= reflectionTime
        && time - reflectionTime < (overlayDrawn ? 2.0f : 1.0f) * ReflectionInterval
        && std::abs(previous.cameraHeightKm - frame.cameraHeightKm) < 0.25f
        && Orbeden::Math::Dot(previous.cameraUp, frame.cameraUp) > 0.9999f
        && Orbeden::Math::Dot(previous.sunDirection, frame.sunDirection) > 0.9999f)
    {
        return true;
    }
    if (sameProgram && cachedOverlay == overlayActive && !overlayDirty
        && MatchesSkyLighting(previous, frame)
        && std::abs(previous.cameraHeightKm - frame.cameraHeightKm) < SkyReflectionHeightStepKm
        && Orbeden::Math::Dot(previous.cameraUp, frame.cameraUp) > SkyReflectionUpCos
        && previous.settings.groundBackgroundColor.r == frame.settings.groundBackgroundColor.r
        && previous.settings.groundBackgroundColor.g == frame.settings.groundBackgroundColor.g
        && previous.settings.groundBackgroundColor.b == frame.settings.groundBackgroundColor.b
        && previous.denseFogExtinction == frame.denseFogExtinction
        && previous.denseFogDistanceMode == frame.denseFogDistanceMode
        && previous.denseFogTopFadeKm == frame.denseFogTopFadeKm
        && previous.denseFogScattering.r == frame.denseFogScattering.r
        && previous.denseFogScattering.g == frame.denseFogScattering.g
        && previous.denseFogScattering.b == frame.denseFogScattering.b
        && previous.denseFogProfile.r == frame.denseFogProfile.r)
    {
        return true;
    }

    //高空背景直接积分，反射贴图更新时才准备高空查找表
    if (frame.cameraHeightKm >= 16.0f && !UpdateSky(GetQualityDesc(frame.quality)))
    {
        return false;
    }

    //按需分配反射颜色目标
    if (!skyReflectionTarget.IsValid()
        && !CreateLutTarget(SkyReflectionWidth, SkyReflectionHeight, skyReflectionTarget, skyReflectionTexture, true))
    {
        ReportResourceError("Atmosphere sky reflection target creation failed.");
        return false;
    }

    skyReflectionBasis = ReflectionBasis(frame.cameraUp);
    const float64 height = std::max(frame.cameraHeightKm, 0.0f);
    const float64 radius = frame.settings.planetRadiusMeters * 0.001;
    const float64 horizon = -std::sqrt(height * (2.0 * radius + height)) / (radius + height);
    constexpr float64 Pi = 3.14159265358979323846;
    skyReflectionHorizon = static_cast<float32>(0.5 + std::asin(std::clamp(horizon, -1.0, 0.0)) / Pi);
    cachedSkyReflectionProgram = {};

    //使用程序化天空着色器绘制完整视线范围
    backend->ProfileGpuStage("Render/GpuStage/AtmosphereLuts");
    RenderPassDesc passDesc;
    passDesc.width = SkyReflectionWidth;
    passDesc.height = SkyReflectionHeight;
    passDesc.renderTarget = skyReflectionTarget;
    passDesc.clearMode = ClearMode::ColorOnly;
    backend->BeginPass(passDesc);
    backend->GetPipelineState().cull = CullMode::None;
    const bool rendered = RenderSky(true);
    backend->EndPass();

    if (rendered)
    {
        backend->GenerateRenderTargetMipmaps(skyReflectionTarget);
        skyReflectionKey = frame;
        reflectionTime = time;
        cachedOverlay = overlayActive;
        overlayDirty = false;
        cachedSkyReflectionProgram = skyPass;
        cachedSkyReflectionLutProgram = skyLutPass;
    }
    backend->ProfileGpuStage("Render/GpuStage/SkyReflection");
    return rendered;
}

//比较大气介质与太阳
bool AtmosphereRenderer::MatchesSkyLighting(const AtmosphereFrame& current, const AtmosphereFrame& other)
{
    return current.quality == other.quality
        && current.sunDirection.x == other.sunDirection.x && current.sunDirection.y == other.sunDirection.y && current.sunDirection.z == other.sunDirection.z
        && current.sunRadiance.r == other.sunRadiance.r && current.sunRadiance.g == other.sunRadiance.g && current.sunRadiance.b == other.sunRadiance.b
        && current.settings.planetRadiusMeters == other.settings.planetRadiusMeters
        && current.settings.aerosolDensity == other.settings.aerosolDensity;
}

bool AtmosphereRenderer::MatchesSky(const AtmosphereFrame& current, const AtmosphereFrame& other)
{
    return MatchesSkyLighting(current, other)
        && current.cameraHeightKm == other.cameraHeightKm
        && current.cameraUp.x == other.cameraUp.x && current.cameraUp.y == other.cameraUp.y && current.cameraUp.z == other.cameraUp.z;
}

bool AtmosphereRenderer::MatchesFrame(const AtmosphereFrame& current, const AtmosphereFrame& other)
{
    return MatchesSky(current, other)
        && current.fogActive == other.fogActive
        && current.skyActive == other.skyActive
        && current.maxDistanceKm == other.maxDistanceKm
        && current.sunRadiance.a == other.sunRadiance.a
        && std::equal(std::begin(current.inverseProjection.m), std::end(current.inverseProjection.m), std::begin(other.inverseProjection.m))
        && std::equal(std::begin(current.cameraWorldRotation.m), std::end(current.cameraWorldRotation.m), std::begin(other.cameraWorldRotation.m))
        && current.viewportWidth == other.viewportWidth
        && current.viewportHeight == other.viewportHeight
        && current.settings.groundBackgroundColor.r == other.settings.groundBackgroundColor.r
        && current.settings.groundBackgroundColor.g == other.settings.groundBackgroundColor.g
        && current.settings.groundBackgroundColor.b == other.settings.groundBackgroundColor.b
        && current.settings.fogEnabled == other.settings.fogEnabled
        && current.settings.quality == other.settings.quality
        && current.settings.metersPerWorldUnit == other.settings.metersPerWorldUnit
        && current.settings.sunRadianceScale == other.settings.sunRadianceScale;
}

bool AtmosphereRenderer::BuildFrame(const RenderScene& scene, const RenderCamera& camera,
    const RenderDirectionalLight* mainLight, AtmosphereFrame& outFrame)
{
    outFrame = AtmosphereFrame();

    const RenderSettings& settings = scene.renderSettings;
    const AtmosphereSettings& atmosphere = settings.atmosphere;
    const uint32 skyMode = static_cast<uint32>(settings.skyMode);
    const uint32 quality = static_cast<uint32>(atmosphere.quality);

    //非法设置停用本相机大气
    const bool valid = std::isfinite(atmosphere.planetRadiusMeters) && atmosphere.planetRadiusMeters > 0 && std::isfinite(atmosphere.metersPerWorldUnit) && atmosphere.metersPerWorldUnit > 0.0f
        && std::isfinite(atmosphere.aerosolDensity) && std::isfinite(atmosphere.sunRadianceScale)
        && skyMode <= 1u && quality <= 1u
        && std::isfinite(atmosphere.denseFog.visibilityMeters) && atmosphere.denseFog.visibilityMeters > 0.0f
        && std::isfinite(atmosphere.denseFog.topHeightMeters) && std::isfinite(atmosphere.denseFog.scatteringScale)
        && std::isfinite(atmosphere.denseFog.sunScatteringScale)
        && std::isfinite(atmosphere.denseFog.topFadeMeters) && atmosphere.denseFog.topFadeMeters >= 0.0f
        && static_cast<uint32>(atmosphere.denseFog.mode) <= 1u;
    if (!valid)
    {
        ReportConfigError("Atmosphere settings are invalid; the camera falls back to the skybox path.");
        return false;
    }

    outFrame.settings = atmosphere;
    outFrame.quality = atmosphere.quality;
    outFrame.fogActive = atmosphere.fogEnabled;
    outFrame.skyActive = settings.skyboxEnabled && settings.skyMode == SkyMode::Atmosphere
        && camera.clearMode == ClearMode::SolidColor;
    //浓雾有自己的开关，不被空气透视或程序化天空的开关连坐
    outFrame.denseFogActive = atmosphere.denseFog.enabled;

    if (!outFrame.fogActive && !outFrame.skyActive && !outFrame.denseFogActive) return true;

    //读取世界大气观察条件
    const float64 altitudeMeters = atmosphere.altitudeMeters;
    const vector3 up = atmosphere.upDirection;
    const float32 upLength = std::sqrt(Orbeden::Math::Dot(up, up));
    if (!std::isfinite(altitudeMeters) || altitudeMeters <= -atmosphere.planetRadiusMeters
        || !std::isfinite(upLength) || upLength <= 1.0e-6f)
    {
        ReportConfigError("Atmosphere camera altitude or up direction is invalid; the camera falls back to the skybox path.");
        return false;
    }
    outFrame.cameraHeightKm = static_cast<float32>(altitudeMeters / 1000.0);
    outFrame.cameraUp = { up.x / upLength, up.y / upLength, up.z / upLength };

    //只接受透视投影：正交投影的 w 行不含 -z 项
    if (std::fabs(camera.projectionMatrix.m[11] + 1.0f) > 1.0e-4f)
    {
        ReportConfigError("Atmosphere requires a perspective camera; the camera falls back to the skybox path.");
        return false;
    }
    outFrame.inverseProjection = Orbeden::Math::Inverse(camera.projectionMatrix);

    //取相机世界矩阵的归一化旋转基，平移置零
    matrix4x4 rotation = camera.worldMatrix;
    rotation.m[12] = 0.0f;
    rotation.m[13] = 0.0f;
    rotation.m[14] = 0.0f;
    for (int32 column = 0; column < 3; ++column)
    {
        vector3 basis = GetMatrixColumn(rotation, column);
        const float32 length = std::sqrt(basis.x * basis.x + basis.y * basis.y + basis.z * basis.z);
        if (!(length > 1.0e-6f))
        {
            ReportConfigError("Atmosphere camera basis is degenerate; the camera falls back to the skybox path.");
            return false;
        }

        basis.x /= length;
        basis.y /= length;
        basis.z /= length;
        rotation.m[column * 4 + 0] = basis.x;
        rotation.m[column * 4 + 1] = basis.y;
        rotation.m[column * 4 + 2] = basis.z;
    }
    outFrame.cameraWorldRotation = rotation;

    outFrame.viewportWidth = camera.viewportWidth;
    outFrame.viewportHeight = camera.viewportHeight;
    outFrame.maxDistanceKm = std::clamp(camera.farPlane * atmosphere.metersPerWorldUnit / 1000.0f, 1.0f, 128.0f);

    //太阳方向取主光传播方向的反向，无主光时散射亮度为零
    if (mainLight)
    {
        const vector3 sunDirection = Orbeden::Math::Normalize(
            { -mainLight->direction.x, -mainLight->direction.y, -mainLight->direction.z });
        const float32 length = std::sqrt(sunDirection.x * sunDirection.x + sunDirection.y * sunDirection.y +
            sunDirection.z * sunDirection.z);
        outFrame.sunDirection = length > 0.5f ? sunDirection : vector3{ 0.0f, -1.0f, 0.0f };
        //换算主方向光的辐照度并应用大气亮度倍率
        const float32 irradiance = std::max(mainLight->intensity, 0.0f)
            * DirectionalLightToIrradiance * atmosphere.sunRadianceScale;
        outFrame.sunRadiance = { mainLight->color.r * irradiance, mainLight->color.g * irradiance,
            mainLight->color.b * irradiance, 1.0f };
    }
    else
    {
        outFrame.sunDirection = { 0.0f, -1.0f, 0.0f };
        outFrame.sunRadiance = { 0.0f, 0.0f, 0.0f, 1.0f };
    }

    //浓雾只受自己的开关控制，与薄霾互不影响
    const DenseFogSettings& denseFog = atmosphere.denseFog;
    if (outFrame.denseFogActive)
    {
        outFrame.denseFogDistanceMode = denseFog.mode == DenseFogMode::Distance;
        //MOR 5% 阈值换算消光系数：sigmaT = -ln(0.05) / 能见度
        outFrame.denseFogExtinction = static_cast<float32>(VisibilityExtinctionFactor) /
            (denseFog.visibilityMeters * 0.001f);

        //散射亮度取环境光与主光之和：只有环境光时浓雾会随环境光变暗甚至全黑，
        //而实际浓雾的亮度主要由被多次散射的太阳光决定。两项都是美术照明量，夜间都会归零。
        const color& ambient = scene.renderSettings.ambientColor;
        float32 scatteringR = ambient.r * denseFog.scatteringScale;
        float32 scatteringG = ambient.g * denseFog.scatteringScale;
        float32 scatteringB = ambient.b * denseFog.scatteringScale;
        if (mainLight)
        {
            const float32 sun = std::max(mainLight->intensity, 0.0f) * denseFog.sunScatteringScale;
            scatteringR += mainLight->color.r * sun;
            scatteringG += mainLight->color.g * sun;
            scatteringB += mainLight->color.b * sun;
        }
        outFrame.denseFogScattering = { scatteringR, scatteringG, scatteringB, 1.0f };

        //提交雾顶高度与雾顶衰减尺度，衰减尺度不超过雾顶高度
        const float32 topKm = denseFog.topHeightMeters * 0.001f;
        outFrame.denseFogProfile = { topKm, 0.0f, 0.0f, static_cast<float32>((atmosphere.planetRadiusMeters / 1000.0)) };
        outFrame.denseFogTopFadeKm = std::clamp(std::max(denseFog.topFadeMeters, 0.0f) * 0.001f, 0.0f, std::max(topKm, 0.0f));
    }

    return true;
}

bool AtmosphereRenderer::PrepareCamera(const RenderScene& scene, const RenderCamera& camera,
    const RenderDirectionalLight* mainLight, GpuResourceManager& gpuResourceManager, const GpuMaterial* skyOverlay)
{
    PROFILE("Render/Atmosphere/PrepareCamera");
    overlayDrawn = false;
    overlayActive = false;
    skyReflectionActive = false;
    lightActive = false;
    frame = AtmosphereFrame();
    if (!backend) return false;

    AtmosphereFrame built;
    bool validFrame = BuildFrame(scene, camera, mainLight, built);
    bool needLight = skyOverlay && mainLight && skyOverlay->shader->passes.size() == 3;
    if (needLight && (!validFrame || (!built.fogActive && !built.skyActive)))
    {
        UpdateLight(*skyOverlay, camera, *mainLight);
    }
    if (!validFrame) return false;
    if (!built.fogActive && !built.skyActive && !built.denseFogActive) return false;

    frame = built;
    const AtmosphereQualityDesc quality = GetQualityDesc(frame.quality);

    //首次激活时打印一次本帧实际生效的参数，方便核对设置是否送到渲染器
    if (!reportedFrameState && (frame.fogActive || frame.denseFogActive))
    {
        reportedFrameState = true;
        char line[512];
        snprintf(line, sizeof(line),
            "Atmosphere frame: model=hillaire-hybrid fog=%d sky=%d height=%.3f km nearDistance=%.1f km "
            "denseFog=%d extinction=%.1f/km profile=(top=%.4f) topFade=%.4f km sunMultiplier=%.3f solarRgb=(%.3f,%.3f,%.3f)",
            frame.fogActive ? 1 : 0, frame.skyActive ? 1 : 0, frame.cameraHeightKm, frame.maxDistanceKm,
            frame.denseFogExtinction > 0.0f ? 1 : 0, frame.denseFogExtinction,
            frame.denseFogProfile.r, frame.denseFogTopFadeKm, frame.settings.sunRadianceScale,
            frame.sunRadiance.r, frame.sunRadiance.g, frame.sunRadiance.b);
        Log::Info(line);
    }

    //纯浓雾是逐像素解析积分，不需要查找表、也不占纹理槽，到此即可
    if (!frame.fogActive && !frame.skyActive) return true;

    //透光率服务于图集、天空与太阳盘，只要有一项启用就要更新
    const bool ready = PrepareResources(gpuResourceManager, quality, frame.fogActive, frame.skyActive)
        && UpdateTransmittance(quality)
        && UpdateMultipleScattering()
        && (!frame.fogActive || frame.cameraHeightKm >= 16.0f || UpdateAerial(quality))
        && (!frame.skyActive || frame.cameraHeightKm >= 16.0f || UpdateSky(quality));
    if (needLight)
    {
        UpdateLight(*skyOverlay, camera, *mainLight);
    }
    if (ready)
    {
        //反射来源自动跟随当前程序化天空
        const RenderSettings& settings = scene.renderSettings;
        if (frame.skyActive && !settings.reflectionEnvironment.GetInstanceId().IsValid()
            && settings.reflectionIntensity > 0.0f)
        {
            if (skyOverlay && backend->HasShaderParameter(skyPass, "u_AtmosphereOverlayCurrent"))
            {
                UpdateSkyOverlay(*skyOverlay, camera, mainLight);
            }
            skyReflectionActive = UpdateSkyReflection(camera.elapsedTime);
        }
        return true;
    }

    //查找表失败只停用空气透视与程序化天空，背景退回原天空盒路径；浓雾不依赖查找表，不被连坐
    frame.fogActive = false;
    frame.skyActive = false;
    return frame.denseFogActive;
}

//提交反射贴图生成时使用的方向基和地平线纬度
void AtmosphereRenderer::BindSkyReflectionUniforms()
{
    ShaderParameters& parameters = backend->GetParameters();
    parameters.SetMatrix4("u_AtmosphereReflectionBasis", skyReflectionBasis);
    parameters.SetFloat("u_AtmosphereReflectionHorizon", skyReflectionHorizon);
}

void AtmosphereRenderer::BindMaterialUniforms()
{
    if (!backend) return;

    const AtmosphereQualityDesc quality = GetQualityDesc(frame.quality);
    backend->GetParameters().SetMatrix4("u_AtmosphereInverseProjection", frame.inverseProjection);
    //提交材质可用的大气照明状态
    const bool lightingReady = (frame.fogActive || frame.skyActive)
        && transmittanceValid && multipleScatteringValid;
    backend->GetParameters().SetInt("u_AtmosphereLightingEnabled", lightingReady ? 1 : 0);
    backend->GetParameters().SetInt("u_AtmosphereFogEnabled", frame.fogActive ? 1 : 0);
    backend->GetParameters().SetFloat("u_AtmosphereMaxDistanceKm", frame.maxDistanceKm);
    backend->GetParameters().SetFloat("u_AtmosphereMetersPerWorldUnit", frame.settings.metersPerWorldUnit);
    backend->GetParameters().SetFloat("u_AtmosphereGroundRadiusKm", static_cast<float32>(frame.settings.planetRadiusMeters / 1000.0));
    backend->GetParameters().SetFloat("u_AtmosphereCameraHeightKm", frame.cameraHeightKm);
    backend->GetParameters().SetVector3("u_AtmosphereSunDirection", frame.sunDirection);
    backend->GetParameters().SetColor("u_AtmosphereSunRadiance", frame.sunRadiance);
    backend->GetParameters().SetFloat("u_AtmosphereAerosolDensity", frame.settings.aerosolDensity);
    backend->GetParameters().SetInt("u_AtmosphereTraceStepCount", quality.skySteps);
    backend->GetParameters().SetColor("u_AtmosphereTransSize",
        { static_cast<float32>(quality.transWidth), static_cast<float32>(quality.transHeight), 0.0f, 0.0f });
    backend->GetParameters().SetVector3("u_AtmosphereCameraUp", frame.cameraUp);
    backend->GetParameters().SetInt("u_AtmosphereDenseFogEnabled", frame.denseFogExtinction > 0.0f ? 1 : 0);
    backend->GetParameters().SetInt("u_AtmosphereDenseFogMode", frame.denseFogDistanceMode ? 1 : 0);
    backend->GetParameters().SetFloat("u_AtmosphereDenseFogExtinction", frame.denseFogExtinction);
    backend->GetParameters().SetColor("u_AtmosphereDenseFogScattering", frame.denseFogScattering);
    backend->GetParameters().SetColor("u_AtmosphereDenseFogProfile", frame.denseFogProfile);
    backend->GetParameters().SetFloat("u_AtmosphereDenseFogTopFade", frame.denseFogTopFadeKm);
    backend->GetParameters().SetColor("u_AtmosphereViewport",
        { static_cast<float32>(frame.viewportWidth), static_cast<float32>(frame.viewportHeight), 0.0f, 0.0f });
    backend->GetParameters().SetColor("u_AtmosphereAtlas",
        { static_cast<float32>(quality.aerialWidth), static_cast<float32>(quality.aerialHeight),
          static_cast<float32>(quality.aerialSlices), static_cast<float32>(quality.atlasColumns) });
}

void AtmosphereRenderer::BindMaterialTextures(int32 radianceSlot, int32 opticalDepthSlot, int32 transmittanceSlot, int32 multipleScatteringSlot)
{
    if (!backend) return;

    //关闭空气透视时绑定零占位，材质分支只走动态判断不做查询
    const GpuTextureID radiance = frame.fogActive && aerialRadianceTexture.IsValid()
        ? aerialRadianceTexture : neutralTexture;
    const GpuTextureID opticalDepth = frame.fogActive && aerialOpticalDepthTexture.IsValid()
        ? aerialOpticalDepthTexture : neutralTexture;

    if (radianceSlot >= 0)
    {
        backend->GetParameters().SetInt("u_AtmosphereRadianceTexture", radianceSlot);
        backend->BindTexture(static_cast<uint32>(radianceSlot), radiance);
    }
    if (opticalDepthSlot >= 0)
    {
        backend->GetParameters().SetInt("u_AtmosphereOpticalDepthTexture", opticalDepthSlot);
        backend->BindTexture(static_cast<uint32>(opticalDepthSlot), opticalDepth);
    }
    //向材质共享天空与空气透视使用的有效散射表
    const bool lightingReady = (frame.fogActive || frame.skyActive)
        && transmittanceValid && multipleScatteringValid;
    if (transmittanceSlot >= 0)
    {
        backend->GetParameters().SetInt("u_AtmosphereTransmittanceTexture", transmittanceSlot);
        backend->BindTexture(static_cast<uint32>(transmittanceSlot), lightingReady ? transmittanceTexture : neutralTexture);
    }
    if (multipleScatteringSlot >= 0)
    {
        backend->GetParameters().SetInt("u_AtmosphereMultipleScatteringTexture", multipleScatteringSlot);
        backend->BindTexture(static_cast<uint32>(multipleScatteringSlot), lightingReady ? multipleScatteringTexture : neutralTexture);
    }
}

bool AtmosphereRenderer::RenderSky(bool reflectionCapture)
{
    PROFILE("Render/Atmosphere/RenderSky");
    if (!backend || !frame.skyActive || !skyPass.IsValid()) return false;
    if (!skyTexture.IsValid() || !transmittanceTexture.IsValid() || !multipleScatteringTexture.IsValid()) return false;

    const AtmosphereQualityDesc quality = GetQualityDesc(frame.quality);

    //天空在主 Pass 内绘制，不写深度也不参与深度测试
    backend->GetPipelineState().depthTest = false;
    backend->GetPipelineState().depthWrite = false;
    backend->GetPipelineState().blend = false;
    backend->BindShaderProgram(skyPass);
    backend->GetParameters().SetInt("u_AtmosphereReflectionCapture", reflectionCapture ? 1 : 0);

    //只在反射捕获时合成覆盖层，屏幕天空沿用正常绘制顺序
    if (backend->HasShaderParameter(skyPass, "u_AtmosphereOverlayCurrent"))
    {
        bool blend = reflectionCapture && overlayActive;
        backend->GetParameters().SetColor("u_AtmosphereOverlayWeights",
            { blend && overlayPrevious >= 0 ? 1.0f - overlayBlend : 0.0f, blend ? overlayBlend : 0.0f, 0.0f, 0.0f });
        backend->GetParameters().SetInt("u_AtmosphereOverlayPrevious", 3);
        backend->GetParameters().SetInt("u_AtmosphereOverlayCurrent", 4);
        backend->BindTexture(3, blend && overlayPrevious >= 0 ? overlayTextures[overlayPrevious] : neutralTexture);
        backend->BindTexture(4, blend ? overlayTextures[overlayFront] : neutralTexture);
    }
    if (reflectionCapture)
    {
        BindSkyReflectionUniforms();
        backend->GetParameters().SetFloat("u_AtmosphereReflectionTexelHeight", 1.0f / SkyReflectionHeight);
    }
    backend->GetParameters().SetFloat("u_AtmosphereAerosolDensity", frame.settings.aerosolDensity);
    backend->GetParameters().SetInt("u_AtmosphereStepCount", quality.skySteps);
    backend->GetParameters().SetColor("u_AtmosphereAtlas",
        { static_cast<float32>(quality.aerialWidth), static_cast<float32>(quality.aerialHeight),
          static_cast<float32>(quality.aerialSlices), static_cast<float32>(quality.atlasColumns) });
    backend->GetParameters().SetMatrix4("u_AtmosphereInverseProjection", frame.inverseProjection);
    backend->GetParameters().SetMatrix4("u_AtmosphereCameraWorldRotation", frame.cameraWorldRotation);
    backend->GetParameters().SetFloat("u_AtmosphereGroundRadiusKm", static_cast<float32>(frame.settings.planetRadiusMeters / 1000.0));
    backend->GetParameters().SetFloat("u_AtmosphereCameraHeightKm", frame.cameraHeightKm);
    backend->GetParameters().SetVector3("u_AtmosphereCameraUp", frame.cameraUp);
    backend->GetParameters().SetVector3("u_AtmosphereSunDirection", frame.sunDirection);
    backend->GetParameters().SetColor("u_AtmosphereSunRadiance", frame.sunRadiance);
    //地球底板由天空着色器按像素合成，查找表里不再烘焙
    backend->GetParameters().SetColor("u_AtmosphereGroundBackground", frame.settings.groundBackgroundColor);
    backend->GetParameters().SetColor("u_AtmosphereSkySize",
        { static_cast<float32>(quality.skyWidth), static_cast<float32>(quality.skyHeight), 0.0f, 0.0f });
    backend->GetParameters().SetColor("u_AtmosphereTransSize",
        { static_cast<float32>(quality.transWidth), static_cast<float32>(quality.transHeight), 0.0f, 0.0f });
    backend->GetParameters().SetInt("u_AtmosphereDenseFogEnabled", frame.denseFogExtinction > 0.0f ? 1 : 0);
    backend->GetParameters().SetInt("u_AtmosphereDenseFogMode", frame.denseFogDistanceMode ? 1 : 0);
    backend->GetParameters().SetFloat("u_AtmosphereDenseFogExtinction", frame.denseFogExtinction);
    backend->GetParameters().SetColor("u_AtmosphereDenseFogScattering", frame.denseFogScattering);
    backend->GetParameters().SetColor("u_AtmosphereDenseFogProfile", frame.denseFogProfile);
    backend->GetParameters().SetFloat("u_AtmosphereDenseFogTopFade", frame.denseFogTopFadeKm);
    //槽 0 是天空查找表，槽 1 是太阳盘查询需要的透光率
    backend->GetParameters().SetInt("u_AtmosphereSkyTexture", 0);
    backend->BindTexture(0, skyTexture);
    backend->GetParameters().SetInt("u_AtmosphereTransmittanceTexture", 1);
    backend->BindTexture(1, transmittanceTexture);
    backend->GetParameters().SetInt("u_AtmosphereMultipleScatteringTexture", 2);
    backend->BindTexture(2, multipleScatteringTexture);
    backend->BindVertexInput(quad.GetVertexInput());
    {
        PROFILE("Render/Atmosphere/SubmitSkyDraw");
        backend->DrawIndexed(0, 6);
    }

    //恢复主 Pass 基线
    backend->BindVertexInput(GpuVertexInputID());
    backend->BindShaderProgram(GpuShaderProgramID());
    backend->GetPipelineState().depthWrite = true;
    backend->GetPipelineState().depthTest = true;
    return true;
}
