#include "Runtime/Object/InstanceDrawList.h"

#include "Log/Log.h"
#include "Rendering/RenderSystem.h"
#include "Rendering/Backend/RenderBackend.h"
#include "Runtime/Object/Shader.h"
#include "Runtime/Object/Texture2D.h"
#include "Runtime/World.h"

#include <algorithm>
#include <cmath>

OBJECT_TYPE_IMPLEMENT(InstanceDrawList, Object)

namespace
{
    //判断浮点数组是否全部有限
    bool IsFiniteVector3(const vector3& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }

    bool IsFiniteColor(const color& value)
    {
        return std::isfinite(value.r) && std::isfinite(value.g) && std::isfinite(value.b) && std::isfinite(value.a);
    }
}

//检查有限数值、旋转长度和缩放
bool MeshInstanceData::IsValid() const
{
    float32 rotationLengthSquared = rotation.x * rotation.x + rotation.y * rotation.y
        + rotation.z * rotation.z + rotation.w * rotation.w;
    return IsFiniteVector3(position) && IsFiniteVector3(scale) && IsFiniteColor(tint) && IsFiniteColor(uvRect)
        && std::isfinite(rotationLengthSquared) && rotationLengthSquared > 1.0e-8f
        && std::fabs(scale.x) > 1.0e-8f && std::fabs(scale.y) > 1.0e-8f && std::fabs(scale.z) > 1.0e-8f;
}

//配置绘制目标
bool InstanceDrawList::Configure(Mesh* targetMesh, uint32 targetSubMeshIndex, Material* targetMaterial, const InstanceDrawOptions& drawOptions)
{
    if (!targetMesh || !targetMaterial) return false;
    if (targetSubMeshIndex >= targetMesh->subMeshes.size()) return false;

    const SubMesh& subMesh = targetMesh->subMeshes[targetSubMeshIndex];
    usize start = static_cast<usize>(subMesh.indexStart);
    usize count = static_cast<usize>(subMesh.indexCount);
    if (count == 0 || start > targetMesh->indices.size() || count > targetMesh->indices.size() - start) return false;

    //显式实例提交不支持多 Pass
    Shader* shader = targetMaterial->shader.Get();
    if (!shader || shader->passes.size() != 1) return false;

    mesh.Set(targetMesh);
    material.Set(targetMaterial);
    subMeshIndex = targetSubMeshIndex;
    options = drawOptions;
    drawQueue = targetMaterial->GetDrawQueue();
    drawSubQueue = targetMaterial->drawSubQueue;
    indirect.reset();
    computeBindings = {};
    computeDispatches.clear();
    return true;
}

//替换全部实例数据
bool InstanceDrawList::SetInstances(const MeshInstanceData* data, int32 count)
{
    if (count < 0 || static_cast<uint32>(count) > MaximumSubmittedInstances) return false;
    if (count > 0 && !data) return false;

    if (count == 0)
    {
        Clear();
        return true;
    }

    const bool countChanged = instances.size() != static_cast<usize>(count);
    instances.assign(data, data + count);
    if (countChanged)
    {
        drawParameters.clear();
    }

    return true;
}

//替换实例列表的着色参数
bool InstanceDrawList::SetDrawParameters(const float32* data, int32 count)
{
    if (count == 0)
    {
        drawParameters.clear();
        return true;
    }
    if (!data || count < 0 || static_cast<usize>(count) != instances.size() * DrawParameterFloatCount)
    {
        return false;
    }

    drawParameters.assign(data, data + count);
    return true;
}

//读取当前实例数量
int32 InstanceDrawList::GetInstanceCount() const
{
    return static_cast<int32>(instances.size());
}

//把配置与实例复制到下一次 Render 的提交列表
bool InstanceDrawList::Submit()
{
    if (instances.empty()) return false;

    RenderSystem* renderSystem = RenderSystem::Current();
    if (!renderSystem) return false;

    //孤立对象没有所属世界，采用应用当前世界
    World* owner = GetWorld() ? GetWorld() : World::CurrentWorld();
    if (!owner || owner->IsPreparing()) return false;

    return renderSystem->SubmitInstances(*owner, options, mesh.Get(), subMeshIndex, material.Get(), instances,
        GetObjectId(), drawParameters, drawQueue, drawSubQueue, true);
}

//配置计算与绘制共用的存储区
bool InstanceDrawList::ConfigureIndirect(const std::string& source, uint32 headerWords, uint32 commandCount,
    uint32 outputWords, uint32 groupsX, uint32 groupsY, uint32 groupsZ)
{
    uint64 bytes = (static_cast<uint64>(headerWords) + outputWords) * 4;
    if (source.empty() || !mesh.Get() || !material.Get() || !commandCount || commandCount > headerWords / 5
        || bytes > UINT32_MAX || !groupsX || !groupsY || !groupsZ || std::max({ groupsX, groupsY, groupsZ }) > 65535)
    {
        return false;
    }
    computeBindings = {};
    computeDispatches.clear();
    indirect = std::make_shared<IndirectBatch>();
    indirect->source = source;
    indirect->headerWords = headerWords;
    indirect->commandCount = commandCount;
    indirect->groupsX = groupsX;
    indirect->groupsY = groupsY;
    indirect->groupsZ = groupsZ;
    indirect->bytes = static_cast<uint32>(bytes);
    return true;
}

//替换输入并保留已提交快照
bool InstanceDrawList::SetIndirectData(const float32* data, int32 count)
{
    if (!indirect || count < 0 || (count && !data))
    {
        return false;
    }
    uint64 bytes = indirect->bytes - indirect->data.size() * 4 + static_cast<uint64>(count) * 4;
    if (bytes > UINT32_MAX)
    {
        return false;
    }
    auto next = std::make_shared<IndirectBatch>();
    next->source = indirect->source;
    next->headerWords = indirect->headerWords;
    next->commandCount = indirect->commandCount;
    next->groupsX = indirect->groupsX;
    next->groupsY = indirect->groupsY;
    next->groupsZ = indirect->groupsZ;
    next->bytes = static_cast<uint32>(bytes);
    if (count)
    {
        next->data.assign(data, data + count);
    }
    indirect = std::move(next);
    return true;
}

//计算只采样纹理对象，渲染目标不作为此接口的输入
bool InstanceDrawList::SetComputeTexture(uint32 slot, Texture2D* texture)
{
    if (!indirect || slot >= ComputeTextureSlots || (texture && texture->IsRenderTarget())) return false;
    computeBindings.textures[slot].Set(texture);
    if (texture) computeBindings.textureMask |= 1u << slot;
    else computeBindings.textureMask &= ~(1u << slot);
    return true;
}

//冻结本段纹理，后续换绑不影响已记录范围
bool InstanceDrawList::AddComputeDispatch(uint32 firstGroup, uint32 groupCount)
{
    if (!indirect || !groupCount || groupCount > 65535u || firstGroup > UINT32_MAX - (groupCount - 1u)) return false;
    computeBindings.firstGroup = firstGroup;
    computeBindings.groupsX = groupCount;
    computeDispatches.push_back(computeBindings);
    return true;
}

//提交帧头和常驻数据引用
bool InstanceDrawList::SubmitIndirect(const float32* data, int32 count)
{
    RenderSystem* renderer = RenderSystem::Current();
    World* owner = GetWorld() ? GetWorld() : World::CurrentWorld();
    if (!renderer || !owner || !indirect || !data || count < 0 || static_cast<uint32>(count) != indirect->headerWords)
    {
        return false;
    }
    //单次调度沿用配置的三维组数
    std::span<const ComputeDispatch> ranges = computeDispatches;
    if (ranges.empty() && computeBindings.textureMask)
    {
        computeBindings.groupsX = indirect->groupsX;
        computeBindings.groupsY = indirect->groupsY;
        computeBindings.groupsZ = indirect->groupsZ;
        ranges = { &computeBindings, 1 };
    }
    if (!renderer->SubmitInstances(*owner, options, mesh.Get(), subMeshIndex, material.Get(), {}, GetObjectId(),
        { data, static_cast<usize>(count) }, drawQueue, drawSubQueue, false, indirect, ranges))
    {
        return false;
    }
    computeBindings = {};
    computeDispatches.clear();
    return true;
}

//清空对象内实例
void InstanceDrawList::Clear()
{
    indirect.reset();
    computeBindings = {};
    computeDispatches.clear();
    instances.clear();
    drawParameters.clear();
}
