#pragma once

#include "Rendering/Backend/RenderBackend.h"
#include "Rendering/FullscreenQuad.h"
#include "Runtime/Object/Shader.h"
#include "Runtime/RenderSettings.h"

#include <string>

class GpuResourceManager;
struct RenderCamera;
struct GpuMaterial;
struct RenderDirectionalLight;
class RenderScene;

//大气质量档位对应的查找表尺寸与积分步数
struct AtmosphereQualityDesc
{
public:
    int32 transWidth = 0;
    int32 transHeight = 0;
    int32 aerialWidth = 0;
    int32 aerialHeight = 0;
    int32 aerialSlices = 0;
    int32 atlasColumns = 0;
    int32 skyWidth = 0;
    int32 skyHeight = 0;
    int32 viewSteps = 0;
    int32 skySteps = 0;
};

//单个相机本帧的大气输入，同时充当查找表重建的缓存键
struct AtmosphereFrame
{
public:
    bool fogActive = false;
    bool skyActive = false;
    //浓雾是独立介质：它不建查找表，也不需要空气透视或程序化天空一起开启
    bool denseFogActive = false;
    AtmosphereQuality quality = AtmosphereQuality::Low;
    float32 cameraHeightKm = 0.0f;
    float32 maxDistanceKm = 0.0f;
    vector3 cameraUp;
    vector3 sunDirection;
    color sunRadiance;
    matrix4x4 inverseProjection;
    matrix4x4 cameraWorldRotation;
    int32 viewportWidth = 0;
    int32 viewportHeight = 0;
    //当前世界的大气配置
    AtmosphereSettings settings;

    //浓雾：消光系数（每 km）、散射亮度、剖面（雾顶高度、预留、预留、参考球半径，单位 km）
    float32 denseFogExtinction = 0.0f;
    //距离雾：密度与高度无关，着色器只用距离；高度雾才读雾顶与衰减尺度
    bool denseFogDistanceMode = false;
    //雾顶内部渐变厚度，单位 km
    float32 denseFogTopFadeKm = 0.0f;
    color denseFogScattering;
    color denseFogProfile;
};

//球形大气的全部 GPU 工作：太阳透光率查找表、每相机空气透视图集、程序化天空。
//每个 ForwardPipeline 只保留一套资源，顺序服务所有相机，资源数量不随相机数量增长。
class AtmosphereRenderer
{
private:
    RenderBackend* backend = nullptr;
    FullscreenQuad quad;

    //内置 Shader，资源失效后重新加载
    Ref<Shader> transmittanceShader;
    Ref<Shader> multipleScatteringShader;
    Ref<Shader> aerialShader;
    Ref<Shader> skyLutShader;
    Ref<Shader> skyShader;
    bool shadersResolved = false;

    //当前资源的 program，随资源失效重新解析
    GpuShaderProgramID transmittancePass;
    GpuShaderProgramID multipleScatteringPass;
    GpuShaderProgramID aerialPass;
    GpuShaderProgramID skyLutPass;
    GpuShaderProgramID skyPass;

    //大气查找表和天空反射目标；颜色纹理随目标释放
    GpuRenderTargetID transmittanceTarget;
    GpuRenderTargetID multipleScatteringTarget;
    GpuRenderTargetID aerialRadianceTarget;
    GpuRenderTargetID aerialOpticalDepthTarget;
    GpuRenderTargetID skyTarget;
    GpuRenderTargetID skyReflectionTarget;
    GpuTextureID transmittanceTexture;
    GpuTextureID multipleScatteringTexture;
    GpuTextureID aerialRadianceTexture;
    GpuTextureID aerialOpticalDepthTexture;
    GpuTextureID skyTexture;
    GpuTextureID skyReflectionTexture;

    //关闭空气透视时给材质槽占位的 1×1 零纹理
    GpuTextureID neutralTexture;

    //目标创建时使用的质量档位，档位改变时先释放旧尺寸目标
    AtmosphereQuality createdQuality = AtmosphereQuality::Low;
    bool targetsCreated = false;

    //本帧的相机数据
    AtmosphereFrame frame;

    //透光率缓存键：质量、气溶胶密度与重建时使用的 program
    bool transmittanceValid = false;
    bool multipleScatteringValid = false;
    uint32 cachedMultipleScatteringProgram = 0;
    AtmosphereQuality transmittanceQuality = AtmosphereQuality::Low;
    float32 transmittanceDensity = -1.0f;
    float64 transmittanceRadius = -1.0;
    uint32 cachedTransmittanceProgram = 0;

    //视图缓存键：上次重建图集与天空时的帧数据与 program
    bool aerialValid = false;
    bool skyValid = false;
    AtmosphereFrame aerialKey;
    AtmosphereFrame skyKey;
    AtmosphereFrame skyReflectionKey;
    matrix4x4 skyReflectionBasis;
    float32 skyReflectionHorizon = 0.5f;
    bool skyReflectionActive = false;
    GpuShaderProgramID cachedSkyReflectionProgram;
    GpuShaderProgramID cachedSkyReflectionLutProgram;

    //轮换上次、本次与正在分批写入的预乘天空覆盖层
    GpuRenderTargetID overlayTargets[3]{};
    GpuTextureID overlayTextures[3]{};
    int32 overlayFront = -1;
    //每台相机在主场景绘制前生成太阳方向的介质光学厚度
    GpuRenderTargetID lightTarget;
    GpuTextureID lightTexture;
    bool lightActive = false;
    color lightVolume{};
    color lightBands{};
    vector3 lightEye{};
    vector3 lightDirection{};

    int32 overlayPrevious = -1;
    int32 overlayStrip = 0;
    int32 overlaySource = 0;
    uint32 overlayProgram = 0;
    float32 overlayStart = -1.0f;
    float32 overlayPublished = -1.0f;
    float32 overlayFrameTime = -1.0f;
    float32 reflectionTime = -1.0f;
    float32 overlayBlend = 0.0f;
    bool overlayActive = false;
    bool cachedOverlay = false;
    bool overlayDirty = false;
    bool overlayDrawn = false;

    //同一轮所有条带使用相同的位置、光照与材质参数
    vector3 overlayEye{};
    vector3 overlayUp{};
    vector3 overlaySun{};
    color overlayLight{};
    float32 overlayIntensity = 0.0f;
    float32 overlayHeight = 0.0f;
    List<float32> overlayFloats;
    List<uint64> overlayTexturesKey;
    uint32 cachedAerialProgram = 0;
    uint32 cachedSkyProgram = 0;

    //资源与配置错误每代资源只报一次
    bool reportedResourceError = false;
    bool reportedConfigError = false;
    //本帧参数只打印一次，用于核对设置是否真的送到渲染器
    bool reportedFrameState = false;

    //按质量档位取尺寸与步数
    static AtmosphereQualityDesc GetQualityDesc(AtmosphereQuality quality);

    //计算本相机本帧的大气输入
    bool BuildFrame(const RenderScene& scene, const RenderCamera& camera,
        const RenderDirectionalLight* mainLight, AtmosphereFrame& outFrame);

    //按需加载 Shader、解析 program 并创建查找表目标
    bool PrepareResources(GpuResourceManager& gpuResourceManager, const AtmosphereQualityDesc& quality,
        bool needFog, bool needSky);

    //创建一张无深度颜色目标并取回颜色纹理
    bool CreateLutTarget(int32 width, int32 height, GpuRenderTargetID& target, GpuTextureID& texture, bool reflectionSampling = false);

    //重建太阳透光率查找表
    bool UpdateTransmittance(const AtmosphereQualityDesc& quality);

    //重建单位太阳辐照度的多次散射查找表
    bool UpdateMultipleScattering();

    //重建空气透视图集
    bool UpdateAerial(const AtmosphereQualityDesc& quality);

    //重建天空查找表
    bool UpdateSky(const AtmosphereQualityDesc& quality);

    //按天空状态更新反射方向贴图
    bool UpdateSkyReflection(float32 time);

    //执行天空覆盖层提供的光照预计算
    void UpdateLight(const GpuMaterial& layer, const RenderCamera& camera, const RenderDirectionalLight& light);

    //每帧最多绘制一个天空覆盖层条带
    void UpdateSkyOverlay(const GpuMaterial& layer, const RenderCamera& camera, const RenderDirectionalLight* light);

    //比较天空散射参数
    static bool MatchesSkyLighting(const AtmosphereFrame& current, const AtmosphereFrame& other);

    //比较天空查找表依赖的观察高度与局部方向
    static bool MatchesSky(const AtmosphereFrame& current, const AtmosphereFrame& other);

    //两份帧数据是否逐字段一致，禁止对含 padding 的结构直接比较内存
    static bool MatchesFrame(const AtmosphereFrame& current, const AtmosphereFrame& other);

    //绘制一张查找表，outputKind 为 0 输出散射亮度、为 1 输出光学厚度
    bool RenderLut(GpuRenderTargetID target, int32 width, int32 height, GpuShaderProgramID program,
        int32 stepCount, int32 outputKind);

    //提交查找表与天空绘制使用的大气参数
    void BindLutUniforms();

    //释放全部查找表目标
    void ReleaseTargets();

    //记录一次资源错误
    void ReportResourceError(const std::string& message);

    //记录一次非法设置
    void ReportConfigError(const std::string& message);

public:
    //绑定后端并创建占位纹理，不提交绘制
    void Initialize(RenderBackend* renderBackend);

    //释放全部 GPU 资源并清空后端引用
    void Shutdown();

    //内容根切换后释放可重新加载的资源，保留四边形与占位纹理
    void InvalidateResources();

    //在主 Pass 之前准备本相机需要的查找表
    bool PrepareCamera(const RenderScene& scene, const RenderCamera& camera,
        const RenderDirectionalLight* mainLight, GpuResourceManager& gpuResourceManager,
        const GpuMaterial* skyOverlay = nullptr);

    //在当前 Pass 中绘制程序化天空，返回是否成功替代原天空盒
    bool RenderSky(bool reflectionCapture = false);

    //返回当前相机可用的程序化天空反射
    GpuTextureID GetSkyReflectionTexture() const { return skyReflectionActive ? skyReflectionTexture : GpuTextureID(); }

    //提交当前反射贴图的方向基与地平线位置
    void BindSkyReflectionUniforms();

    //绑定当前相机的大气光照
    void BindLight(int32 slot);

    //向当前程序提交材质的空气透视参数
    void BindMaterialUniforms();

    //绑定材质实际使用的空气透视纹理槽，负值跳过
    void BindMaterialTextures(int32 radianceSlot, int32 opticalDepthSlot, int32 transmittanceSlot, int32 multipleScatteringSlot);

    //本帧是否应用空气透视
    bool IsFogActive() const { return frame.fogActive; }

    //本帧是否使用程序化天空
    bool IsSkyActive() const { return frame.skyActive; }

    //本帧查找表覆盖的最大距离
    float32 GetMaxDistanceKm() const { return frame.maxDistanceKm; }
};
