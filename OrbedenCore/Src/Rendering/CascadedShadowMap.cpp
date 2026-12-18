#include "Rendering/CascadedShadowMap.h"
#include "Rendering/ParticleRenderer.h"
#include "Rendering/StaticBatchCache.h"
#include "Rendering/Math.h"
#include "Runtime/Object/StaticMeshRenderer.h"
#include "Log/Log.h"
#include "Profiler/Profiler.h"
#include <algorithm>
#include <cmath>
#include <string>

void CascadedShadowMap::Initialize(RenderBackend* value)
{
    backend = value;
}

void CascadedShadowMap::Shutdown()
{
    if (backend)
    {
        backend->DeleteRenderTarget(target);
        backend->DeleteDepthTexture(atlas);
    }
    shadowCandidates.clear();
    casterBounds.clear();
    target = {};
    atlas = {};
    atlasWidth = atlasHeight = 0;
    ready = false;
    backend = nullptr;
}

//重置本帧阴影状态
void CascadedShadowMap::BeginFrame()
{
    ready = false;
}

bool CascadedShadowMap::CreateAtlas(int32 capacity)
{
    int32 width = settings.resolution * 2;
    int32 height = settings.resolution * ((capacity + 1) / 2);
    if (atlas.IsValid() && target.IsValid() && width == atlasWidth && height == atlasHeight) return true;
    backend->DeleteRenderTarget(target);
    backend->DeleteDepthTexture(atlas);
    target = {};
    atlas = {};
    atlasWidth = width;
    atlasHeight = height;
    GpuDepthTextureDesc texture;
    texture.width = width;
    texture.height = height;
    texture.floatingPoint = true;
    atlas = backend->CreateDepthTexture(texture);
    if (!atlas.IsValid()) return false;
    GpuRenderTargetDesc framebuffer;
    framebuffer.width = width;
    framebuffer.height = height;
    framebuffer.depthTexture = atlas;
    framebuffer.depthOnly = true;
    target = backend->CreateRenderTarget(framebuffer);
    if (!target.IsValid())
    {
        backend->DeleteDepthTexture(atlas);
        atlas = {};
        return false;
    }
    return true;
}

//记录一次阴影批次跳过，同一原因只报一次，避免每帧刷屏
void CascadedShadowMap::ReportShadowSkip(uint32 reason, const DrawBatch& batch, const char* detail)
{
    if ((reportedShadowSkips & reason) != 0) return;
    reportedShadowSkips |= reason;

    std::string message = "Shadow caster batch skipped: ";
    message += detail;
    message += ". mode=";
    message += std::to_string(static_cast<uint32>(batch.key.mode));
    message += " items=";
    message += std::to_string(batch.items.size());
    message += " indexStart=";
    message += std::to_string(batch.key.indexStart);
    message += " indexCount=";
    message += std::to_string(batch.key.indexCount);
    message += " program=";
    message += std::to_string(batch.key.programId);
    Log::Error(message.c_str());
}

void CascadedShadowMap::Render(const RenderScene& scene, std::span<const InstanceSubmission* const> batchedSubmissions,
    std::span<const InstanceSubmission* const> directSubmissions,
    const ParticleFrameSnapshot& particles, const RenderCamera& camera, const RenderDirectionalLight& light,
    Shader* depthShader, GpuResourceManager& resources, ParticleRenderer& particleRenderer,
    StaticBatchCache* staticBatches, DrawSubmissionBuilder& builder, GpuDrawStream& stream, RenderBatchStats& stats)
{
    ready = false;
    staticBatchCache = staticBatches;
    if (!backend || !depthShader)
    {
        return;
    }

    //读取手动分区并裁剪到相机范围
    float32 splits[MaximumShadowCascades]{};
    settings.count = ShadowCascadeBuilder::BuildSplits(light.shadowCascadeEnds, camera.nearPlane, camera.farPlane, splits);
    if (settings.count == 0)
    {
        return;
    }
    settings.resolution = light.shadowMapResolution;
    settings.blendRatio = light.shadowBlendRatio;
    settings.depthBias = light.shadowBias;
    settings.normalBias = light.shadowNormalBias;
    settings = ShadowCascadeBuilder::ValidateSettings(settings);
    const GpuShader* shader = resources.GetShader(depthShader);
    if (!shader || shader->passes.empty() || !CreateAtlas(light.shadowCascadeCapacity))
    {
        return;
    }

    //收集当前相机的共享阴影候选
    {
        PROFILE("Render/Shadows/CollectItems");
        builder.CollectShadowCandidates(scene, batchedSubmissions, camera, shadowCandidates);
    }

    //收集全场景同层不透明投射物的分区包围盒
    casterBounds.clear();
    casterBounds.reserve(scene.renderers.size());
    for (StaticMeshRenderer* renderer : scene.renderers)
    {
        if (!renderer || !renderer->IsRenderSceneEligible() || !renderer->castShadows ||
            !(renderer->renderState.drawLayer & camera.drawLayerMask) ||
            !renderer->renderState.mesh) continue;
        //筛选包含不透明子网格材质的投影对象
        bool hasOpaqueMaterial = false;
        for (usize subIndex = 0; subIndex < renderer->renderState.mesh->subMeshes.size() && subIndex < renderer->materials.size(); ++subIndex)
        {
            Material* material = renderer->materials[subIndex].Get();
            if (material && material->GetDrawQueue() == DrawQueue::Opaque)
            {
                hasOpaqueMaterial = true;
                break;
            }
        }
        if (!hasOpaqueMaterial) continue;
        casterBounds.push_back(renderer->renderState.worldBounds);
    }

    //将相机外的直接投影实例纳入光源深度范围
    auto castsForCamera = [&](const InstanceSubmission& submission)
    {
        return submission.drawQueue == DrawQueue::Opaque && submission.options.castShadows
            && !submission.gpuInstances.empty()
            && (submission.options.camera.IsNull() || submission.options.camera == camera.ens)
            && (submission.options.drawLayer & camera.drawLayerMask) != 0
            && submission.world->GetContentRevision() == submission.contentRevision;
    };
    for (const InstanceSubmission* submission : directSubmissions)
    {
        if (castsForCamera(*submission))
        {
            casterBounds.insert(casterBounds.end(), submission->casterBounds.begin(), submission->casterBounds.end());
        }
    }

    //绘制各级局部 atlas
    for (int32 index = 0; index < settings.count; ++index)
    {
        PROFILE("Render/Shadows/Cascade");
        float32 sliceNear = index == 0 ? camera.nearPlane : cascades[index-1].blendStart;
        float32 logicalNear = index == 0 ? camera.nearPlane : splits[index-1];
        cascades[index] = ShadowCascadeBuilder::BuildCascade(camera.worldMatrix, camera.projectionMatrix,
            light.direction, sliceNear, splits[index], settings, casterBounds);
        cascades[index].blendStart = splits[index] - (splits[index]-logicalNear) * settings.blendRatio;

        //每级独立裁剪共享候选并成批，不复用主相机的可见结果
        {
            PROFILE("Render/Shadows/BuildItems");
            builder.BuildShadowItems(shadowCandidates, particles, camera, cascades[index].lightFrustum, shadowItems);
        }
        {
            PROFILE("Render/Shadows/BuildBatches");
            builder.BuildShadowBatches(shadowItems, *shader, shadowBatches, stats);
        }

        PROFILE("Render/Shadows/DrawBatches");
        RenderPassDesc pass;
        pass.renderTarget = target;
        pass.x = (index % 2)*settings.resolution;
        pass.y = (index / 2)*settings.resolution;
        pass.width = pass.height = settings.resolution;
        pass.clearMode = ClearMode::DepthOnly;
        backend->BeginPass(pass);
        backend->GetPipelineState().depthTest = true;
        backend->GetPipelineState().depthCompare = DepthCompare::Less;
        backend->GetPipelineState().depthWrite = true;
        backend->GetPipelineState().blend = false;
        //深度 Pass 不使用加法混合，显式回到基线以免上一批留下加法方程
        backend->GetPipelineState().blendMode = BlendMode::Alpha;
        backend->GetPipelineState().cull = CullMode::None;
        backend->GetPipelineState().depthBias = false;
        backend->GetPipelineState().depthBiasSlope = 0.0f;
        backend->GetPipelineState().depthBiasConstant = 0.0f;

        //深度变体按批次模式切换，u_LightViewProjection 是逐 program 的 uniform，换 program 之后必须重设
        const GpuShaderPass& depthPass = shader->passes[0];
        auto bindDepthProgram = [&](const GpuShaderProgramID& program)
        {
            backend->BindShaderProgram(program);
            backend->GetParameters().SetMatrix4("u_LightViewProjection", cascades[index].worldToShadow);
        };

        //绑定深度变体并执行实例化阴影绘制
        auto drawInstances = [&](const DrawBatch& batch, Mesh* sourceMesh, std::span<const GpuMeshInstance> instances,
            const GpuMaterial* deformed = nullptr, std::span<const DrawParameterData> parameters = {})
        {
            if (instances.empty())
            {
                ReportShadowSkip(ShadowSkipInstances, batch, "no instance survived");
                return false;
            }

            const GpuMesh* mesh = resources.GetMesh(sourceMesh);
            if (!mesh || !mesh->instancedVertexInput.IsValid())
            {
                ++stats.invalidResources;
                ReportShadowSkip(ShadowSkipMesh, batch, "the instanced vertex input is invalid");
                return false;
            }
            if (!stream.UploadMeshInstances(instances))
            {
                ++stats.failedUploads;
                ReportShadowSkip(ShadowSkipUpload, batch, "the instance upload was rejected");
                return false;
            }

            //提交当前级联的实例数据
            if (deformed)
            {
                const GpuShaderProgramID program = deformed->shader->passes.front().shadowProgram;
                const GpuShaderBindings& bindings = deformed->shader->programBindings.at(program.id);
                backend->BindShaderProgram(program);
                backend->GetParameters().SetMatrix4("u_ViewProjection", cascades[index].worldToShadow);
                if (bindings.useCameraPosition)
                {
                    backend->GetParameters().SetVector3("u_CameraPosition", camera.position);
                }
                if (bindings.useTime)
                {
                    backend->GetParameters().SetFloat("u_Time", camera.elapsedTime);
                }
                deformed->BindProperties(*backend, bindings);
                usize bytes = 0;
                if (!backend->BindDrawParameters(parameters, bytes))
                {
                    ++stats.failedUploads;
                    return false;
                }
                stats.uploadedBytes += bytes;
            }
            else
            {
                bindDepthProgram(depthPass.instancedProgram);
            }
            stats.uploadedBytes += instances.size_bytes();
            stats.submittedInstances += instances.size();
            backend->BindVertexInput(mesh->instancedVertexInput);
            if (!backend->BindInstanceBuffer(stream.GetInstanceBuffer(), 0))
            {
                ++stats.failedUploads;
                ReportShadowSkip(ShadowSkipBind, batch, "the instance buffer bind was rejected");
                return false;
            }

            backend->DrawIndexedInstanced(batch.key.indexStart, batch.key.indexCount, static_cast<uint32>(instances.size()));
            ++stats.instancedDraws;
            ++stats.shadowDraws;
            return true;
        };

        for (const DrawBatch& batch : shadowBatches)
        {
            //持久静态批：直接绑定缓存组，按级联裁剪出的索引区间绘制
            if (batch.persistentGeometry)
            {
                const StaticBatchGroup* group = staticBatchCache ? staticBatchCache->GetGroup(batch.staticGroup) : nullptr;
                if (!group || !group->vertexInput.IsValid() || !depthPass.expandedProgram.IsValid())
                {
                    ReportShadowSkip(ShadowSkipStaticGroup, batch, "the persistent static group or expanded depth program is invalid");
                    continue;
                }

                bindDepthProgram(depthPass.expandedProgram);
                backend->BindVertexInput(group->vertexInput);
                backend->DrawIndexed(batch.key.indexStart, batch.key.indexCount);
                ++stats.dynamicBatchDraws;
                ++stats.shadowDraws;
                continue;
            }

            if (batch.key.mode == GeometryMode::Instanced && depthPass.instancedProgram.IsValid())
            {
                //打包通用阴影批次的实例
                stats.invalidTransforms += particleRenderer.BuildMeshInstances(batch, shadowItems, shadowInstances);
                drawInstances(batch, shadowItems[batch.items[0]].mesh, shadowInstances);
                continue;
            }

            if (batch.key.mode == GeometryMode::Expanded && depthPass.expandedProgram.IsValid())
            {
                //动态展开的粒子阴影：顶点已是世界空间，位置只乘光照矩阵
                particleRenderer.ExpandBatch(batch, shadowItems, expandedChunks, resources);
                if (expandedChunks.empty()) continue;

                bindDepthProgram(depthPass.expandedProgram);
                backend->BindVertexInput(stream.GetExpandedVertexInput());
                for (const ExpandedGeometryChunk& chunk : expandedChunks)
                {
                    if (chunk.vertices.empty() || chunk.indices.empty()) continue;
                    if (!stream.UploadExpanded(chunk.vertices, chunk.indices))
                    {
                        ++stats.failedUploads;
                        continue;
                    }

                    stats.uploadedBytes += static_cast<uint64>(chunk.vertices.size()) * sizeof(GpuExpandedVertex) +
                        static_cast<uint64>(chunk.indices.size()) * sizeof(uint32);
                    stats.expandedVertices += chunk.vertices.size();
                    stats.expandedIndices += chunk.indices.size();
                    backend->DrawIndexed(0, static_cast<uint32>(chunk.indices.size()));
                    ++stats.dynamicBatchDraws;
                    ++stats.shadowDraws;
                }
                continue;
            }

            //Uniform 与「展开变体被声明关闭的深度 Shader」都走逐对象绘制
            bindDepthProgram(depthPass.shaderProgram);
            for (uint32 itemIndex : batch.items)
            {
                const DrawItem& item = shadowItems[itemIndex];
                const GpuMesh* mesh = resources.GetMesh(item.mesh);
                if (!mesh)
                {
                    ++stats.invalidResources;
                    continue;
                }

                backend->GetParameters().SetMatrix4("u_Model", item.model);
                backend->BindVertexInput(mesh->vertexInput);
                backend->DrawIndexed(item.indexStart, item.indexCount);
                ++stats.ordinaryDraws;
                ++stats.shadowDraws;
            }
        }

        //追加直接提交的不透明投射物
        if (depthPass.instancedProgram.IsValid() && depthPass.instanceCapacity > 0)
        {
            for (const InstanceSubmission* direct : directSubmissions)
            {
                const InstanceSubmission& submission = *direct;
                if (!castsForCamera(submission)
                    || (submission.worldBounds.valid && !Orbeden::Math::Intersects(cascades[index].lightFrustum, submission.worldBounds)))
                {
                    continue;
                }

                Mesh* mesh = submission.mesh.Get();
                if (!mesh || !submission.material.Get() || submission.subMeshIndex >= mesh->subMeshes.size())
                {
                    continue;
                }

                const SubMesh& subMesh = mesh->subMeshes[submission.subMeshIndex];
                if (subMesh.indexCount == 0 || subMesh.indexStart > mesh->indices.size()
                    || subMesh.indexCount > mesh->indices.size() - subMesh.indexStart)
                {
                    continue;
                }

                //按级联同步裁剪实例与顶点形变参数
                PROFILE("Render/Shadows/DirectInstances");
                const GpuMaterial* material = resources.GetMaterial(submission.material.Get());
                if (!material || !material->shader || material->shader->passes.empty())
                {
                    ++stats.invalidResources;
                    continue;
                }
                const GpuShaderProgramID program = material->shader->passes.front().shadowProgram;
                const bool deformed = program.IsValid();
                const usize capacity = deformed ? backend->GetInstanceCapacity(program) : depthPass.instanceCapacity;
                if (capacity == 0)
                {
                    ++stats.invalidResources;
                    continue;
                }

                //压紧可见实例，保持参数索引从零开始
                shadowInstances.clear();
                shadowParameters.clear();
                const bool hasParameters = deformed && !submission.drawParameters.empty();
                for (usize i = 0; i < submission.gpuInstances.size(); ++i)
                {
                    if (!submission.casterBounds.empty() &&
                        !Orbeden::Math::Intersects(cascades[index].lightFrustum, submission.casterBounds[i]))
                    {
                        continue;
                    }
                    shadowInstances.push_back(submission.gpuInstances[i]);
                    if (hasParameters)
                    {
                        shadowParameters.push_back(submission.drawParameters[i]);
                    }
                }

                //按后端程序容量连续提交
                DrawBatch batch;
                batch.key.indexStart = subMesh.indexStart;
                batch.key.indexCount = subMesh.indexCount;
                const std::span<const GpuMeshInstance> instances(shadowInstances);
                const std::span<const DrawParameterData> parameters(shadowParameters);
                for (usize start = 0; start < instances.size();)
                {
                    const usize count = std::min(capacity, instances.size() - start);
                    if (!drawInstances(batch, mesh, instances.subspan(start, count), deformed ? material : nullptr,
                        hasParameters ? parameters.subspan(start, count) : parameters))
                    {
                        break;
                    }
                    start += count;
                }
            }
        }

        backend->EndPass();
    }
    backend->BindVertexInput({});
    backend->BindShaderProgram({});
    ready = true;
}

void CascadedShadowMap::BindUniforms(const RenderCamera& camera)
{
    backend->GetParameters().SetInt("u_ShadowCascadeCount", ready ? settings.count : 0);
    backend->GetParameters().SetMatrix4("u_ShadowView", camera.viewMatrix);
    backend->GetParameters().SetFloat("u_ShadowBias", settings.depthBias);
    backend->GetParameters().SetFloat("u_ShadowNormalBias", settings.normalBias);
    for (int32 index = 0; ready && index < settings.count; ++index)
    {
        std::string suffix = "[" + std::to_string(index) + "]";
        backend->GetParameters().SetMatrix4(("u_ShadowMatrices"+suffix).c_str(), cascades[index].worldToShadow);
        backend->GetParameters().SetColor(("u_ShadowRects"+suffix).c_str(),
            {0.5f,static_cast<float32>(settings.resolution)/atlasHeight,
            static_cast<float32>(index%2)*0.5f,static_cast<float32>((index/2)*settings.resolution)/atlasHeight});
        backend->GetParameters().SetColor(("u_ShadowParams"+suffix).c_str(),
            {cascades[index].splitDepth,cascades[index].blendStart,cascades[index].texelWorldSize,cascades[index].depthRange});
    }
}

void CascadedShadowMap::BindTexture(int32 slot)
{
    backend->GetParameters().SetInt("u_UseShadowMap", ready ? 1 : 0);
    if (slot < 0) return;
    backend->GetParameters().SetInt("u_ShadowMap", slot);
    backend->BindDepthTexture(static_cast<uint32>(slot), ready ? atlas : GpuDepthTextureID{});
}
