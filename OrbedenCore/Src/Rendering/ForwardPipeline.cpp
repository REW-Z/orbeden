#include "Rendering/ForwardPipeline.h"

#include "Log/Log.h"
#include "FileSystem/PathDefines.h"
#include "Profiler/Profiler.h"
#include "Runtime/Native/InteropText.h"
#include "Rendering/ParticleRenderer.h"
#include "Rendering/GeometryExpander.h"
#include "Rendering/Math.h"
#include "Runtime/Object/Camera.h"
#include "ResourceManager/ResourceManager.h"
#include "Runtime/CookedAssetSerializer.h"
#include "Runtime/Object/Shader.h"
#include "Runtime/Object/StaticMeshRenderer.h"
#include "Runtime/Particles/ParticleSimulationSystem.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <unordered_set>

namespace
{
    //内置 Shader 按文件名在内容根内查找：内容根的目录结构完全自由，不能假定固定路径。
    constexpr const char* ShadowDepthShaderFileName = "shadow_depth.orbshader";
    constexpr const char* SkyboxShaderFileName = "skybox.orbshader";

    //解析结果缓存。内容根变化时随 InvalidateResourceCaches 一起作废。
    struct BuiltinShaderKeys
    {
    public:
        std::string shadowDepth;
        std::string skybox;
    };

    BuiltinShaderKeys& GetBuiltinShaderKeys()
    {
        static BuiltinShaderKeys keys;
        return keys;
    }

    //在内容根内按文件名查找资源 Key；找不到返回空串。
    //打包目录内只有产物与清单、没有源文件，因此存在清单时按清单匹配。
    std::string FindContentKeyByFileName(const std::string& fileName)
    {
        if (!PathDefines::HasContentRoot()) return std::string();

        List<std::string> matches;
        List<std::string> cookedKeys;
        if (CookedAssetSerializer::ReadIndex(cookedKeys))
        {
            for (const std::string& key : cookedKeys)
            {
                if (InteropText::PathToUtf8(InteropText::PathFromUtf8(key).filename()) != fileName) continue;

                matches.push_back(key);
            }
        }
        else
        {
            //未打包的内容根按文件名递归扫描，目录结构完全自由。
            std::filesystem::path root = InteropText::PathFromUtf8(PathDefines::GetContentRoot());
            std::error_code error;
            for (std::filesystem::recursive_directory_iterator iterator(root, error), end; !error && iterator != end; iterator.increment(error))
            {
                const std::filesystem::directory_entry& entry = *iterator;
                if (PathDefines::IsRawContentPath(InteropText::PathToUtf8(entry.path().lexically_relative(root))))
                {
                    if (entry.is_directory()) iterator.disable_recursion_pending();
                    continue;
                }
                if (!entry.is_regular_file()) continue;
                if (InteropText::PathToUtf8(entry.path().filename()) != fileName) continue;

                matches.push_back(InteropText::PathToUtf8(entry.path().lexically_relative(root)));
            }
        }

        if (matches.empty()) return std::string();

        //同名多个时取字典序第一个，保证结果稳定。
        std::sort(matches.begin(), matches.end());
        if (matches.size() > 1)
        {
            Log::Warning(("Multiple files named '" + fileName + "' were found in the content root; using " + matches.front()).c_str());
        }

        return ResourceManager::ToResourceKey(matches.front());
    }

    //获取内置 Shader 的 Key，首次解析后缓存
    const std::string& ResolveBuiltinShaderKey(const char* fileName, std::string& cachedKey)
    {
        if (cachedKey.empty()) cachedKey = FindContentKeyByFileName(fileName);
        return cachedKey;
    }

    //获取内置 Shader
    Shader* GetOrLoadBuiltinShader(Ref<Shader>& shader, const std::string& key)
    {
        //读取已缓存的 Shader
        Shader* result = shader.Get();
        if (result || !shader.GetInstanceId().IsValid()) return result;

        //重新加载内置 Shader
        if (key.empty()) return nullptr;

        result = ResourceManager::Load<Shader>(key);
        shader.Set(result);
        return result;
    }

    //转换 Pass 三态开关
    bool ConvertPassToggleToBool(ShaderPassToggle value, bool baseline)
    {
        if (value == ShaderPassToggle::On) return true;
        if (value == ShaderPassToggle::Off) return false;
        return baseline;
    }

    //转换 Pass 剔除模式
    CullMode ConvertCullModeForBackend(CullMode value)
    {
        return value == CullMode::Auto ? CullMode::None : value;
    }

    //查找主方向光
    const RenderDirectionalLight* FindMainLight(const RenderScene& scene)
    {
        return scene.directionalLights.empty() ? nullptr : &scene.directionalLights[0];
    }

    //查找阴影方向光
    const RenderDirectionalLight* FindShadowLight(const RenderScene& scene)
    {
        for (const RenderDirectionalLight& light : scene.directionalLights)
        {
            if (light.castShadows) return &light;
        }

        return nullptr;
    }

    //释放天空盒 GPU 网格
    void DeleteGpuMesh(RenderBackend* backend, GpuMesh& mesh)
    {
        if (!backend) return;

        backend->DeleteVertexInput(mesh.vertexInput);
        backend->DeleteVertexInput(mesh.instancedVertexInput);
        backend->DeleteVertexBuffer(mesh.vertexBuffer);
        backend->DeleteIndexBuffer(mesh.indexBuffer);
        mesh = GpuMesh();
    }

}

void ForwardPipeline::Initialize(RenderBackend* renderBackend)
{
    //绑定渲染后端
    backend = renderBackend;
    shadows.Initialize(backend);
    atmosphere.Initialize(backend);
    builtinShadersInvalidated = true;
}

void ForwardPipeline::InvalidateResourceCaches()
{
    //释放管线 GPU 资源
    if (backend)
    {
        for (const auto& entry : offscreenTargets)
        {
            backend->DeleteRenderTarget(entry.second);
        }
        offscreenTargets.clear();
        offscreenTexture = {};
        shadows.Shutdown();
        shadows.Initialize(backend);
        DeleteGpuMesh(backend, skyboxMesh);
        drawStream.Shutdown();
    }

    //重置管线资源状态
    staticBatches.Shutdown();
    staticBatchesReady = false;
    GeometryExpander::ClearCaches();
    particleRenderer.Shutdown();
    particleRendererReady = false;
    particleSnapshot = ParticleFrameSnapshot();
    //Shader 重新导入后同一个材质可能已经补上变体，允许再报一次
    reportedMissingVariants.clear();
    submissionBuilder.InvalidateReports();
    reportedTextureOverflow.clear();
    atmosphere.InvalidateResources();
    expandedChunks.clear();
    shadowDepthShader.Set(nullptr);
    skyboxShader.Set(nullptr);
    environmentReflection = {};
    builtinShadersInvalidated = true;
    drawStreamReady = false;
    cameraItems.clear();
    cameraBatches.clear();
    //内容根可能已经换了，内置 Shader 的解析结果作废。
    GetBuiltinShaderKeys() = BuiltinShaderKeys();
}

void ForwardPipeline::Shutdown()
{
    InvalidateResourceCaches();
    shadows.Shutdown();
    atmosphere.Shutdown();
    backend = nullptr;
}

void ForwardPipeline::PrepareFrame(const RenderScene& scene, GpuResourceManager& gpuResourceManager)
{
    if (!backend) return;
    //回收所有相机都不再使用的尺寸
    std::erase_if(offscreenTargets, [&](const auto& entry)
    {
        for (const RenderCamera& camera : scene.cameras)
        {
            if (entry.first.first == (camera.viewportWidth + 1) / 2 &&
                entry.first.second == (camera.viewportHeight + 1) / 2)
            {
                return false;
            }
        }
        backend->DeleteRenderTarget(entry.second);
        return true;
    });
    GeometryExpander::ReleaseDestroyedMeshCaches();
    LoadBuiltinShaders();
    if (staticBatchesReady == false)
    {
        staticBatches.Initialize(backend);
        staticBatchesReady = true;
    }
    if (!particleRendererReady)
    {
        particleRenderer.Initialize(backend);
        particleRendererReady = true;
    }

    submissionBuilder.Initialize(&gpuResourceManager, backend->SupportsInstancing(), &particleRenderer, &staticBatches);
    shadows.BeginFrame();

    //静态几何缓存每帧刷新一次：收集候选、按内容版本重建受影响的组
    if (frameWorld) staticBatches.Refresh(*frameWorld, gpuResourceManager);

    //粒子快照每帧只抓一次，本帧所有相机共用
    if (frameWorld) CaptureParticleFrame(*frameWorld);
    else particleSnapshot = ParticleFrameSnapshot();
    //准备手动反射贴图或当前天空盒的后备采样数据
    const RenderSettings& settings = scene.renderSettings;
    Skybox* source = settings.reflectionEnvironment.GetInstanceId().IsValid()
        ? settings.reflectionEnvironment.Get() : settings.skybox.Get();
    environmentReflection = gpuResourceManager.GetEnvironmentReflection(source, settings.reflectionIntensity);
}

void ForwardPipeline::Render(const RenderScene& scene, const VisibleSet& visibleSet, GpuResourceManager& gpuResourceManager)
{
    if (!backend) return;

    //选择相机和主方向光
    backend->ProfileGpuStage("Render/GpuStage/CameraSetup");
    const RenderCamera& camera = visibleSet.camera;
    const RenderDirectionalLight* shadowLight;
    const RenderDirectionalLight* mainLight;
    {
        PROFILE("Render/CameraSetup");
        shadowLight = FindShadowLight(scene);
        mainLight = shadowLight ? shadowLight : FindMainLight(scene);
    }

    //生成当前相机的级联阴影
    if (shadowLight)
    {
        PROFILE("Render/Shadows");
        //阴影与主 Pass 共用同一份流式缓冲，必须在阴影之前就绪
        PrepareDrawStream();
        Shader* depthShader = GetOrLoadBuiltinShader(shadowDepthShader,
            ResolveBuiltinShaderKey(ShadowDepthShaderFileName, GetBuiltinShaderKeys().shadowDepth));
        shadows.Render(scene, batchedSubmissions, directSubmissions, particleSnapshot, camera,
            *shadowLight, depthShader, gpuResourceManager, particleRenderer, &staticBatches, submissionBuilder,
            drawStream, batchStats);
    }

    //准备本相机的大气查找表，必须在主 Pass 之前完成
    backend->ProfileGpuStage("Render/GpuStage/Shadows");
    //提取全屏天空覆盖层，光照缓存独立于反射开关
    const GpuMaterial* skyOverlay = nullptr;
    for (const RenderItem& item : visibleSet.renderItems)
    {
        if (item.drawQueue != DrawQueue::Refraction || !item.material || !(item.drawLayer & camera.drawLayerMask))
        {
            continue;
        }
        const GpuMaterial* material = gpuResourceManager.GetMaterial(item.material);
        if (material && material->shader && material->shader->offscreenHalf && !material->shader->passes.empty()
            && backend->HasShaderParameter(material->shader->passes.front().shaderProgram, "u_AtmosphereOverlayCapture"))
        {
            skyOverlay = material;
            break;
        }
    }
    atmosphere.PrepareCamera(scene, camera, mainLight, gpuResourceManager, skyOverlay);
    backend->ProfileGpuStage("Render/GpuStage/AtmosphereLuts");

    //开始相机主 Pass。
    //目标是引擎分配的场景缓冲，尺寸就等于视口且原点在 0，视口原点只属于最终输出目标。
    RenderPassDesc passDesc;
    passDesc.x = 0;
    passDesc.y = 0;
    passDesc.width = camera.viewportWidth;
    passDesc.height = camera.viewportHeight;
    passDesc.renderTarget = camera.renderTarget;
    passDesc.reversedDepth = camera.reversedDepth;
    passDesc.clearMode = camera.clearMode;
    passDesc.clearColor = camera.clearColor;
    {
        PROFILE("Render/MainPass/Begin");
        //输出当前采集里每个相机目标的实际配置
        if (!Profiler::IsCapturing()) reportedCaptureTargets.clear();
        else if (reportedCaptureTargets.insert(camera.renderTarget.id).second)
        {
            char message[512];
            snprintf(message, sizeof(message),
                "Main pass diagnostic: target=%u viewport=%dx%d clearMode=%u skyEnabled=%d skyMode=%u "
                "atmosphereFog=%d denseFog=%d. BeginPass separates framebuffer binding, viewport and attachment clear waits.",
                camera.renderTarget.id, camera.viewportWidth, camera.viewportHeight, static_cast<uint32>(camera.clearMode),
                scene.renderSettings.skyboxEnabled ? 1 : 0, static_cast<uint32>(scene.renderSettings.skyMode),
                scene.renderSettings.atmosphere.fogEnabled ? 1 : 0, scene.renderSettings.atmosphere.denseFog.enabled ? 1 : 0);
            Log::Info(message);
        }
        backend->BeginPass(passDesc);
        backend->GetPipelineState().depthTest = true;
        backend->GetPipelineState().depthWrite = true;
        backend->GetPipelineState().blend = false;
        backend->GetPipelineState().cull = CullMode::None;
    }
    backend->ProfileGpuStage("Render/GpuStage/MainPassState");

    //绘制 [天空盒或程序化天空]，程序化天空不可用时退回天空盒
    {
        PROFILE("Render/MainPass/Sky");
        if (camera.clearMode == ClearMode::SolidColor)
        {
            if (!atmosphere.RenderSky()) RenderSkybox(scene, camera, gpuResourceManager);
        }
    }

    //合并本相机的可见项为统一绘制项与批次
    backend->ProfileGpuStage("Render/GpuStage/Sky");
    BuildFrameBatches(scene, visibleSet, gpuResourceManager);
    PrepareDirectDraws(camera);

    //绘制 [不透明队列]
    ExecuteQueueBatches(scene, camera, gpuResourceManager, DrawQueue::Opaque, mainLight, false);
    backend->ProfileGpuStage("Render/GpuStage/Opaque");

    //绘制 [普通透明队列]
    ExecuteQueueBatches(scene, camera, gpuResourceManager, DrawQueue::Transparent, mainLight, false);
    backend->ProfileGpuStage("Render/GpuStage/Transparent");

    //结束透明渲染阶段
    {
        PROFILE("Render/MainPass/End");
        backend->EndPass();
    }

    //复制相机颜色和深度纹理
    bool cameraTexturesReady = false;
    if (camera.cameraTextureTarget.IsValid() && camera.cameraColorTexture.IsValid() && camera.cameraDepthTexture.IsValid())
    {
        PROFILE("Render/CopyCameraTextures");
        GpuRenderTargetCopyDesc copyDesc;
        copyDesc.sourceRenderTarget = camera.renderTarget;
        copyDesc.destinationRenderTarget = camera.cameraTextureTarget;
        //源与目标都是视口尺寸、原点为 0 的场景缓冲
        copyDesc.sourceX = 0;
        copyDesc.sourceY = 0;
        copyDesc.width = camera.viewportWidth;
        copyDesc.height = camera.viewportHeight;
        cameraTexturesReady = backend->CopyRenderTarget(copyDesc);
    }

    //绘制 [折射队列]
    backend->ProfileGpuStage("Render/GpuStage/CopyCameraTextures");
    {
        PROFILE("Render/RefractionPass");
        bool hasRefraction = std::any_of(cameraBatches.begin(), cameraBatches.end(),
            [](const DrawBatch& batch) { return batch.key.queue == DrawQueue::Refraction; });
        if (hasRefraction || directDraws.contains(DrawQueue::Refraction))
        {
            passDesc.clearMode = ClearMode::None;
            backend->BeginPass(passDesc);
            ExecuteQueueBatches(scene, camera, gpuResourceManager, DrawQueue::Refraction, mainLight, cameraTexturesReady);
            backend->EndPass();
        }
    }
    backend->ProfileGpuStage("Render/GpuStage/Refraction");

    {
        PROFILE("Render/FinishCamera");
        //结束相机主 Pass
        backend->GetPipelineState().blend = false;
        backend->GetPipelineState().depthWrite = true;
        backend->GetPipelineState().depthTest = true;
        backend->GetPipelineState().cull = CullMode::None;
        backend->BindVertexInput(GpuVertexInputID());
        backend->BindShaderProgram(GpuShaderProgramID());
    }
}

//把当前相机的可见项合并为统一的绘制项与批次
void ForwardPipeline::BuildFrameBatches(const RenderScene& scene, const VisibleSet& visibleSet, GpuResourceManager& gpuResourceManager)
{
    PROFILE("Render/BuildBatches");
    {
        PROFILE("Render/Batching/CollectItems");
        submissionBuilder.BuildCameraItems(scene, visibleSet, batchedSubmissions,
            particleSnapshot, cameraItems);
    }
    {
        PROFILE("Render/Batching/SortItems");
        submissionBuilder.SortItems(visibleSet.camera, cameraItems);
    }
    {
        PROFILE("Render/Batching/EmitBatches");
        submissionBuilder.BuildBatches(cameraItems, cameraBatches, batchStats);
    }
    {
        PROFILE("Render/Batching/Clear");
        submissionBuilder.Clear();
    }
}

//按提交入口分流本帧实例
void ForwardPipeline::SetDrawSubmissions(const List<InstanceSubmission>* submissions)
{
    drawSubmissions = submissions;
    batchedSubmissions.clear();
    directSubmissions.clear();
    directDraws.clear();
    if (submissions)
    {
        for (const InstanceSubmission& submission : *submissions)
        {
            auto& target = submission.drawQueue ? directSubmissions : batchedSubmissions;
            target.push_back(&submission);
        }
    }
}

//筛选当前相机的实例列表并记录子队列
void ForwardPipeline::PrepareDirectDraws(const RenderCamera& camera)
{
    PROFILE("Render/PrepareDirectDraws");
    directDraws.clear();
    for (const InstanceSubmission* direct : directSubmissions)
    {
        const InstanceSubmission& submission = *direct;
        if ((!submission.indirect && submission.gpuInstances.empty())
            || (!submission.options.camera.IsNull() && submission.options.camera != camera.ens)
            || (submission.options.drawLayer & camera.drawLayerMask) == 0
            || (submission.worldBounds.valid && !Orbeden::Math::Intersects(camera.viewFrustum, submission.worldBounds)))
        {
            continue;
        }

        directDraws[*submission.drawQueue][submission.drawSubQueue].push_back(&submission);
    }
}

//按指定队列执行批次并追加直接绘制
void ForwardPipeline::ExecuteQueueBatches(const RenderScene& scene, const RenderCamera& camera,
    GpuResourceManager& gpuResourceManager, DrawQueue drawQueue, const RenderDirectionalLight* mainLight,
    bool cameraTexturesReady)
{
    PROFILE(drawQueue == DrawQueue::Opaque ? "Render/DrawBatches/Opaque"
        : drawQueue == DrawQueue::Transparent ? "Render/DrawBatches/Transparent"
        : "Render/DrawBatches/Refraction");
    std::unordered_set<uint32> configuredPrograms;
    boundMaterial = nullptr;
    boundMaterialProgram = 0;

    //按子队列插入直接绘制列表
    static const std::map<int32, List<const InstanceSubmission*>> emptySubQueues;
    const auto direct = directDraws.find(drawQueue);
    const auto& subQueues = direct == directDraws.end() ? emptySubQueues : direct->second;
    auto subQueue = subQueues.begin();
    auto drawSubQueue = [&]()
    {
        for (const InstanceSubmission* submission : subQueue->second)
        {
            ExecuteDirectDraw(*submission, scene, camera, gpuResourceManager, mainLight, cameraTexturesReady, configuredPrograms);
        }
        ++subQueue;
    };

    //先执行当前子队列的通用批次
    for (const DrawBatch& batch : cameraBatches)
    {
        if (batch.key.queue != drawQueue)
        {
            continue;
        }
        while (subQueue != subQueues.end() && subQueue->first < batch.key.subQueue)
        {
            drawSubQueue();
        }
        ExecuteBatch(batch, scene, camera, gpuResourceManager, mainLight, cameraTexturesReady, configuredPrograms);
    }
    while (subQueue != subQueues.end())
    {
        drawSubQueue();
    }
}

//执行单个批次，按几何模式分派到实例或普通绘制
void ForwardPipeline::ExecuteBatch(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
    GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
    std::unordered_set<uint32>& configuredPrograms)
{
    if (batch.items.empty()) return;

    const GpuMaterial* material = gpuResourceManager.GetMaterial(cameraItems[batch.items[0]].material);
    if (!material || !material->shader || material->shader->passes.empty())
    {
        ++batchStats.invalidResources;
        return;
    }

    if (batch.key.mode == GeometryMode::Instanced)
    {
        ExecuteInstancedBatch(batch, scene, camera, gpuResourceManager, mainLight, cameraTexturesReady, *material, configuredPrograms);
        return;
    }

    if (batch.key.mode == GeometryMode::Expanded)
    {
        ExecuteExpandedBatch(batch, scene, camera, gpuResourceManager, mainLight, cameraTexturesReady, *material, configuredPrograms);
        return;
    }

    if (batch.key.mode == GeometryMode::TrailInstanced)
    {
        ExecuteTrailInstancedBatch(batch, scene, camera, gpuResourceManager, mainLight, cameraTexturesReady, *material, configuredPrograms);
        return;
    }

    ExecuteUniformBatch(batch, scene, camera, gpuResourceManager, mainLight, cameraTexturesReady, *material, configuredPrograms);
}

//记录一次因材质缺少几何变体而跳过的粒子绘制
void ForwardPipeline::ReportMissingGeometryVariant(Material* source, const GpuShader& shader, const char* variant)
{
    //同一材质只报一次：Billboard 每颗粒子自成一个批次，不去重会每帧刷屏
    int32 key = source ? source->GetObjectId() : 0;
    if (!reportedMissingVariants.insert(key).second) return;

    std::string message = "Particle draw skipped: material '";
    message += source ? source->name : std::string("<none>");
    message += "' uses shader '";
    message += shader.source ? shader.source->name : std::string("<none>");
    message += "' without the ";
    message += variant;
    message += " geometry variant. Re-import the shader after fixing the declaration: "
        "expandedGeometry off disables the expanded path, and trails require the Particle contract.";
    Log::Error(message.c_str());
}

//刷新粒子渲染快照
void ForwardPipeline::CaptureParticleFrame(World& world)
{
    particleRenderer.ClearCameraScratch();

    ParticleSimulationSystem* simulation = ParticleSimulationSystem::Current();
    if (!simulation)
    {
        particleSnapshot = ParticleFrameSnapshot();
        return;
    }

    //编辑态预览优先：只要还有预览根，相机就该看预览那一份。
    //这里判「有没有内容」而不是「有没有在推进」，否则暂停的下一帧会切回空的 runtime 上下文，画面整片消失。
    //Play 期间例外：预览那一路在 Play 时不推进，照画就是停在空中的一堆粒子，所以这段必须看 runtime
    bool usePreview = simulation->HasPreviewContent() && !world.IsRuntimeActive();
    const ParticleSimulationContext& context = simulation->GetRenderContext(usePreview);
    particleRenderer.CaptureFrame(world, context, particleSnapshot);
}

//以展开几何执行批次
bool ForwardPipeline::ExecuteExpandedBatch(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
    GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
    const GpuMaterial& material, std::unordered_set<uint32>& configuredPrograms)
{
    const GpuShaderPass& shaderPass = material.shader->passes[0];
    if (!shaderPass.expandedProgram.IsValid())
    {
        ++batchStats.failedUploads;
        ReportMissingGeometryVariant(cameraItems[batch.items[0]].material, *material.shader, "expanded");
        return false;
    }

    //持久静态批直接绑定缓存组的顶点输入，不重新展开也不上传
    if (batch.persistentGeometry)
    {
        const StaticBatchGroup* group = staticBatches.GetGroup(batch.staticGroup);
        if (!group || !group->vertexInput.IsValid())
        {
            ++batchStats.invalidResources;
            return false;
        }

        if (!BindDrawState(batch, scene, camera, mainLight, cameraTexturesReady, material,
            shaderPass.expandedProgram.id, configuredPrograms))
        {
            ++batchStats.invalidResources;
            return false;
        }
        backend->BindVertexInput(group->vertexInput);
        backend->DrawIndexed(batch.key.indexStart, batch.key.indexCount);
        ++batchStats.dynamicBatchDraws;
        return true;
    }

    if (!PrepareDrawStream()) return false;

    particleRenderer.ExpandBatch(batch, cameraItems, expandedChunks, gpuResourceManager);
    if (expandedChunks.empty()) return false;

    {
        if (!BindDrawState(batch, scene, camera, mainLight, cameraTexturesReady, material,
            shaderPass.expandedProgram.id, configuredPrograms))
        {
            ++batchStats.invalidResources;
            return false;
        }
        backend->BindVertexInput(drawStream.GetExpandedVertexInput());
    }

    bool drew = false;
    for (const ExpandedGeometryChunk& chunk : expandedChunks)
    {
        if (chunk.vertices.empty() || chunk.indices.empty()) continue;
        {
            if (!drawStream.UploadExpanded(chunk.vertices, chunk.indices))
            {
                ++batchStats.failedUploads;
                Log::Error("ForwardPipeline expanded draw skipped: the geometry upload was rejected.");
                continue;
            }
        }

        batchStats.uploadedBytes += static_cast<uint64>(chunk.vertices.size()) * sizeof(GpuExpandedVertex) +
            static_cast<uint64>(chunk.indices.size()) * sizeof(uint32);
        batchStats.expandedVertices += chunk.vertices.size();
        batchStats.expandedIndices += chunk.indices.size();
        backend->DrawIndexed(0, static_cast<uint32>(chunk.indices.size()));
        ++batchStats.dynamicBatchDraws;
        drew = true;
    }

    return drew;
}

//以拖尾实例执行批次
bool ForwardPipeline::ExecuteTrailInstancedBatch(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
    GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
    const GpuMaterial& material, std::unordered_set<uint32>& configuredPrograms)
{
    if (!backend || !backend->SupportsInstancing()) return false;
    if (!PrepareDrawStream()) return false;
    //共享四边形只在拖尾路径使用，按需创建
    if (!particleRenderer.PrepareQuad()) return false;

    const GpuShaderPass& shaderPass = material.shader->passes[0];
    if (!shaderPass.trailInstancedProgram.IsValid())
    {
        ++batchStats.failedUploads;
        ReportMissingGeometryVariant(cameraItems[batch.items[0]].material, *material.shader, "trail instanced");
        return false;
    }

    particleRenderer.BuildTrailInstances(batch, cameraItems, trailInstanceScratch);
    if (trailInstanceScratch.empty()) return false;

    {
        if (!drawStream.UploadTrailInstances(trailInstanceScratch))
        {
            ++batchStats.failedUploads;
            Log::Error("ForwardPipeline trail draw skipped: the instance upload was rejected.");
            return false;
        }
    }

    batchStats.uploadedBytes += static_cast<uint64>(trailInstanceScratch.size()) * sizeof(GpuTrailInstance);
    batchStats.submittedInstances += trailInstanceScratch.size();

    if (!BindDrawState(batch, scene, camera, mainLight, cameraTexturesReady, material,
        shaderPass.trailInstancedProgram.id, configuredPrograms))
    {
        ++batchStats.invalidResources;
        return false;
    }
    backend->BindVertexInput(particleRenderer.GetQuadVertexInput(GeometryMode::TrailInstanced));
    if (!backend->BindInstanceBuffer(drawStream.GetInstanceBuffer(), 0))
    {
        ++batchStats.failedUploads;
        return false;
    }

    //共享四边形固定六个索引
    backend->DrawIndexedInstanced(0, 6, static_cast<uint32>(trailInstanceScratch.size()));
    ++batchStats.instancedDraws;
    return true;
}

//以普通单绘制执行批次，多 Pass 来源在这里逐对象跑完全部 Pass
bool ForwardPipeline::ExecuteUniformBatch(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
    GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
    const GpuMaterial& material, std::unordered_set<uint32>& configuredPrograms)
{
    //按需分配半分辨率线性 HDR 目标
    RenderPassDesc halfPass;
    RenderPassDesc scenePass;
    if (material.shader->offscreenHalf)
    {
        halfPass.width = (camera.viewportWidth + 1) / 2;
        halfPass.height = (camera.viewportHeight + 1) / 2;
        halfPass.reversedDepth = camera.reversedDepth;
        halfPass.clearMode = ClearMode::ColorOnly;
        halfPass.clearColor = { 0, 0, 0, 0 };
        auto& target = offscreenTargets[{ halfPass.width, halfPass.height }];
        if (!target.IsValid())
        {
            GpuRenderTargetDesc desc;
            desc.width = halfPass.width;
            desc.height = halfPass.height;
            desc.format = GpuRenderTargetFormat::RGBA16F;
            desc.colorOnly = true;
            desc.linearColorFilter = true;
            target = backend->CreateRenderTarget(desc);
            if (!target.IsValid())
            {
                ++batchStats.invalidResources;
                Log::Error("ForwardPipeline failed to allocate OffscreenHalf.");
                return false;
            }
        }
        halfPass.renderTarget = target;
        offscreenTexture = backend->GetRenderTargetColorTexture(target);
        scenePass.width = camera.viewportWidth;
        scenePass.height = camera.viewportHeight;
        scenePass.reversedDepth = camera.reversedDepth;
        scenePass.clearMode = ClearMode::None;
        scenePass.renderTarget = camera.renderTarget;
    }

    bool drew = false;
    for (uint32 itemIndex : batch.items)
    {
        const DrawItem& item = cameraItems[itemIndex];
        const GpuMesh* mesh = gpuResourceManager.GetMesh(item.mesh);
        if (!mesh)
        {
            ++batchStats.invalidResources;
            Log::Error("ForwardPipeline draw skipped: mesh GPU resources are invalid.");
            continue;
        }

        //同一对象依次完成全部 Pass 再进入下一个对象，保持既有 Pass 顺序语义
        for (const GpuShaderPass& shaderPass : material.shader->passes)
        {
            //大气光照已在不透明队列之前提交
            if (material.shader->offscreenHalf && shaderPass.name == "AtmosphereLight")
            {
                break;
            }
            if (!shaderPass.shaderProgram.IsValid())
            {
                continue;
            }

            if (!BindDrawState(batch, scene, camera, mainLight, cameraTexturesReady, material,
                shaderPass.shaderProgram.id, configuredPrograms))
            {
                ++batchStats.invalidResources;
                return drew;
            }
            {
                std::span<const DrawParameterData> parameters = item.hasDrawParameters
                    ? std::span<const DrawParameterData>(&item.drawParameters, 1) : std::span<const DrawParameterData>();
                usize uploadedBytes = 0;
                if (!backend->BindDrawParameters(parameters, uploadedBytes))
                {
                    ++batchStats.invalidResources;
                    if (material.shader->offscreenHalf)
                    {
                        break;
                    }
                    continue;
                }
                batchStats.uploadedBytes += uploadedBytes;
            }
            //切换离屏附件并应用合成阶段的独立绘制状态
            bool writeOffscreen = material.shader->offscreenHalf && &shaderPass == &material.shader->passes.front();
            if (material.shader->offscreenHalf)
            {
                auto& state = backend->GetPipelineState();
                bool opaque = batch.key.queue == DrawQueue::Opaque;
                state.depthTest = !writeOffscreen && ConvertPassToggleToBool(shaderPass.state.depthTest, true);
                state.depthWrite = !writeOffscreen && ConvertPassToggleToBool(shaderPass.state.depthWrite, opaque);
                state.blend = !writeOffscreen && ConvertPassToggleToBool(shaderPass.state.blend, !opaque);
                state.cull = ConvertCullModeForBackend(shaderPass.state.cull);
                if (writeOffscreen)
                {
                    backend->EndPass();
                    backend->BeginPass(halfPass);
                }
            }
            backend->GetParameters().SetMatrix4("u_Model", item.model);
            backend->BindVertexInput(mesh->vertexInput);
            backend->DrawIndexed(item.indexStart, item.indexCount);
            if (writeOffscreen)
            {
                backend->EndPass();
                backend->BeginPass(scenePass);
            }
            ++batchStats.ordinaryDraws;
            drew = true;
        }
    }

    return drew;
}

//以实例绘制执行批次
bool ForwardPipeline::ExecuteInstancedBatch(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
    GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
    const GpuMaterial& material, std::unordered_set<uint32>& configuredPrograms)
{
    if (!backend || !backend->SupportsInstancing()) return false;
    if (!PrepareDrawStream()) return false;

    const GpuShaderPass& shaderPass = material.shader->passes[0];
    if (!shaderPass.instancedProgram.IsValid())
    {
        //材质没编译出实例变体（编译失败）：本批不画，但要报出原因而不是静默丢弃
        ++batchStats.failedUploads;
        ReportMissingGeometryVariant(cameraItems[batch.items[0]].material, *material.shader, "instanced");
        return false;
    }

    //四边形来源没有网格，实例顶点输入取自粒子渲染器的共享四边形
    const DrawItem& first = cameraItems[batch.items[0]];
    GpuVertexInputID instancedInput;
    if (first.geometry == DrawGeometry::Mesh)
    {
        const GpuMesh* mesh = gpuResourceManager.GetMesh(first.mesh);
        instancedInput = mesh ? mesh->instancedVertexInput : GpuVertexInputID();
    }
    else
    {
        particleRenderer.PrepareQuad();
        instancedInput = particleRenderer.GetQuadVertexInput(GeometryMode::Instanced);
    }

    if (!instancedInput.IsValid())
    {
        ++batchStats.invalidResources;
        Log::Error("ForwardPipeline instanced draw skipped: the instance vertex input is invalid.");
        return false;
    }

    //实例顺序必须与透明排序序列一致，构建与阴影 Pass 共用同一份实现
    batchStats.invalidTransforms += particleRenderer.BuildMeshInstances(batch, cameraItems, instanceScratch,
        first.hasDrawParameters ? &drawParameterScratch : nullptr);
    const auto parameters = first.hasDrawParameters
        ? std::span<const DrawParameterData>(drawParameterScratch) : std::span<const DrawParameterData>();
    return DrawMeshInstances(batch, scene, camera, mainLight, cameraTexturesReady, material, instancedInput,
        instanceScratch, parameters, configuredPrograms);
}

//执行一份已分批的实例列表
void ForwardPipeline::ExecuteDirectDraw(const InstanceSubmission& submission, const RenderScene& scene, const RenderCamera& camera,
    GpuResourceManager& gpuResourceManager, const RenderDirectionalLight* mainLight, bool cameraTexturesReady,
    std::unordered_set<uint32>& configuredPrograms)
{
    Mesh* mesh = submission.mesh.Get();
    Material* sourceMaterial = submission.material.Get();
    if (!mesh || !sourceMaterial || submission.world->GetContentRevision() != submission.contentRevision
        || submission.subMeshIndex >= mesh->subMeshes.size())
    {
        return;
    }

    //读取本次绘制使用的子网格和材质
    const SubMesh& subMesh = mesh->subMeshes[submission.subMeshIndex];
    if (subMesh.indexCount == 0 || subMesh.indexStart > mesh->indices.size()
        || subMesh.indexCount > mesh->indices.size() - subMesh.indexStart)
    {
        return;
    }

    const GpuMaterial* material = gpuResourceManager.GetMaterial(sourceMaterial);
    if (!material || !material->shader || material->shader->passes.size() != 1)
    {
        ++batchStats.invalidResources;
        return;
    }

    const GpuShaderPass& pass = material->shader->passes.front();
    if (!submission.indirect && (!pass.instancedProgram.IsValid() || pass.instanceCapacity == 0))
    {
        ++batchStats.failedUploads;
        ReportMissingGeometryVariant(sourceMaterial, *material->shader, "instanced");
        return;
    }

    const GpuMesh* gpuMesh = gpuResourceManager.GetMesh(mesh);
    if (!gpuMesh || !(submission.indirect ? gpuMesh->vertexInput : gpuMesh->instancedVertexInput).IsValid())
    {
        ++batchStats.invalidResources;
        return;
    }

    //解析本次绘制的固定状态
    DrawBatch batch;
    batch.key.queue = *submission.drawQueue;
    batch.key.indexStart = subMesh.indexStart;
    batch.key.indexCount = subMesh.indexCount;
    batch.key.receiveShadows = submission.options.receiveShadows;
    const bool alphaBlended = batch.key.queue != DrawQueue::Opaque;
    batch.key.depthTest = pass.state.depthTest != ShaderPassToggle::Off;
    batch.key.depthWrite = pass.state.depthWrite == ShaderPassToggle::Auto
        ? !alphaBlended : pass.state.depthWrite == ShaderPassToggle::On;
    batch.key.blend = pass.state.blend == ShaderPassToggle::Auto ? alphaBlended : pass.state.blend == ShaderPassToggle::On;
    batch.key.cull = static_cast<uint32>(pass.state.cull == CullMode::Auto ? CullMode::None : pass.state.cull);

    //绑定普通顶点输入并从存储缓冲读取实例
    if (submission.indirect)
    {
        PROFILE("Render/Indirect");
        //从地表材质共用的资源缓存取句柄，上传结束后再绑定绘制状态
        computeScratch.clear();
        for (const auto& range : submission.computeDispatches)
        {
            auto& gpu = computeScratch.emplace_back();
            gpu.firstGroup = range.firstGroup;
            gpu.groupsX = range.groupsX;
            gpu.groupsY = range.groupsY;
            gpu.groupsZ = range.groupsZ;
            for (uint32 slot = 0; slot < ComputeTextureSlots; ++slot)
            {
                if (!(range.textureMask & (1u << slot))) continue;
                Texture2D* texture = range.textures[slot].Get();
                if (!texture || texture->IsRenderTarget() || !(gpu.textures[slot] = gpuResourceManager.GetTexture(texture)).IsValid())
                {
                    ++batchStats.invalidResources;
                    return;
                }
            }
        }
        if (!pass.shaderProgram.IsValid() || !BindDrawState(batch, scene, camera, mainLight, cameraTexturesReady,
            *material, pass.shaderProgram.id, configuredPrograms))
        {
            ++batchStats.invalidResources;
            return;
        }
        backend->BindVertexInput(gpuMesh->vertexInput);
        //结束前一段队列计时并单独采集间接批次
        backend->ProfileGpuStage(batch.key.queue == DrawQueue::Opaque ? "Render/GpuStage/Opaque"
            : batch.key.queue == DrawQueue::Transparent ? "Render/GpuStage/Transparent" : "Render/GpuStage/Refraction");
        if (!backend->DispatchAndDrawIndexed(submission.indirect, submission.indirectHeader, computeScratch))
        {
            ++batchStats.failedUploads;
            return;
        }
        backend->ProfileGpuStage("Render/GpuStage/IndirectDraw");
        batchStats.instancedDraws += submission.indirect->commandCount;
        return;
    }

    //按设备容量绘制连续的实例和参数
    const std::span<const GpuMeshInstance> instances(submission.gpuInstances);
    const std::span<const DrawParameterData> parameters(submission.drawParameters);
    for (usize start = 0; start < instances.size();)
    {
        const usize count = std::min<usize>(pass.instanceCapacity, instances.size() - start);
        if (!DrawMeshInstances(batch, scene, camera, mainLight, cameraTexturesReady, *material, gpuMesh->instancedVertexInput,
            instances.subspan(start, count), parameters.empty() ? parameters : parameters.subspan(start, count), configuredPrograms))
        {
            return;
        }
        start += count;
    }
}

//绑定实例缓冲与参数并调用后端
bool ForwardPipeline::DrawMeshInstances(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
    const RenderDirectionalLight* mainLight, bool cameraTexturesReady, const GpuMaterial& material,
    GpuVertexInputID input, std::span<const GpuMeshInstance> instances, std::span<const DrawParameterData> parameters,
    std::unordered_set<uint32>& configuredPrograms)
{
    if (instances.empty() || !PrepareDrawStream())
    {
        return false;
    }
    if (!drawStream.UploadMeshInstances(instances))
    {
        ++batchStats.failedUploads;
        Log::Error("ForwardPipeline instanced draw skipped: the instance upload was rejected.");
        return false;
    }

    batchStats.uploadedBytes += static_cast<uint64>(instances.size()) * sizeof(GpuMeshInstance);
    batchStats.submittedInstances += instances.size();
    if (!BindDrawState(batch, scene, camera, mainLight, cameraTexturesReady, material,
        material.shader->passes.front().instancedProgram.id, configuredPrograms))
    {
        ++batchStats.invalidResources;
        return false;
    }
    backend->BindVertexInput(input);
    if (!backend->BindInstanceBuffer(drawStream.GetInstanceBuffer(), 0))
    {
        ++batchStats.failedUploads;
        return false;
    }

    //上传同一绘制顺序的参数并绘制
    usize uploadedBytes = 0;
    if (!backend->BindDrawParameters(parameters, uploadedBytes))
    {
        ++batchStats.invalidResources;
        return false;
    }
    batchStats.uploadedBytes += uploadedBytes;
    backend->DrawIndexedInstanced(batch.key.indexStart, batch.key.indexCount, static_cast<uint32>(instances.size()));
    ++batchStats.instancedDraws;
    return true;
}

//绑定一个批次的固定功能状态、公共 uniform 与材质参数
bool ForwardPipeline::BindDrawState(const DrawBatch& batch, const RenderScene& scene, const RenderCamera& camera,
    const RenderDirectionalLight* mainLight, bool cameraTexturesReady, const GpuMaterial& material, uint32 programId,
    std::unordered_set<uint32>& configuredPrograms)
{
    if (!material.shader) return false;
    auto found = material.shader->programBindings.find(programId);
    if (found == material.shader->programBindings.end()) return false;
    const GpuShaderBindings& bindings = found->second;
    if (bindings.textureCount > backend->GetFragmentTextureUnitCount())
    {
        int32 key = material.sourceShader ? material.sourceShader->GetObjectId() : 0;
        if (reportedTextureOverflow.insert(key).second)
        {
            std::string message = "ForwardPipeline refused shader '";
            message += material.sourceShader ? material.sourceShader->name : std::string("<none>");
            message += "': the active program needs " + std::to_string(bindings.textureCount);
            message += " texture slots, but the backend exposes only ";
            message += std::to_string(backend->GetFragmentTextureUnitCount()) + ".";
            Log::Error(message.c_str());
        }
        return false;
    }

    //uniform 只对当前绑定生效，必须在这一步就把目标 program 绑上
    backend->BindShaderProgram(GpuShaderProgramID{ programId });
    ShaderParameters& parameters = backend->GetParameters();
    backend->GetPipelineState().depthTest = batch.key.depthTest != 0;
    backend->GetPipelineState().depthWrite = batch.key.depthWrite != 0;
    backend->GetPipelineState().blend = batch.key.blend != 0;
    //混合方程由来源与队列共同决定，材质无法覆盖
    backend->GetPipelineState().blendMode = batch.key.blendMode;
    backend->GetPipelineState().cull = ConvertCullModeForBackend(static_cast<CullMode>(batch.key.cull));

    const GpuTextureID skyReflection = bindings.atmosphereReflectionSlot >= 0
        ? atmosphere.GetSkyReflectionTexture() : GpuTextureID();
    const bool useSkyReflection = skyReflection.IsValid();

    //相机、光照与环境反射对本队列的每个 program 只提交一次
    if (configuredPrograms.insert(programId).second)
    {
        if (bindings.useViewProjection) parameters.SetMatrix4("u_ViewProjection", camera.gpuViewProjectionMatrix);
        if (bindings.useShadowUniforms) shadows.BindUniforms(camera);
        if (bindings.useCameraPosition) parameters.SetVector3("u_CameraPosition", camera.position);
        if (bindings.useCameraNearPlane) parameters.SetFloat("u_CameraNearPlane", camera.nearPlane);
        if (bindings.useCameraFarPlane) parameters.SetFloat("u_CameraFarPlane", camera.farPlane);
        if (bindings.useCameraReversedDepth) parameters.SetInt("u_CameraReversedDepth", camera.reversedDepth ? 1 : 0);
        if (bindings.useTime) parameters.SetFloat("u_Time", camera.elapsedTime);
        if (bindings.useCameraTextures)
            parameters.SetInt("u_UseCameraTextures", batch.key.queue == DrawQueue::Refraction && cameraTexturesReady ? 1 : 0);
        if (bindings.useAmbientColor) parameters.SetColor("u_AmbientColor", scene.renderSettings.ambientColor);
        if (bindings.useEnvironmentIntensity)
        {
            parameters.SetFloat("u_EnvironmentIntensity", useSkyReflection
                ? scene.renderSettings.reflectionIntensity : environmentReflection.intensity);
        }
        if (bindings.atmosphereReflectionSlot >= 0)
        {
            parameters.SetInt("u_UseAtmosphereReflection", useSkyReflection ? 1 : 0);
            if (useSkyReflection)
            {
                atmosphere.BindSkyReflectionUniforms();
            }
        }
        if (bindings.useEnvironmentMaxLod) parameters.SetFloat("u_EnvironmentMaxLod", environmentReflection.maxLod);
        if (bindings.useLightDirection)
            parameters.SetVector3("u_LightDirection", mainLight ? mainLight->direction : vector3{ 0.0f, -1.0f, 0.0f });
        if (bindings.useLightColor)
            parameters.SetColor("u_LightColor", mainLight ? mainLight->color : color{ 1.0f, 1.0f, 1.0f, 1.0f });
        if (bindings.useLightIntensity) parameters.SetFloat("u_LightIntensity", mainLight ? mainLight->intensity : 0.0f);
        if (bindings.useShadowStrength)
            parameters.SetFloat("u_ShadowStrength", mainLight ? std::clamp(mainLight->shadowStrength, 0.0f, 1.0f) : 0.0f);
        if (bindings.useAtmosphereUniforms) atmosphere.BindMaterialUniforms();
    }

    //以下参数随批次变化，即使 program 已经配置过也必须重设。
    //实例模式的每实例 tint 与 uv 走顶点属性，这两个 uniform 不会被声明。
    if (bindings.useInstanceTint) parameters.SetColor("u_InstanceTint", { 1.0f, 1.0f, 1.0f, 1.0f });
    if (bindings.useInstanceUvRect) parameters.SetColor("u_InstanceUvRect", { 0.0f, 0.0f, 1.0f, 1.0f });
    //加性与 Alpha 混合的加雾方式不同，不能共用缓存值
    if (bindings.useAtmosphereAdditive)
        parameters.SetInt("u_AtmosphereAdditive", batch.key.blendMode == BlendMode::Additive ? 1 : 0);

    if (bindings.useReceiveShadows) parameters.SetInt("u_ReceiveShadows", batch.key.receiveShadows ? 1 : 0);
    if (boundMaterial == &material && boundMaterialRevision == material.bindingRevision && boundMaterialProgram == programId)
        return true;

    //提交变化的材质参数与纹理
    material.BindProperties(*backend, bindings);

    //绑定程序实际使用的公共纹理
    if (bindings.shadowTextureSlot >= 0 || bindings.useShadowMap) shadows.BindTexture(bindings.shadowTextureSlot);
    if (bindings.environmentSlot >= 0)
    {
        parameters.SetInt("u_EnvironmentTexture", bindings.environmentSlot);
        backend->BindCubeTexture(static_cast<uint32>(bindings.environmentSlot), environmentReflection.texture);
    }
    if (bindings.atmosphereReflectionSlot >= 0)
    {
        parameters.SetInt("u_AtmosphereReflectionTexture", bindings.atmosphereReflectionSlot);
        backend->BindTexture(static_cast<uint32>(bindings.atmosphereReflectionSlot), skyReflection);
    }
    bool useCameraTextures = batch.key.queue == DrawQueue::Refraction && cameraTexturesReady;
    if (bindings.offscreenSlot >= 0)
    {
        parameters.SetInt("u_OffscreenTexture", bindings.offscreenSlot);
        backend->BindTexture(static_cast<uint32>(bindings.offscreenSlot), offscreenTexture);
    }
    if (bindings.cameraColorSlot >= 0)
    {
        parameters.SetInt("u_CameraColorTexture", bindings.cameraColorSlot);
        backend->BindTexture(static_cast<uint32>(bindings.cameraColorSlot), useCameraTextures ? camera.cameraColorTexture : GpuTextureID());
    }
    if (bindings.cameraDepthSlot >= 0)
    {
        parameters.SetInt("u_CameraDepthTexture", bindings.cameraDepthSlot);
        backend->BindDepthTexture(static_cast<uint32>(bindings.cameraDepthSlot), useCameraTextures ? camera.cameraDepthTexture : GpuDepthTextureID());
    }
    atmosphere.BindLight(bindings.atmosphereLightSlot);
    if (bindings.atmosphereRadianceSlot >= 0 || bindings.atmosphereOpticalDepthSlot >= 0
        || bindings.atmosphereTransmittanceSlot >= 0 || bindings.atmosphereMultipleScatteringSlot >= 0)
    {
        atmosphere.BindMaterialTextures(bindings.atmosphereRadianceSlot, bindings.atmosphereOpticalDepthSlot,
            bindings.atmosphereTransmittanceSlot, bindings.atmosphereMultipleScatteringSlot);
    }
    boundMaterial = &material;
    boundMaterialRevision = material.bindingRevision;
    boundMaterialProgram = programId;
    return true;
}

//按需创建流式绘制缓冲
bool ForwardPipeline::PrepareDrawStream()
{
    if (drawStreamReady) return true;
    if (!backend || !backend->SupportsInstancing()) return false;

    if (!drawStream.Initialize(backend))
    {
        Log::Error("ForwardPipeline draw stream initialization failed.");
        return false;
    }

    drawStreamReady = true;
    return true;
}

void ForwardPipeline::LoadBuiltinShaders()
{
    if (!builtinShadersInvalidated) return;

    //Editor 尚未打开项目时没有内容根；等项目加载后再解析项目内置 Shader。
    if (!PathDefines::HasContentRoot()) return;

    //阴影深度
    BuiltinShaderKeys& keys = GetBuiltinShaderKeys();
    shadowDepthShader.Set(ResourceManager::Load<Shader>(ResolveBuiltinShaderKey(ShadowDepthShaderFileName, keys.shadowDepth)));
    //天空盒
    skyboxShader.Set(ResourceManager::Load<Shader>(ResolveBuiltinShaderKey(SkyboxShaderFileName, keys.skybox)));
    builtinShadersInvalidated = false;

    //记录内置 Shader 加载错误
    if (!shadowDepthShader.Get())
    {
        Log::Error("ForwardPipeline: shadow_depth.orbshader was not found in the content root.");
    }
    if (!skyboxShader.Get())
    {
        Log::Error("ForwardPipeline: skybox.orbshader was not found in the content root.");
    }
}

bool ForwardPipeline::PrepareSkyboxMesh()
{
    if (!backend) return false;

    //复用天空盒网格
    if (skyboxMesh.IsValid()) return true;

    //定义天空盒立方体数据
    constexpr uint32 vertexFloatCount = 11;
    constexpr uint32 vertexStride = vertexFloatCount * sizeof(float32);
    const float32 positions[8][3] =
    {
        { -1.0f, -1.0f, -1.0f },
        { 1.0f, -1.0f, -1.0f },
        { 1.0f, 1.0f, -1.0f },
        { -1.0f, 1.0f, -1.0f },
        { -1.0f, -1.0f, 1.0f },
        { 1.0f, -1.0f, 1.0f },
        { 1.0f, 1.0f, 1.0f },
        { -1.0f, 1.0f, 1.0f },
    };
    const uint32 indices[] =
    {
        0, 1, 2, 2, 3, 0,
        4, 6, 5, 6, 4, 7,
        0, 4, 5, 5, 1, 0,
        3, 2, 6, 6, 7, 3,
        1, 5, 6, 6, 2, 1,
        0, 3, 7, 7, 4, 0,
    };

    //构造天空盒顶点数据
    float32 vertexData[8 * vertexFloatCount] = {};
    for (uint32 vertex = 0; vertex < 8; ++vertex)
    {
        uint32 offset = vertex * vertexFloatCount;
        vertexData[offset + 0] = positions[vertex][0];
        vertexData[offset + 1] = positions[vertex][1];
        vertexData[offset + 2] = positions[vertex][2];
    }

    //创建天空盒顶点和索引缓冲
    GpuBufferDesc vertexBufferDesc;
    vertexBufferDesc.data = vertexData;
    vertexBufferDesc.size = sizeof(vertexData);

    GpuBufferDesc indexBufferDesc;
    indexBufferDesc.data = indices;
    indexBufferDesc.size = sizeof(indices);

    skyboxMesh.vertexBuffer = backend->CreateVertexBuffer(vertexBufferDesc);
    skyboxMesh.indexBuffer = backend->CreateIndexBuffer(indexBufferDesc);
    skyboxMesh.indexCount = static_cast<uint32>(sizeof(indices) / sizeof(indices[0]));

    //创建天空盒顶点输入
    GpuVertexInputDesc inputDesc;
    inputDesc.vertexBuffer = skyboxMesh.vertexBuffer;
    inputDesc.indexBuffer = skyboxMesh.indexBuffer;
    inputDesc.stride = vertexStride;
    skyboxMesh.vertexInput = backend->CreateVertexInput(inputDesc);
    if (!skyboxMesh.IsValid())
    {
        //回收天空盒网格资源
        Log::Error("ForwardPipeline skybox setup failed: cube mesh creation failed.");
        DeleteGpuMesh(backend, skyboxMesh);
        return false;
    }

    return true;
}

void ForwardPipeline::RenderSkybox(const RenderScene& scene, const RenderCamera& camera, GpuResourceManager& gpuResourceManager)
{
    PROFILE("Render/Skybox");
    if (!scene.renderSettings.skyboxEnabled) return;

    //获取天空盒 Shader
    BuiltinShaderKeys& keys = GetBuiltinShaderKeys();
    Shader* sourceShader = GetOrLoadBuiltinShader(skyboxShader, ResolveBuiltinShaderKey(SkyboxShaderFileName, keys.skybox));
    if (!sourceShader) return;

    //获取天空盒资源
    Skybox* skybox = scene.renderSettings.skybox.Get();
    if (!skybox || !PrepareSkyboxMesh()) return;

    //上传天空盒 GPU 资源
    GpuCubeTextureID cubeTexture = gpuResourceManager.GetSkybox(skybox);
    const GpuShader* shader = gpuResourceManager.GetShader(sourceShader);
    if (!cubeTexture.IsValid() || !shader) return;

    //计算天空盒视图投影矩阵
    matrix4x4 view = camera.viewMatrix;
    view.m[12] = 0.0f;
    view.m[13] = 0.0f;
    view.m[14] = 0.0f;
    matrix4x4 viewProjection = Orbeden::Math::Mul(camera.projectionMatrix, view);

    //绘制天空盒立方体
    backend->GetPipelineState().depthTest = false;
    backend->GetPipelineState().depthWrite = false;
    backend->GetPipelineState().blend = false;
    const GpuShaderPass& shaderPass = shader->passes[0];
    backend->BindShaderProgram(shaderPass.shaderProgram);
    backend->GetParameters().SetMatrix4("u_ViewProjection", viewProjection);
    //六面天空同样受浓雾遮蔽，参数与材质共用同一套；浓雾关闭时这里写入的是关闭态
    atmosphere.BindMaterialUniforms();
    backend->GetParameters().SetInt("u_SkyboxTexture", 0);
    backend->BindCubeTexture(0, cubeTexture);
    backend->BindVertexInput(skyboxMesh.vertexInput);
    backend->DrawIndexed(0, skyboxMesh.indexCount);
    backend->BindVertexInput(GpuVertexInputID());
    backend->BindShaderProgram(GpuShaderProgramID());
    backend->GetPipelineState().depthWrite = true;
    backend->GetPipelineState().depthTest = true;
}
