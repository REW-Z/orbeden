#include "Rendering/CascadedShadowMap.h"
#include "Rendering/ParticleRenderer.h"
#include "Rendering/StaticBatchCache.h"
#include "Rendering/Math.h"
#include "Runtime/Object/StaticMeshRenderer.h"
#include "Log/Log.h"
#include "Profiler/Profiler.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <numeric>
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
        backend->DeleteVertexBuffer(directInstanceBuffer);
        backend->DeleteVertexBuffer(directParameterBuffer);
    }
    directInstanceBuffer = {};
    directParameterBuffer = {};
    directCasters.clear();
    directInstances.clear();
    directParameters.clear();
    for (auto& draws : directDraws)
    {
        draws.clear();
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

//每四个包围盒一起测试各级视锥，按实例的完整可见掩码分组
uint64 CascadedShadowMap::GroupDirectInstances(const InstanceSubmission& submission)
{
    static_assert(MaximumShadowCascades <= 6);
    uint32 active = 0;
    for (int32 i = 0; i < settings.count; ++i)
    {
        if (!submission.worldBounds.valid || Orbeden::Math::Intersects(cascades[i].lightFrustum, submission.worldBounds))
        {
            active |= 1u << i;
        }
    }
    if (!active) return 0;

    //同一组保留原始实例顺序，仅清空本批实际用到的组
    uint64 groups = 0;
    auto append = [&](uint32 mask, uint32 instance)
    {
        if (!mask) return;
        const uint64 bit = uint64{1} << mask;
        if (!(groups & bit))
        {
            visibleGroups[mask].clear();
            groups |= bit;
        }
        visibleGroups[mask].push_back(instance);
    };

    const uint32 count = static_cast<uint32>(submission.gpuInstances.size());
    if (submission.casterBounds.empty())
    {
        for (uint32 i = 0; i < count; ++i)
        {
            append(active, i);
        }
        return groups;
    }

    //逐组复用四个实例的包围盒，尾部按单实例判断
    const bounds3* bounds = submission.casterBounds.data();
    uint32 start = 0;
    for (; start + 4 <= count; start += 4)
    {
        const bounds3* batch[4] = { bounds + start, bounds + start + 1, bounds + start + 2, bounds + start + 3 };
        uint32 masks[4]{};
        for (uint32 levels = active; levels; levels &= levels - 1)
        {
            const int level = std::countr_zero(levels);
            uint32 visible = Orbeden::Math::IntersectsFour(cascades[level].lightFrustum, batch);
            while (visible)
            {
                masks[std::countr_zero(visible)] |= 1u << level;
                visible &= visible - 1;
            }
        }
        for (uint32 j = 0; j < 4; ++j)
        {
            append(masks[j], start + j);
        }
    }
    for (; start < count; ++start)
    {
        uint32 mask = 0;
        for (uint32 levels = active; levels; levels &= levels - 1)
        {
            const int level = std::countr_zero(levels);
            if (Orbeden::Math::Intersects(cascades[level].lightFrustum, bounds[start]))
            {
                mask |= 1u << level;
            }
        }
        append(mask, start);
    }
    return groups;
}

//压紧相机内可见的直接投影实例并生成每级绘制区间
void CascadedShadowMap::PrepareDirectInstances(const GpuShaderPass& depthPass, GpuResourceManager& resources,
    RenderBatchStats& stats)
{
    for (auto& draws : directDraws)
    {
        draws.clear();
    }
    directInstances.clear();
    directParameters.clear();
    if (!depthPass.instancedProgram.IsValid() || !depthPass.instanceCapacity) return;

    usize requiredParameters = 0;
    for (const InstanceSubmission* source : directCasters)
    {
        const InstanceSubmission& submission = *source;
        uint64 groups = GroupDirectInstances(submission);
        if (!groups) continue;

        //每个提交只查询一次网格、材质和参数布局
        Mesh* mesh = submission.mesh.Get();
        if (!mesh || !submission.material.Get() || submission.subMeshIndex >= mesh->subMeshes.size()) continue;
        const SubMesh& subMesh = mesh->subMeshes[submission.subMeshIndex];
        if (!subMesh.indexCount || subMesh.indexStart > mesh->indices.size()
            || subMesh.indexCount > mesh->indices.size() - subMesh.indexStart) continue;
        const GpuMaterial* material = resources.GetMaterial(submission.material.Get());
        const GpuMesh* gpuMesh = resources.GetMesh(mesh);
        if (!material || !material->shader || material->shader->passes.empty() || !gpuMesh || !gpuMesh->instancedVertexInput.IsValid())
        {
            ++stats.invalidResources;
            continue;
        }
        const GpuShaderProgramID program = material->shader->passes.front().shadowProgram;
        const usize capacity = program.IsValid() ? backend->GetInstanceCapacity(program) : depthPass.instanceCapacity;
        const auto layout = program.IsValid() ? backend->GetDrawParameterLayout(program) : DrawParameterLayout{};
        if (!capacity || (layout.alignment && submission.drawParameters.size() != submission.gpuInstances.size()))
        {
            ++stats.invalidResources;
            continue;
        }
        const usize alignment = layout.alignment / std::gcd(layout.alignment, sizeof(DrawParameterData));
        const usize firstInstance = directInstances.size();

        //从高位掩码开始排列，嵌套的级联可见集合形成连续前缀
        while (groups)
        {
            const uint32 mask = static_cast<uint32>(std::bit_width(groups) - 1);
            groups ^= uint64{1} << mask;
            const auto& group = visibleGroups[mask];
            for (usize begin = 0; begin < group.size();)
            {
                const usize count = std::min(capacity, group.size() - begin);
                usize parameter = directParameters.size();
                uint32 merge = 0;
                for (uint32 levels = mask; levels; levels &= levels - 1)
                {
                    const int level = std::countr_zero(levels);
                    const auto& draws = directDraws[level];
                    if (draws.empty()) continue;
                    const DirectDraw& last = draws.back();
                    if (last.firstInstance >= firstInstance && last.firstInstance + last.count == directInstances.size()
                        && (!alignment || last.firstParameter + last.count == parameter) && last.count + count <= capacity)
                    {
                        merge |= 1u << level;
                    }
                }

                //仅新绘制的首条参数需要对齐，避免把可合并区间拆开
                if (alignment && merge != mask)
                {
                    if (parameter % alignment)
                    {
                        parameter += alignment - parameter % alignment;
                        directParameters.resize(parameter);
                        merge = 0;
                    }
                    requiredParameters = std::max(requiredParameters, parameter + layout.blockSize / sizeof(DrawParameterData));
                }
                for (uint32 levels = mask; levels; levels &= levels - 1)
                {
                    const int level = std::countr_zero(levels);
                    auto& draws = directDraws[level];
                    if (merge & (1u << level))
                    {
                        draws.back().count += count;
                        continue;
                    }
                    draws.push_back({ program.IsValid() ? material : nullptr, gpuMesh->instancedVertexInput,
                        subMesh.indexStart, subMesh.indexCount, directInstances.size(), alignment ? parameter : SIZE_MAX, count });
                }

                //每个可见实例只按原索引复制一次变换和形变参数
                for (usize i = begin; i < begin + count; ++i)
                {
                    const uint32 instance = group[i];
                    directInstances.push_back(submission.gpuInstances[instance]);
                    if (alignment)
                    {
                        directParameters.push_back(submission.drawParameters[instance]);
                    }
                }
                begin += count;
            }
        }
    }

    //保留固定 UBO 尾部空间，上传各级共享的两段帧内数据
    if (directInstances.empty()) return;
    PROFILE("Render/Shadows/UploadDirectInstances");
    if (requiredParameters > directParameters.size())
    {
        directParameters.resize(requiredParameters);
    }
    auto upload = [&](GpuVertexBufferID& buffer, const auto& data)
    {
        if (data.empty()) return true;
        const usize bytes = data.size() * sizeof(data[0]);
        if (!buffer.IsValid())
        {
            buffer = backend->CreateVertexBuffer({ nullptr, bytes, GpuBufferUsage::Stream });
        }
        if (!buffer.IsValid() || !backend->UploadTransientBuffer(buffer, data.data(), bytes)) return false;
        stats.uploadedBytes += bytes;
        return true;
    };
    if (!upload(directInstanceBuffer, directInstances) || !upload(directParameterBuffer, directParameters))
    {
        ++stats.failedUploads;
        for (auto& draws : directDraws)
        {
            draws.clear();
        }
    }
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
    directCasters.clear();
    for (const InstanceSubmission* submission : directSubmissions)
    {
        if (castsForCamera(*submission))
        {
            directCasters.push_back(submission);
            casterBounds.insert(casterBounds.end(), submission->casterBounds.begin(), submission->casterBounds.end());
        }
    }

    //建立光源视锥并准备相机内共享的投影实例
    {
        PROFILE("Render/Shadows/BuildCascades");
        ShadowCascadeBuilder::BuildCascades(camera.worldMatrix, camera.projectionMatrix, light.direction,
            camera.nearPlane, splits, settings, casterBounds, cascades);
    }
    const GpuShaderPass& depthPass = shader->passes[0];
    {
        PROFILE("Render/Shadows/PrepareDirectInstances");
        PrepareDirectInstances(depthPass, resources, stats);
    }

    //绘制各级局部 atlas
    for (int32 index = 0; index < settings.count; ++index)
    {
        PROFILE("Render/Shadows/Cascade");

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
        auto bindDepthProgram = [&](const GpuShaderProgramID& program)
        {
            backend->BindShaderProgram(program);
            backend->GetParameters().SetMatrix4("u_LightViewProjection", cascades[index].worldToShadow);
        };

        //绑定深度变体并执行实例化阴影绘制
        auto drawInstances = [&](const DrawBatch& batch, Mesh* sourceMesh, std::span<const GpuMeshInstance> instances)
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

            bindDepthProgram(depthPass.instancedProgram);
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

        //逐级切换投影矩阵和共享缓冲区间
        if (!directDraws[index].empty())
        {
            PROFILE("Render/Shadows/DirectInstances");
            for (const DirectDraw& draw : directDraws[index])
            {
                if (draw.deformed)
                {
                    const GpuShaderProgramID program = draw.deformed->shader->passes.front().shadowProgram;
                    const GpuShaderBindings& bindings = draw.deformed->shader->programBindings.at(program.id);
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
                    draw.deformed->BindProperties(*backend, bindings);
                    if (draw.firstParameter != SIZE_MAX && !backend->BindDrawParameterRange(directParameterBuffer,
                        draw.firstParameter * sizeof(DrawParameterData), draw.count))
                    {
                        ++stats.failedUploads;
                        continue;
                    }
                }
                else
                {
                    bindDepthProgram(depthPass.instancedProgram);
                }

                backend->BindVertexInput(draw.input);
                if (!backend->BindInstanceBuffer(directInstanceBuffer, draw.firstInstance * sizeof(GpuMeshInstance)))
                {
                    ++stats.failedUploads;
                    continue;
                }
                backend->DrawIndexedInstanced(draw.indexStart, draw.indexCount, static_cast<uint32>(draw.count));
                stats.submittedInstances += draw.count;
                ++stats.instancedDraws;
                ++stats.shadowDraws;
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
