#pragma once

#include "Rendering/AtmosphereRenderer.h"
#include "Rendering/Backend/RenderBackend.h"
#include "Rendering/CascadedShadowMap.h"
#include "Rendering/DrawSubmissionBuilder.h"
#include "Rendering/GpuResourceManager.h"
#include "Rendering/ParticleRenderer.h"
#include "Rendering/StaticBatchCache.h"
#include "Rendering/RenderScene.h"

#include <map>
#include <unordered_set>

//Forward 渲染管线，负责组织阴影、天空盒和场景几何的绘制顺序。
class ForwardPipeline
{
private:
    //后端接口，用于创建资源并提交绘制命令。
    RenderBackend* backend = nullptr;
    //按像素尺寸复用相机间的临时颜色目标
    std::map<std::pair<int32, int32>, GpuRenderTargetID> offscreenTargets;
    GpuTextureID offscreenTexture;

    //当前队列已提交的材质参数与纹理
    const GpuMaterial* boundMaterial = nullptr;
    uint64 boundMaterialRevision = 0;
    uint32 boundMaterialProgram = 0;

    //管线内置 shader，分别用于阴影深度和天空盒绘制。
    Ref<Shader> shadowDepthShader;
    Ref<Shader> skyboxShader;

    CascadedShadowMap shadows;
    GpuEnvironmentReflection environmentReflection;

    //物理大气：查找表与程序化天空，按相机顺序复用同一套资源
    AtmosphereRenderer atmosphere;

    //内置天空盒立方体网格。
    GpuMesh skyboxMesh;

    //内置 shader 是否需要从当前内容根目录重新加载。
    bool builtinShadersInvalidated = true;
    //记录本次采集已输出诊断信息的相机目标
    std::unordered_set<uint32> reportedCaptureTargets;

    //可绘制项合并与批次构建，按相机重用临时容器。
    DrawSubmissionBuilder submissionBuilder;
    //实例与展开几何的流式绘制缓冲。
    GpuDrawStream drawStream;
    bool drawStreamReady = false;

    //当前相机的统一绘制项与批次。
    List<DrawItem> cameraItems;
    List<DrawBatch> cameraBatches;
    //按队列与子队列记录直接绘制的提交顺序
    std::map<DrawQueue, std::map<int32, List<const InstanceSubmission*>>> directDraws;

    //本帧批次统计，由 RenderSystem 在每帧开始时清零。
    RenderBatchStats batchStats;

    //本帧生效的显式实例提交，只在一次 Render 内有效，由 RenderSystem 注入。
    const List<InstanceSubmission>* drawSubmissions = nullptr;
    List<const InstanceSubmission*> batchedSubmissions;
    List<const InstanceSubmission*> directSubmissions;
    //本帧用于刷新粒子快照的世界，由 RenderSystem 注入。
    World* frameWorld = nullptr;

    //实例数据构建的复用容器，稳态只清空不收缩。
    List<GpuComputeDispatch> computeScratch;
    List<GpuMeshInstance> instanceScratch;
    List<DrawParameterData> drawParameterScratch;
    List<GpuTrailInstance> trailInstanceScratch;
    List<ExpandedGeometryChunk> expandedChunks;

    //持久静态几何缓存，运行时每帧刷新受影响的组
    StaticBatchCache staticBatches;

    //粒子几何的来源，快照每帧刷新一次，与本帧所有相机共用。
    ParticleRenderer particleRenderer;
    ParticleFrameSnapshot particleSnapshot;
    bool particleRendererReady = false;
    //静态批缓存是否已经绑定后端
    bool staticBatchesReady = false;

    //已经报过「材质缺少几何变体」的材质编号，同一材质只报一次，资源失效时清空
    std::unordered_set<int32> reportedMissingVariants;

    //已经报过「程序纹理槽不足」的材质编号
    std::unordered_set<int32> reportedTextureOverflow;

    //刷新粒子渲染快照，runtime 与 preview 二选一。
    void CaptureParticleFrame(World& world);

    //记录一次因材质缺少几何变体而跳过的粒子绘制
    void ReportMissingGeometryVariant(Material* source, const GpuShader& shader, const char* variant);

public:
    //切换普通网格的 CPU 动态合批
    void SetMeshDynamicBatchingEnabled(bool value) { submissionBuilder.SetMeshDynamicBatchingEnabled(value); }

    //读取普通网格的 CPU 动态合批开关
    bool IsMeshDynamicBatchingEnabled() const { return submissionBuilder.IsMeshDynamicBatchingEnabled(); }

    //初始化后端引用并等待首次绘制时加载内置 shader。
    void Initialize(RenderBackend* renderBackend);

    //释放资源相关状态并保留当前渲染后端。
    void InvalidateResourceCaches();

    //释放管线持有的所有内置 GPU 资源。
    void Shutdown();

    //加载内置资源并清理相机阴影历史。
    void PrepareFrame(const RenderScene& scene, GpuResourceManager& gpuResourceManager);

    //按照既定 pass 顺序渲染指定相机的可见集合。
    void Render(const RenderScene& scene, const VisibleSet& visibleSet, GpuResourceManager& gpuResourceManager);

    //清零本帧批次统计，每帧渲染开始调用。
    void ResetBatchStats() { batchStats = RenderBatchStats(); }

    //读取本帧批次统计。
    const RenderBatchStats& GetBatchStats() const { return batchStats; }

    //供级联阴影累加同一份统计。
    RenderBatchStats& MutableBatchStats() { return batchStats; }

    //注入本帧生效的显式实例提交；传空表示没有提交。
    void SetDrawSubmissions(const List<InstanceSubmission>* submissions);

    //注入本帧的世界，用于刷新粒子渲染快照。
    void SetFrameWorld(World* world) { frameWorld = world; }

    //读取本帧生效的显式实例提交。
    const List<InstanceSubmission>* GetDrawSubmissions() const { return drawSubmissions; }

    //实例与展开几何的流式绘制缓冲，供级联阴影共用。
    GpuDrawStream& GetDrawStream() { return drawStream; }

    //按需创建流式绘制缓冲。
    bool PrepareDrawStream();

private:
    //从当前内容根目录加载管线内置 shader。
    void LoadBuiltinShaders();

    //检查后端状态，并确保天空盒 cube mesh 已创建。
    bool PrepareSkyboxMesh();

    //把当前相机的可见项合并为统一的绘制项与批次。
    void BuildFrameBatches(const RenderScene& scene, const VisibleSet& visibleSet, GpuResourceManager& gpuResourceManager);

    //按当前相机筛选直接绘制的实例列表
    void PrepareDirectDraws(const RenderCamera& camera);

    //按指定队列执行已经排好序的批次。
    void ExecuteQueueBatches(const RenderScene& scene, const RenderCamera& camera, GpuResourceManager& gpuResourceManager,
        DrawQueue drawQueue, const RenderDirectionalLight* mainLight, bool cameraTexturesReady);

    //执行单个批次，按几何模式分派。
    void ExecuteBatch(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
        GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
        std::unordered_set<uint32>& configuredPrograms);

    //以普通单绘制执行批次，多 Pass 来源在这里逐对象跑完全部 Pass。
    bool ExecuteUniformBatch(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
        GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
        const GpuMaterial& material, std::unordered_set<uint32>& configuredPrograms);

    //以实例绘制执行批次。
    bool ExecuteInstancedBatch(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
        GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
        const GpuMaterial& material, std::unordered_set<uint32>& configuredPrograms);

    //绘制提交的实例列表，按设备容量拆分连续数据
    void ExecuteDirectDraw(const InstanceSubmission& submission, const RenderScene& scene, const RenderCamera& camera,
        GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
        std::unordered_set<uint32>& configuredPrograms);

    //绑定并绘制已经打包的实例数据
    bool DrawMeshInstances(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
        const RenderDirectionalLight* mainLight, bool cameraTexturesReady, const GpuMaterial& material,
        GpuVertexInputID input, std::span<const GpuMeshInstance> instances, std::span<const DrawParameterData> parameters,
        std::unordered_set<uint32>& configuredPrograms);

    //以展开几何执行批次，按 chunk 依次上传并绘制。
    bool ExecuteExpandedBatch(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
        GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
        const GpuMaterial& material, std::unordered_set<uint32>& configuredPrograms);

    //以拖尾实例执行批次，共享四边形的 InstancedTrail 顶点输入。
    bool ExecuteTrailInstancedBatch(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
        GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
        const GpuMaterial& material, std::unordered_set<uint32>& configuredPrograms);

    //绑定一个批次的固定功能状态、公共 uniform 与材质参数；返回 false 表示该材质不允许配置
    bool BindDrawState(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
        const RenderDirectionalLight* mainLight, bool cameraTexturesReady, const GpuMaterial& material, uint32 programId,
        std::unordered_set<uint32>& configuredPrograms);

    //在当前相机的 color pass 中绘制全局天空盒。
    void RenderSkybox(const RenderScene& scene, const RenderCamera& camera, GpuResourceManager& gpuResourceManager);
};
