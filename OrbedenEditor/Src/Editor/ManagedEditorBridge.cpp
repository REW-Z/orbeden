#include "Editor/ManagedEditorBridge.h"

#include "Editor/EditorScene.h"
#include "Editor/EditorSystem.h"
#include "Editor/NewProjectTemplate.h"
#include "Editor/ProjectLayout.h"
#include <sstream>
#include "Editor/EditorGUI.h"
#include "Editor/PanelManager.h"
#include "Editor/Panels/ManagedPanelAdapter.h"
#include "FileSystem/PathDefines.h"
#include "FileSystem/FileSystem.h"
#include <exception>
#include "Runtime/Native/InteropText.h"
#include "Platform/ExecutablePath.h"
#include "Log/Log.h"
#include "Profiler/Profiler.h"
#include "Rendering/RenderSystem.h"
#include "Runtime/Reflection.h"
#include "Runtime/RenderSettings.h"
#include "Runtime/CookedAssetSerializer.h"
#include "Runtime/CookedAssetSerializer.h"
#include "Scripting/ScriptInterop.h"
#include <cstring>
#include <unordered_map>
#include <string_view>
#include "Runtime/Object/Ens.h"
#include "Runtime/WorldSerializer.h"
#include "Runtime/AssetPipeline.h"
#include "Runtime/Object/Material.h"
#include "Runtime/Object/Transform.h"
#include "Runtime/Particles/ParticleSimulationSystem.h"
#include "ResourceManager/ResourceManager.h"
#include "Runtime/Object/Script.h"
#include "Runtime/Object/Texture2D.h"
#include "Runtime/Native/NativeCall.h"
#include "Runtime/Native/NativeApiAbi.h"
#include "Runtime/Native/OrbedenEngineNativeApi.h"
#include "Runtime/Native/OrbedenNativeApi.h"

#include <coreclr_delegates.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <utility>

namespace
{
    ManagedEditorBridge* prefabBridge = nullptr;
    using ManagedInitializeEditorFn = uint8(CORECLR_DELEGATE_CALLTYPE*)(void*);
    using ManagedGetInitializationErrorFn = void*(CORECLR_DELEGATE_CALLTYPE*)(int32*);
    using ManagedDrawPanelFn = void(CORECLR_DELEGATE_CALLTYPE*)(
        int32, uint32, uint32, const EnsId*, int32, const uint8*, int32, const uint8*, int32);
    using ManagedSetPanelVisibleFn = void(CORECLR_DELEGATE_CALLTYPE*)(int32, uint8);
    using ManagedDrawEditorFn = void(CORECLR_DELEGATE_CALLTYPE*)();
    using ManagedDrawSceneGizmosFn = void(CORECLR_DELEGATE_CALLTYPE*)(uint8);
    using ManagedPickSceneFn = uint8(CORECLR_DELEGATE_CALLTYPE*)(EditorGizmoVector3, EditorGizmoVector3, float32, EditorScenePickHit*);
    using ManagedLoadGameAssemblyFn = void(CORECLR_DELEGATE_CALLTYPE*)(const uint8*, int32);
    using ManagedUnloadGameAssemblyFn = void(CORECLR_DELEGATE_CALLTYPE*)();
    using ManagedCommandFn = uint8(CORECLR_DELEGATE_CALLTYPE*)();
    using ManagedReadAssetImportSettingsFn = int32(CORECLR_DELEGATE_CALLTYPE*)(uint8*, int32);
    using ManagedRequestScriptBuildFn = void(CORECLR_DELEGATE_CALLTYPE*)(const uint8*, int32, uint8, uint8);
    using ManagedPublishGameAotFn = uint8(CORECLR_DELEGATE_CALLTYPE*)(
        const uint8*, int32,
        const uint8*, int32,
        const uint8*, int32,
        const uint8*, int32,
        const uint8*, int32,
        uint8*, int32);

    constexpr const char* EditorTypeName = "OrbedenEditor.EditorRuntime, Orbeden.Editor";
    constexpr const char* EditorInitializeMethod = "Initialize";
    constexpr const char* EditorGetInitializationErrorMethod = "GetInitializationError";
    constexpr const char* EditorDrawPanelMethod = "DrawPanel";
    constexpr const char* EditorSetPanelVisibleMethod = "SetPanelVisible";
    constexpr const char* EditorInitializeScriptRuntimeMethod = "InitializeScriptRuntime";
    constexpr const char* EditorShutdownScriptRuntimeMethod = "ShutdownScriptRuntime";
    constexpr const char* EditorLoadScriptAssemblyMethod = "LoadScriptAssembly";
    constexpr const char* EditorUpdateScriptRuntimeMethod = "UpdateScriptRuntime";
    constexpr const char* EditorAdvanceCoScriptRuntimeMethod = "AdvanceCoScriptRuntime";
    constexpr const char* EditorFixedUpdateScriptRuntimeMethod = "FixedUpdateScriptRuntime";
    constexpr const char* EditorLateUpdateScriptRuntimeMethod = "LateUpdateScriptRuntime";
    constexpr const char* EditorEnsWorldActiveChangedScriptRuntimeMethod = "EnsWorldActiveChangedScriptRuntime";
    constexpr const char* EditorEnsDestroyedScriptRuntimeMethod = "EnsDestroyedScriptRuntime";
    constexpr const char* EditorDrawGuiScriptRuntimeMethod = "DrawGuiScriptRuntime";
    constexpr const char* EditorProcessInputScriptRuntimeMethod = "ProcessInputScriptRuntime";
    constexpr const char* EditorPrepareRenderScriptRuntimeMethod = "PrepareRenderScriptRuntime";
    constexpr const char* EditorLoadGameAssemblyMethod = "LoadGameAssembly";
    constexpr const char* EditorAttachGameAssemblyMethod = "AttachGameAssembly";
    constexpr const char* EditorUnloadGameAssemblyMethod = "UnloadGameAssembly";
    constexpr const char* EditorDrawSceneGizmosMethod = "DrawSceneGizmos";
    constexpr const char* EditorPickSceneMethod = "PickScene";
    constexpr const char* EditorDrawStatusBarMethod = "DrawStatusBar";
    constexpr const char* EditorPublishGameAotMethod = "PublishGameAot";
    constexpr const char* EditorSaveProjectStateMethod = "SaveProjectState";
    constexpr const char* EditorUndoMethod = "Undo";
    constexpr const char* EditorRedoMethod = "Redo";
    constexpr const char* EditorRequestRenameSelectedMethod = "RequestRenameSelected";
    constexpr const char* EditorRequestDeleteSelectedMethod = "RequestDeleteSelected";
    constexpr const char* EditorRequestReimportSelectedMethod = "RequestReimportSelected";
    constexpr const char* EditorRequestReimportAllMethod = "RequestReimportAll";
    constexpr const char* EditorReadAssetImportSettingsMethod = "ReadAssetImportSettings";
    constexpr const char* EditorRequestCopySelectedMethod = "RequestCopySelected";
    constexpr const char* EditorRequestPasteSelectedMethod = "RequestPasteSelected";
    constexpr const char* EditorRequestToggleActiveSelectedMethod = "RequestToggleActiveSelected";
    constexpr const char* EditorRequestScriptBuildMethod = "RequestScriptBuild";
    constexpr const char* EditorDrawProgressOverlayMethod = "DrawProgressOverlay";

    //托管 Panel 注册期间使用的原生上下文。
    struct ManagedPanelRegistrationContext
    {
    public:
        EditorSystem* editor = nullptr;
        PanelManager* panelManager = nullptr;
    };

    #pragma pack(push, 8)

    //传给 Editor C# 的 Panel 注册函数表。
    struct EditorPanelNativeApi
    {
    public:
        void* context = nullptr;
        void* unregisterPanel = nullptr;
        void* registerPanel = nullptr;
    };

    //传给 Editor C# 的资源函数表。
    struct EditorAssetNativeApi
    {
    public:
        void* context = nullptr;
        void* canModifyAssets = nullptr;
        void* remapLiveReferences = nullptr;
        void* openWorld = nullptr;
        void* getWorldKey = nullptr;
        void* saveWorld = nullptr;
        void* setStartupWorld = nullptr;
        void* createWorld = nullptr;
        void* remapWorldKeys = nullptr;
        void* getProjectError = nullptr;
        void* savePrefab = nullptr;
        void* instantiatePrefab = nullptr;
        void* captureEns = nullptr;
        void* destroyEnsTree = nullptr;
        void* createEns = nullptr;
        void* reimportAsset = nullptr;
        void* reimportAllAssets = nullptr;
        void* loadCachedAsset = nullptr;
        void* saveMaterial = nullptr;
        void* remapObjectIdentities = nullptr;
        void* changeWorldSnapshot = nullptr;
    };

    //传给 Editor C# 的原生组件检查函数表。
    struct EditorComponentNativeApi
    {
    public:
        void* context = nullptr;
        void* getComponentCount = nullptr;
        void* getComponentObjectId = nullptr;
        void* getComponentTypeName = nullptr;
        void* getComponentDomain = nullptr;
        void* readComponentSnapshot = nullptr;
        void* setComponentProperty = nullptr;
        void* getRegistryGeneration = nullptr;
        void* setManagedField = nullptr;
        void* getAddableTypeCount = nullptr;
        void* getAddableTypeName = nullptr;
        void* addComponent = nullptr;
        void* removeComponent = nullptr;
        void* captureComponent = nullptr;
        void* restoreComponent = nullptr;
        void* findComponent = nullptr;
        void* getHostBinding = nullptr;
        void* getWorldEns = nullptr;
        void* selectEns = nullptr;
        void* matchComponentType = nullptr;
        void* getReferenceObjects = nullptr;
        void* getReferenceLabel = nullptr;
        void* moveEns = nullptr;
        void* focusEns = nullptr;
        //把组件移到新的挂载位置；顺序决定修改器与输入处理器的执行次序。
        void* moveComponent = nullptr;
    };

    //传给 Editor C# 的应用函数表。
    //编辑态粒子预览的快照，固定 32 字节
    struct ParticlePreviewInfoAbi
    {
    public:
        uint32 state = 0;
        uint32 aliveCount = 0;
        uint32 trailCount = 0;
        float32 time = 0.0f;
        uint64 emittedCount = 0;
        uint64 rejectedCount = 0;
    };

    static_assert(sizeof(ParticlePreviewInfoAbi) == 32);

    struct EditorApplicationNativeApi
    {
    public:
        void* context = nullptr;
        void* requestRepaint = nullptr;
        void* isPlaying = nullptr;
        void* getProjectText = nullptr;
        void* requestEditorAction = nullptr;
        void* getSelectedPlayerTarget = nullptr;
        void* setSelectedPlayerTarget = nullptr;
        void* mirrorTemplate = nullptr;
        void* isWorldDirty = nullptr;
        void* setWorldDirty = nullptr;
        void* requestProjectAction = nullptr;
        void* getWorldRenderSettings = nullptr;
        void* setWorldRenderSettings = nullptr;
        void* controlParticlePreview = nullptr;
        void* getParticlePreviewInfo = nullptr;
        void* scriptBuildCompleted = nullptr;
    };

    //传给 Editor C# 的日志函数表。
    struct EditorLogNativeApi
    {
    public:
        void* getRange = nullptr;
        void* copyEntry = nullptr;
        void* getCounts = nullptr;
        void* append = nullptr;
        void* clear = nullptr;
    };

    //传给 Editor C# 的性能剖析函数表。
    struct EditorProfilerNativeApi
    {
    public:
        void* setCapturing = nullptr;
        void* isCapturing = nullptr;
        void* clearFrames = nullptr;
        void* getFrameRange = nullptr;
        void* copyFrameSummaries = nullptr;
        void* copyFrameEvents = nullptr;
        void* getNameCount = nullptr;
        void* copyName = nullptr;
    };

    //传给 Editor C# 的条件重导函数表。
    struct EditorAssetReimportNativeApi
    {
    public:
        void* context = nullptr;
        void* getLoadedSources = nullptr;
    };

    //传给 Editor C# 的键盘状态函数表：托管手柄要在拖动中响应 Escape 这类按键。
    struct EditorInputNativeApi
    {
    public:
        void* isKeyDown = nullptr;
        void* isKeyPressed = nullptr;
    };

    //传给 Editor C# 的原生函数表。
    struct EditorManagedApi
    {
    public:
        void* engineApi = nullptr;
        EditorGuiNativeApi gui;
        EditorApplicationNativeApi application;
        EditorGizmoApi gizmo;
        EditorPanelNativeApi panels;
        EditorAssetNativeApi assets;
        EditorComponentNativeApi components;
        EditorLogNativeApi log;
        EditorProfilerNativeApi profiler;
        EditorAssetReimportNativeApi reimport;
        EditorInputNativeApi input;
        void* exportProfilerFrameText = nullptr;
        void* getMeshDynamicBatching = nullptr;
        void* setMeshDynamicBatching = nullptr;
        void* copyProfilerGpuEvents = nullptr;
        void* getWorldEnsState = nullptr;
        void* readEnsHeader = nullptr;
        void* restoreEnsReferences = nullptr;
    };

    #pragma pack(pop)

    ORBEDEN_ASSERT_NATIVE_API_TABLE(EditorPanelNativeApi, 3);
    ORBEDEN_ASSERT_NATIVE_API_TABLE(EditorAssetNativeApi, 21);
    ORBEDEN_ASSERT_NATIVE_API_TABLE(EditorApplicationNativeApi, 16);
    ORBEDEN_ASSERT_NATIVE_API_TABLE(EditorComponentNativeApi, 25);
    ORBEDEN_ASSERT_NATIVE_API_TABLE(EditorLogNativeApi, 5);
    ORBEDEN_ASSERT_NATIVE_API_TABLE(EditorProfilerNativeApi, 8);
    ORBEDEN_ASSERT_NATIVE_API_TABLE(EditorAssetReimportNativeApi, 2);
    //gui 表扩容后，排在它后面的每张表偏移都跟着后移
    //application 表扩容后，排在它后面的每张表偏移也都跟着后移
    //新表一律追加在表尾，既有表的偏移才不会跟着动
    ORBEDEN_ASSERT_NATIVE_API_TABLE(EditorInputNativeApi, 2);
    ORBEDEN_ASSERT_NATIVE_API_TABLE(EditorManagedApi, 199);
    static_assert(sizeof(ProfileFrameSummary) == 104);
    static_assert(offsetof(ProfileFrameSummary, drawCallCount) == 100);
    static_assert(sizeof(ProfileGpuEvent) == 24);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, engineApi, 0);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, application, 101);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, gizmo, 117);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, panels, 126);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, assets, 129);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, components, 150);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, log, 175);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, profiler, 180);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, reimport, 188);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, input, 190);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, exportProfilerFrameText, 192);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, getMeshDynamicBatching, 193);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, setMeshDynamicBatching, 194);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, copyProfilerGpuEvents, 195);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, getWorldEnsState, 196);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, readEnsHeader, 197);
    ORBEDEN_ASSERT_NATIVE_API_SLOT(EditorManagedApi, restoreEnsReferences, 198);

    //复制 C# 传入的 UTF-8 文本
    std::string ReadUtf8(const uint8* text, int32 length)
    {
        if (!text || length <= 0) return std::string();
        return std::string(reinterpret_cast<const char*>(text), static_cast<usize>(length));
    }

    //复制 UTF-8 文本到托管缓冲区
    int32 CopyUtf8(const std::string& text, uint8* buffer, int32 bufferSize)
    {
        int32 required = static_cast<int32>(text.size());
        if (buffer && bufferSize > 0 && required > 0)
        {
            int32 copyLength = std::min(required, bufferSize);
            std::memcpy(buffer, text.data(), static_cast<usize>(copyLength));
        }

        return required;
    }

    //判断资源 Key 是否命中本次路径映射。
    bool TryMapResourceKey(const std::string& value,
        const std::string& oldKey,
        const std::string& newKey,
        bool prefix,
        std::string& mapped)
    {
        usize separator = value.find("//");
        std::string source = separator == std::string::npos ? value : value.substr(0, separator);
        std::string subId = separator == std::string::npos ? std::string() : value.substr(separator);
        bool matches = source == oldKey;
        if (!matches && prefix && source.size() > oldKey.size())
        {
            matches = source.compare(0, oldKey.size(), oldKey) == 0 && source[oldKey.size()] == '/';
        }
        if (!matches) return false;

        if (newKey.empty())
        {
            mapped.clear();
            return true;
        }

        mapped = newKey + source.substr(oldKey.size()) + subId;
        return mapped != value;
    }

    //重写 '|' 连接的引用列表文本，空槽与分隔符原样保留
    bool TryMapResourceKeyList(const std::string& value, const std::string& oldKey, const std::string& newKey,
        bool prefix, std::string& mapped)
    {
        std::string result;
        usize start = 0;
        bool changed = false;
        while (true)
        {
            usize separator = value.find(Reflection::ReferenceListSeparator, start);
            usize length = separator == std::string::npos ? std::string::npos : separator - start;
            std::string entry = value.substr(start, length);
            std::string entryMapped;
            if (TryMapResourceKey(entry, oldKey, newKey, prefix, entryMapped))
            {
                entry = entryMapped;
                changed = true;
            }
            result += entry;
            if (separator == std::string::npos) break;
            result += Reflection::ReferenceListSeparator;
            start = separator + 1;
        }
        mapped = result;
        return changed;
    }

    //重写托管字段的 UTF-8 长度前缀数组文本，逐元素映射资源 Key。
    //托管集合使用长度前缀编码，与原生引用列表的 '|' 分隔文本不是同一种格式，不能共用上面的入口。
    bool TryMapManagedReferenceArray(const std::string& value, const std::string& oldKey,
        const std::string& newKey, bool prefix, std::string& mapped)
    {
        List<std::string> elements;
        if (!Reflection::ParseArrayValues(value, elements)) return false;

        bool changed = false;
        for (std::string& element : elements)
        {
            if (element.starts_with("world://")) continue;
            std::string entryMapped;
            if (!TryMapResourceKey(element, oldKey, newKey, prefix, entryMapped)) continue;
            element = entryMapped;
            changed = true;
        }
        if (changed) mapped = Reflection::FormatArrayValues(elements);
        return changed;
    }

    //绘制游戏视图
    void ORBEDEN_NATIVE_CALL EditorGuiDrawGameView(void* context)
    {
        static_cast<EditorSystem*>(context)->DrawGameView();
    }

    //判断是否允许托管层修改资源。
    uint8 ORBEDEN_NATIVE_CALL CanModifyManagedAssets(void* context)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        return editor && editor->HasProject() && !editor->IsPlaying() ? 1 : 0;
    }

    //打开项目内的另一个场景。
    uint8 ORBEDEN_NATIVE_CALL OpenManagedWorld(void* context, const uint8* keyText, int32 keyLength)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        return editor && editor->OpenWorld(ReadUtf8(keyText, keyLength)) ? 1 : 0;
    }

    //读取编辑 World 或启动 World 的资源 Key
    int32 ORBEDEN_NATIVE_CALL GetManagedWorldKey(void* context, uint8 startup, uint8* buffer, int32 capacity)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor) return 0;
        const std::string& key = startup ? editor->GetProject().GetStartupWorldKey() : editor->GetProject().GetCurrentWorldKey();
        if (buffer && capacity >= static_cast<int32>(key.size())) std::memcpy(buffer, key.data(), key.size());
        return static_cast<int32>(key.size());
    }

    //保存当前编辑 World
    uint8 ORBEDEN_NATIVE_CALL SaveManagedWorld(void* context)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        return editor && !editor->IsPlaying() && editor->SaveCurrentWorld() ? 1 : 0;
    }

    //设置启动 World
    uint8 ORBEDEN_NATIVE_CALL SetManagedStartupWorld(void* context, const uint8* key, int32 length)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        return editor && !editor->IsPlaying() && editor->GetProject().SetStartupWorld(ReadUtf8(key, length)) ? 1 : 0;
    }

    //创建空 World 文件
    uint8 ORBEDEN_NATIVE_CALL CreateManagedWorld(void* context, const uint8* key, int32 length)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        return editor && !editor->IsPlaying() && editor->GetProject().CreateWorld(ReadUtf8(key, length)) ? 1 : 0;
    }

    //同步资产移动后的 World 配置
    uint8 ORBEDEN_NATIVE_CALL RemapManagedWorldKeys(void* context, const uint8* oldKey, int32 oldLength,
        const uint8* newKey, int32 newLength, uint8 prefix)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        return editor && !editor->IsPlaying()
            && editor->GetProject().RemapWorldKeys(ReadUtf8(oldKey, oldLength), ReadUtf8(newKey, newLength), prefix != 0) ? 1 : 0;
    }

    //重映射文档中的对象身份和引用
    int32 ORBEDEN_NATIVE_CALL RemapManagedObjectIdentities(void*, const uint8* xml, int32 xmlLength,
        const uint8* mapping, int32 mappingLength, uint8 clearExternal, uint8* output, int32 capacity)
    {
        List<std::pair<std::string, std::string>> identities;
        std::istringstream rows(ReadUtf8(mapping, mappingLength));
        std::string row;
        while (std::getline(rows, row))
        {
            usize split = row.find('\t');
            if (split == std::string::npos) return -1;
            identities.emplace_back(row.substr(0, split), row.substr(split + 1));
        }
        std::string error;
        std::string result = WorldSerializer::RemapObjectIdentities(ReadUtf8(xml, xmlLength), identities, clearExternal != 0, error);
        if (result.empty()) { Log::Error(error.c_str()); return -1; }
        return CopyUtf8(result, output, capacity);
    }

    //捕获或切换编辑场景快照
    int32 ORBEDEN_NATIVE_CALL ChangeManagedWorldSnapshot(void* context, uint8 operation, const uint8* xml, int32 length,
        uint8* output, int32 capacity)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || editor->IsPlaying() || !editor->HasProject()) return 0;
        EditorProject& project = editor->GetProject();
        bool success = false;
        if (operation == 0)
        {
            World& world = editor->GetWorld();
            World::DirtySuppressionScope suppression(world);
            bool camera = editor->GetEditorScene().RemoveCameraForSerialization(world);
            std::string snapshot = project.CaptureWorldSnapshot();
            if (camera) editor->GetEditorScene().RestoreCamera(world);
            return CopyUtf8(snapshot, output, capacity);
        }
        if (operation == 1) success = project.RestoreWorldSnapshot(ReadUtf8(xml, length));
        else if (operation == 2)
        {
            bool camera;
            {
                World::DirtySuppressionScope suppression(editor->GetWorld());
                camera = editor->GetEditorScene().RemoveCameraForSerialization(editor->GetWorld());
            }
            success = project.OpenTemporaryWorld(ReadUtf8(xml, length));
            if (!success && camera) editor->GetEditorScene().RestoreCamera(editor->GetWorld());
        }
        else if (operation == 3) success = project.CloseTemporaryWorld();
        if (success) editor->GetEditorScene().ClearSceneState();
        if (success) editor->RequestRepaint();
        return success ? 1 : 0;
    }

    //把当前 World 的 Ens 子树保存为独立预制体
    uint8 ORBEDEN_NATIVE_CALL SaveManagedPrefab(void* context, const uint8* source, int32 sourceLength,
        const uint8* key, int32 keyLength)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || editor->IsPlaying() || !editor->HasProject()) return 0;
        Ens* ens = editor->GetWorld().FindEns(StringId(ReadUtf8(source, sourceLength)));
        if (!ens || editor->GetEditorScene().IsTemporaryEns(ens->GetId())) return 0;
        std::filesystem::path relative = InteropText::PathFromUtf8(ReadUtf8(key, keyLength)).lexically_normal();
        if (relative.empty() || relative.has_root_path() || *relative.begin() == ".." || relative.extension() != ".prefab") return 0;
        std::filesystem::path path = InteropText::PathFromUtf8(editor->GetProjectContentRootPath()) / relative;
        if (std::filesystem::exists(path)) return 0;
        std::string error;
        bool saved = WorldSerializer::SavePrefab(*ens, InteropText::PathToUtf8(path), error);
        if (!saved) Log::Error(error.c_str());
        return saved ? 1 : 0;
    }

    //把材质资产写回它的源文件
    uint8 ORBEDEN_NATIVE_CALL SaveManagedMaterial(void* context, int32 objectId, const uint8* key, int32 length)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || editor->IsPlaying() || !editor->HasProject()) return 0;
        Object* object = Object::FindObjectById(objectId);
        Material* material = object ? object->Cast<Material>() : nullptr;
        if (!material) return 0;
        std::filesystem::path relative = InteropText::PathFromUtf8(ReadUtf8(key, length)).lexically_normal();
        if (relative.empty() || relative.has_root_path() || *relative.begin() == ".."
            || relative.extension() != ".orbmat") return 0;
        std::filesystem::path path = InteropText::PathFromUtf8(editor->GetProjectContentRootPath()) / relative;
        std::string error;
        bool saved = AssetPipeline::SaveMaterialAsset(*material, InteropText::PathToUtf8(path), error);
        if (!saved) Log::Error(error.c_str());
        return saved ? 1 : 0;
    }

    //销毁完整子树并清理失效选择
    uint8 ORBEDEN_NATIVE_CALL DestroyManagedEnsTree(void* context, EnsId root)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || editor->IsPlaying() || !editor->GetWorld().IsAlive(root)
            || editor->GetEditorScene().IsTemporaryEns(root)) return 0;
        if (prefabBridge && !prefabBridge->CanModifyPrefab(root, 4)) return 0;
        World& world = editor->GetWorld();
        List<EnsId> tree { root };
        for (usize index = 0; index < tree.size(); ++index)
        {
            Transform* transform = world.GetTransform(tree[index]);
            for (EnsId child = transform->firstChild; !child.IsNull(); child = world.GetTransform(child)->next)
                tree.push_back(child);
        }
        for (auto it = tree.rbegin(); it != tree.rend(); ++it) world.DestroyEns(*it);
        editor->GetEditorScene().PruneSelection(world);
        editor->RequestRepaint();
        return 1;
    }

    //捕获子树快照供撤销恢复
    int32 ORBEDEN_NATIVE_CALL CaptureManagedEns(void* context, EnsId root, uint8* buffer, int32 capacity)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        Ens* ens = editor ? editor->GetWorld().GetEns(root) : nullptr;
        return CopyUtf8(ens ? WorldSerializer::CaptureEns(*ens) : std::string(), buffer, capacity);
    }

    //在批量恢复子树后连接 Ens 引用
    uint8 ORBEDEN_NATIVE_CALL RestoreManagedEnsReferences(void* context, const uint8* text, int32 length)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || editor->IsPlaying())
        {
            return 0;
        }
        std::string error;
        if (!WorldSerializer::RestoreEnsReferences(editor->GetWorld(), ReadUtf8(text, length), error))
        {
            Log::Error(error.c_str());
            return 0;
        }
        return 1;
    }

    //读取已加载资源涉及的源文件 Key，条目以 '\0' 分隔写入缓冲区；返回总长度
    int32 ORBEDEN_NATIVE_CALL GetLoadedSources(void* context, uint8* buffer, int32 capacity)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || !editor->HasProject() || editor->IsPlaying()) return 0;

        List<std::string> sources = ResourceManager::CollectLoadedSources();
        std::string text;
        for (const std::string& source : sources)
        {
            text += source;
            text.push_back('\0');
        }
        return CopyUtf8(text, buffer, capacity);
    }

    //实例化资产、恢复快照或复制快照并设置层级顺序
    //kind：0 预制体文件、1 按快照恢复原身份（撤销）、2 按快照复制成新身份（复制粘贴）
    int32 ORBEDEN_NATIVE_CALL InstantiateManagedPrefab(void* context, const uint8* text, int32 length,
        uint8 kind, EnsId parent, EnsId before)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || editor->IsPlaying() || !editor->HasProject()) return 0;
        World& world = editor->GetWorld();
        if (prefabBridge && !prefabBridge->CanModifyPrefab(parent, 2)) return 0;
        if (kind == 0 && editor->GetProject().IsTemporaryWorld()) return 0;
        if ((!parent.IsNull() && (!world.IsAlive(parent) || editor->GetEditorScene().IsTemporaryEns(parent)))
            || (!before.IsNull() && (!world.IsAlive(before) || world.GetTransform(before)->parent != parent))) return 0;
        std::string value = ReadUtf8(text, length), error;
        Ens* root = nullptr;
        if (kind == 1) root = WorldSerializer::RestoreEns(world, value, parent, error);
        else if (kind == 2) root = WorldSerializer::CopyEns(world, value, parent, error);
        else
        {
            std::filesystem::path relative = InteropText::PathFromUtf8(value).lexically_normal();
            if (relative.empty() || relative.has_root_path() || *relative.begin() == ".." || relative.extension() != ".prefab") return 0;
            root = WorldSerializer::InstantiatePrefab(world,
                InteropText::PathToUtf8(InteropText::PathFromUtf8(editor->GetProjectContentRootPath()) / relative), parent, error);
        }
        if (!root) { Log::Error(error.c_str()); return 0; }
        if (!world.MoveEns(root->GetId(), parent, before))
        { DestroyManagedEnsTree(context, root->GetId()); return 0; }
        editor->GetEditorScene().SelectEns(root->GetId());
        editor->RequestRepaint();
        return root->GetObjectId();
    }

    //在当前 World 根下创建空 Ens 并返回对象号
    int32 ORBEDEN_NATIVE_CALL CreateManagedEns(void* context, const uint8* name, int32 nameLength)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || editor->IsPlaying() || !editor->HasProject()) return 0;

        Ens* ens = editor->GetWorld().CreateEns(ReadUtf8(name, nameLength));
        if (!ens) return 0;
        editor->GetEditorScene().SelectEns(ens->GetId());
        editor->RequestRepaint();
        return ens->GetObjectId();
    }

    //读取项目操作失败原因
    int32 ORBEDEN_NATIVE_CALL GetManagedProjectError(void* context, uint8* buffer, int32 capacity)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor) return 0;
        const std::string& error = editor->GetProject().GetLastError();
        if (buffer && capacity >= static_cast<int32>(error.size())) std::memcpy(buffer, error.data(), error.size());
        return static_cast<int32>(error.size());
    }

    //读取项目路径、构建状态与可选平台
    int32 ORBEDEN_NATIVE_CALL GetManagedProjectText(void* context, int32 field, uint8* buffer, int32 capacity)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor) return 0;
        std::string text;
        switch (field)
        {
        case 0: text = editor->GetProjectName(); break;
        case 1: text = editor->GetProjectRoot(); break;
        case 2: text = editor->GetProjectContentRootPath(); break;
        case 3: text = editor->GetWorldPath(); break;
        case 4: text = editor->GetProjectManagedRootPath(); break;
        case 5: text = editor->GetProjectNativeBuildPath(); break;
        case 6: text = editor->GetRepositoryRoot(); break;
        case 7: text = editor->GetSourceTemplateRoot(); break;
        case 8: text = editor->GetProjectStatusText(); break;
        case 10: text = editor->GetProject().GetProjectFilePath(); break;
        case 11: text = editor->GetGraphicsBackendName(); break;
        case 12: text = editor->GetGraphicsBackendStatus(); break;
        case 9:
            for (int32 index = 0; index < editor->GetPlayerTargetPlatformCount(); ++index)
            {
                text += editor->GetPlayerTargetPlatformName(index);
                text.push_back(0);
                text += editor->IsPlayerTargetPlatformAvailable(index) ? "1" : "0";
                text.push_back(0);
            }
            break;
        }
        return CopyUtf8(text, buffer, capacity);
    }

    /// <summary>接收欢迎页操作；项目加载排队执行，对话框保持现有流程。</summary>
    void ORBEDEN_NATIVE_CALL RequestManagedProjectAction(void* context, int32 action, const uint8* path, int32 length)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor) return;
        if (action == 0) editor->RequestOpenProjectFile(ReadUtf8(path, length));
        else if (action == 1) editor->RequestOpenProjectDialog();
        else if (action == 2) editor->RequestNewProjectDialog();
    }

    //请求现有原生构建流程或刷新；kind 与托管侧 EditorRequestKind 同序
    void ORBEDEN_NATIVE_CALL RequestManagedEditorAction(void* context, int32 kind)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || !editor->HasProject()) return;
        if (kind == 0) editor->RequestBuildScripts();
        else if (kind == 1) editor->RequestBuildNative();
        else if (kind == 2) editor->RequestBuildPlayer();
        else if (kind == 3) editor->RequestRefresh();
        else if (kind == 4) editor->RequestEditorGuiConfig();
        else if (kind == 5) editor->UpdateProjectSdk();
    }

    //读取当前 Player 构建目标
    int32 ORBEDEN_NATIVE_CALL GetManagedPlayerTarget(void* context)
    {
        return static_cast<EditorSystem*>(context)->GetSelectedPlayerTargetPlatformIndex();
    }

    //设置可用的 Player 构建目标
    void ORBEDEN_NATIVE_CALL SetManagedPlayerTarget(void* context, int32 index)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (index >= 0 && index < editor->GetPlayerTargetPlatformCount() && editor->IsPlayerTargetPlatformAvailable(index))
            editor->SetSelectedPlayerTargetPlatformIndex(index);
    }

    //镜像的模板内容目录位，与 EditorApplication.cs 的 EditorTemplateFolder 对应
    constexpr uint8 TemplateFolderExamples = 1;
    constexpr uint8 TemplateFolderBuiltin = 2;

    //同步选中的模板内容目录并返回本次操作报告
    int32 ORBEDEN_NATIVE_CALL MirrorManagedTemplate(void* context, uint8 reset, uint8 folders, uint8* buffer, int32 capacity)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        std::string report;
        try
        {
            if (!editor || !editor->HasProject() || editor->IsPlaying())
                report = "Load a project and stop Play-In-Editor first.";
            else
            {
                std::string templates = editor->GetSourceTemplateRoot();
                std::string content = editor->GetProjectContentRootPath();
                if (templates.empty()) report = "The source template was not found.";
                else if (!editor->SaveCurrentWorld()) report = editor->GetProjectStatusText();
                else
                {
                    //写回方向示例与 Builtin 一起走：示例引用 Builtin，只写回一半会让材质指向不存在的默认资源。
                    //重置方向按位选择，可以只回退改过的那一侧，不牵动另一侧的项目改动。
                    NewProjectTemplate::MirrorReport changes;
                    std::string error;
                    std::string skipped;
                    std::string mirroredFolders;
                    bool mirrored = true;
                    for (const auto& folder : { std::make_pair(TemplateFolderExamples, NewProjectTemplate::ExamplesFolderName),
                        std::make_pair(TemplateFolderBuiltin, NewProjectTemplate::BuiltinFolderName) })
                    {
                        if ((folders & folder.first) == 0) continue;
                        std::string source = InteropText::PathToUtf8(InteropText::PathFromUtf8(reset ? templates : content) / folder.second);
                        std::string target = InteropText::PathToUtf8(InteropText::PathFromUtf8(reset ? content : templates) / folder.second);
                        //某一侧缺这个目录就跳过（例如 Builtin 之前的旧项目），不让单个目录废掉整次迁移
                        if (!std::filesystem::is_directory(InteropText::PathFromUtf8(source)))
                        {
                            skipped += " ";
                            skipped += folder.second;
                            continue;
                        }
                        NewProjectTemplate::MirrorReport folderChanges;
                        if (!NewProjectTemplate::MirrorTree(source, target, folderChanges, error))
                        {
                            mirrored = false;
                            break;
                        }
                        changes.added += folderChanges.added;
                        changes.updated += folderChanges.updated;
                        changes.removed += folderChanges.removed;
                        if (!mirroredFolders.empty()) mirroredFolders += "+";
                        mirroredFolders += folder.second;
                    }

                    if (!mirrored) report = error;
                    else if (mirroredFolders.empty())
                    {
                        report = "No template folders to mirror.";
                        if (!skipped.empty()) report += " Skipped missing folders:" + skipped;
                    }
                    else
                    {
                        report = std::string(reset ? "Restored template content (" : "Wrote back template content (")
                            + mirroredFolders + "): " + std::to_string(changes.added) + " added, "
                            + std::to_string(changes.updated) + " updated, " + std::to_string(changes.removed) + " removed.";
                        if (!skipped.empty()) report += "\nSkipped missing folders:" + skipped;
                        if (reset && !editor->ReloadProjectContent())
                            report += "\nContent reload failed: " + editor->GetProjectStatusText();
                        if (!reset) report += "\nReview with: git diff OrbedenEditor/Templates";
                    }
                }
            }
        }
        catch (const std::exception& exception) { report = exception.what(); }
        int32 count = std::min(capacity, static_cast<int32>(report.size()));
        if (buffer && count > 0) std::memcpy(buffer, report.data(), count);
        return count;
    }

    //强制重新导入指定资源，返回处理的源文件数。
    //settings 是 "源Key\t设置名\t值" 行表，由编辑器从资源旁 .resinfo 导出；可为空。
    int32 ORBEDEN_NATIVE_CALL ReimportManagedAsset(void* context, uint8* key, int32 length, uint8 prefix,
        const uint8* settingsText, int32 settingsLength)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || !editor->HasProject() || editor->IsPlaying()) return 0;
        return static_cast<int32>(ResourceManager::Reimport(ReadUtf8(key, length), prefix != 0,
            ReadUtf8(settingsText, settingsLength)));
    }

    //强制重新导入全部已加载资源，返回处理的源文件数
    int32 ORBEDEN_NATIVE_CALL ReimportAllManagedAssets(void* context, const uint8* settingsText, int32 settingsLength)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || !editor->HasProject() || editor->IsPlaying()) return 0;
        return static_cast<int32>(ResourceManager::Reimport(std::string(), true, ReadUtf8(settingsText, settingsLength)));
    }

    //读取编辑器已验证的单对象缓存及依赖，不重新解析原始复合资源。
    int32 ORBEDEN_NATIVE_CALL LoadCachedManagedAsset(void* context, const uint8* pathText, int32 pathLength,
        const uint8* keyText, int32 keyLength)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || !editor->HasProject()) return 0;
        std::filesystem::path path = InteropText::PathFromUtf8(ReadUtf8(pathText, pathLength));
        std::filesystem::path root = InteropText::PathFromUtf8(PathDefines::GetContentRoot()).parent_path() / "ResourceCache" / "Imported";
        std::error_code code;
        auto canonical = std::filesystem::weakly_canonical(path, code);
        if (code) return 0;
        auto relative = canonical.lexically_relative(std::filesystem::weakly_canonical(root, code));
        if (code || relative.empty() || relative.is_absolute()) return 0;
        for (const auto& part : relative) if (part == "..") return 0;
        std::string key = ReadUtf8(keyText, keyLength);
        std::string filename = InteropText::PathToUtf8(canonical.filename());
        std::string blobName = CookedAssetSerializer::GetBlobFileName(key);
        if (!filename.ends_with(blobName) || filename.size() <= blobName.size()) return 0;
        std::string prefix = filename.substr(0, filename.size() - blobName.size());
        if (prefix.back() != '.') return 0;
        if (Object* loaded = ResourceManager::FindLoaded(key)) return loaded->GetObjectId();
        List<std::string> pending{ key };
        List<std::string> visited;
        List<std::string> created;
        for (usize index = 0; index < pending.size(); ++index)
        {
            std::string current = pending[index];
            if (ResourceManager::FindLoaded(current) || std::find(visited.begin(), visited.end(), current) != visited.end()) continue;
            visited.push_back(current);
            auto file = canonical.parent_path() / InteropText::PathFromUtf8(prefix + CookedAssetSerializer::GetBlobFileName(current));
            List<std::string> references;
            std::string error;
            if (!CookedAssetSerializer::Read(InteropText::PathToUtf8(file), references, error, prefix))
            {
                Log::Error(error.c_str());
                for (const std::string& loadedKey : created) ResourceManager::Unload(loadedKey);
                return 0;
            }
            created.push_back(current);
            pending.insert(pending.end(), references.begin(), references.end());
        }
        Object* loaded = ResourceManager::FindLoaded(key);
        return loaded ? loaded->GetObjectId() : 0;
    }
    //请求原生 Editor 重绘。
    void ORBEDEN_NATIVE_CALL RequestManagedRepaint(void* context)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (editor) editor->RequestRepaint();
    }

    //接收托管侧后台脚本构建的结算；只落到待应用状态，帧边界再切换程序集
    void ORBEDEN_NATIVE_CALL CompleteManagedScriptBuild(void* context, uint8 succeeded, uint8 cancelled,
        uint8 compiled, int32 reimportedCount)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (editor) editor->CompleteScriptBuild(succeeded != 0, cancelled != 0, compiled != 0, reimportedCount);
    }

    //查询当前是否处于 Play-In-Editor。
    uint8 ORBEDEN_NATIVE_CALL IsManagedEditorPlaying(void* context)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        return editor && editor->IsPlaying() ? 1 : 0;
    }

    //读取编辑 World 的未保存标记
    uint8 ORBEDEN_NATIVE_CALL IsManagedWorldDirty(void* context)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        return editor && editor->GetWorld().IsDirty() ? 1 : 0;
    }

    //标记编辑 World 有改动，供原生感知不到的托管字段写入使用
    void ORBEDEN_NATIVE_CALL SetManagedWorldDirty(void* context)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (editor && !editor->IsPlaying()) editor->GetWorld().SetDirty();
    }


    //重映射原生对象资源引用
    int32 ORBEDEN_NATIVE_CALL RemapManagedLiveReferences(void* context,
        const uint8* oldKeyText,
        int32 oldKeyLength,
        const uint8* newKeyText,
        int32 newKeyLength,
        uint8 prefix)
    {
        std::string oldKey = ResourceManager::ToResourceKey(ReadUtf8(oldKeyText, oldKeyLength));
        std::string newKey = ResourceManager::ToResourceKey(ReadUtf8(newKeyText, newKeyLength));
        if (oldKey.empty()) return 0;

        int32 changed = 0;
        for (TypeRuntimeId typeRuntimeId = 0; typeRuntimeId < Object::GetTypeCount(); ++typeRuntimeId)
        {
            Type* type = Object::FindType(typeRuntimeId);
            if (!type) continue;

            const List<Reflection::FieldInfo>& fields = type->GetFields();
            type->ForEachLiveObject([&](Object* object)
            {
                Script* host = object->Cast<Script>();
                if (host && host->IsManagedHost())
                {
                    List<ManagedScriptField> stored = host->GetManagedFields();
                    for (const ManagedScriptField& field : stored)
                    {
                        //标量 Ref 与 Ref 集合都要跟着资源路径重映射，只改前者会让列表引用悬空。
                        std::string mapped;
                        bool matched;
                        if (field.kind == Reflection::FieldKind::ObjectRef)
                            matched = !field.value.starts_with("world://")
                                && TryMapResourceKey(field.value, oldKey, newKey, prefix != 0, mapped);
                        else if (field.kind == Reflection::FieldKind::Array
                            && field.typeName.find("<Ref<") != std::string::npos)
                            matched = TryMapManagedReferenceArray(field.value, oldKey, newKey, prefix != 0, mapped);
                        else continue;
                        if (matched && host->SetManagedFieldValue(field.name, mapped)) ++changed;
                    }
                }
                for (const Reflection::FieldInfo& field : fields)
                {
                    bool isList = field.kind == Reflection::FieldKind::ObjectRefList;
                    if ((!isList && field.kind != Reflection::FieldKind::ObjectRef) || !field.getter || !field.setter) continue;

                    std::string current = field.GetValueAsString(object), mapped;
                    bool matched = isList
                        ? TryMapResourceKeyList(current, oldKey, newKey, prefix != 0, mapped)
                        : TryMapResourceKey(current, oldKey, newKey, prefix != 0, mapped);
                    if (!matched) continue;
                    if (field.SetValueFromString(object, mapped)) ++changed;
                }
            });
        }

        //已加载资源跟着新路径重登记：销毁它们会让场景里现有的引用全部悬空
        ResourceManager::RemapKeys(oldKey, newKey, prefix != 0);
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (editor) editor->RequestRepaint();
        return changed;
    }

    //查找属于当前 Editor World 的组件对象。
    Component* FindEditorComponent(void* context, int32 objectId)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        Object* object = Object::FindObjectById(objectId);
        Component* component = object ? object->Cast<Component>() : nullptr;
        return editor && component && component->GetWorld() == &editor->GetWorld() ? component : nullptr;
    }

    //一个类型的反射事实：按继承展开并过滤后的可见字段，加上自身与全部基类的名字。
    //两者都只随类型注册变化，所以共用一份按反射代次失效的缓存
    struct EditorComponentTypeFacts
    {
        List<const Reflection::FieldInfo*> fields;
        List<std::string> chain;
    };

    //收集一个类型的反射事实
    const EditorComponentTypeFacts& GetEditorComponentTypeFacts(Type* type)
    {
        static thread_local uint32 generation = 0;
        static thread_local std::unordered_map<TypeRuntimeId, EditorComponentTypeFacts> cache;
        static const EditorComponentTypeFacts empty;
        if (generation != Reflection::GetRegistryGeneration())
        {
            cache.clear();
            generation = Reflection::GetRegistryGeneration();
        }
        if (!type) return empty;
        auto [entry, added] = cache.try_emplace(type->GetId());
        if (added)
        {
            Reflection::CollectFields(type, entry->second.fields);
            std::erase_if(entry->second.fields, [](const Reflection::FieldInfo* field)
                { return !field || !field->name || !field->persistent || !field->getter || !field->setter; });
            //继承链也一并留下：判"是不是 Script"这类问题要沿链找名字，而链是随类型注册固定的
            for (Type* current = type; current; current = current->GetBaseType())
                entry->second.chain.emplace_back(current->GetName());
        }
        return entry->second;
    }

    //把引用列表字段的 Key 文本切成槽位；空段保留为空槽，便于按下标读改写
    List<std::string> SplitReferenceKeys(const std::string& text)
    {
        List<std::string> keys;
        if (Reflection::ParseArrayValues(text, keys)) return keys;
        usize start = 0;
        while (true)
        {
            usize separator = text.find(Reflection::ReferenceListSeparator, start);
            usize length = separator == std::string::npos ? std::string::npos : separator - start;
            keys.push_back(text.substr(start, length));
            if (separator == std::string::npos) return keys;
            start = separator + 1;
        }
    }

    //读取引用列表的槽位 Key；长度按字段报的真实槽位数对齐，空列表的文本切出来会多一个空段
    List<std::string> ReadReferenceKeys(const Reflection::FieldInfo* field, Component* component)
    {
        List<std::string> keys = SplitReferenceKeys(field->GetValueAsString(component));
        keys.resize(static_cast<usize>(field->GetListSize(component)));
        return keys;
    }

    //把槽位 Key 写回引用列表字段，空槽写成空段
    bool WriteReferenceKeys(const Reflection::FieldInfo* field, Component* component, const List<std::string>& keys)
    {
        return field->SetValueFromString(component, Reflection::FormatArrayValues(keys));
    }

    //解析"字段名[下标]"形式的属性名
    bool ParseListElementName(const std::string& name, std::string& outFieldName, int32& outIndex)
    {
        usize open = name.rfind('[');
        if (open == std::string::npos || name.size() < open + 3 || name.back() != ']') return false;

        int64 index = 0;
        for (usize position = open + 1; position + 1 < name.size(); ++position)
        {
            char digit = name[position];
            if (digit < '0' || digit > '9') return false;
            index = index * 10 + (digit - '0');
            //槽位下标给个大而无当的上限：这条路径只服务编辑器 UI，别让畸形名字撑爆内存
            if (index > 65535) return false;
        }

        outFieldName = name.substr(0, open);
        outIndex = static_cast<int32>(index);
        return !outFieldName.empty();
    }

    //把精确 Script 识别为 C# 脚本宿主。
    Script* AsManagedScriptHost(Component* component)
    {
        Script* script = component ? component->Cast<Script>() : nullptr;
        return script && script->IsManagedHost() ? script : nullptr;
    }


    //跨域文本视图，仅在当前同步调用期间借用
    struct EditorTextAbi
    {
        const char* data = nullptr;
        int32 length = 0;
        int32 reserved = 0;
        EditorTextAbi() = default;
        explicit EditorTextAbi(std::string_view text) : data(text.data()), length(static_cast<int32>(text.size())) {}
    };

    //世界级渲染设置的读写载荷。skyboxKey 仅在当前同步调用期间借用。
    //大气字段追加在原有 64 字节布局之后：托管侧按同一份偏移镜像结构，偏移由断言钉死。
    struct EditorWorldRenderSettingsAbi
    {
        EditorTextAbi skyboxKey;
        uint32 skyboxEnabled = 0;
        uint32 reserved = 0;
        float32 ambientColor[4] = {};
        float32 ambientIntensity = 1.0f;
        float32 reflectionIntensity = 1.0f;
        EditorTextAbi reflectionEnvironmentKey;
        //天空模式与大气参数
        uint32 skyMode = 0;
        uint32 fogEnabled = 0;
        uint32 quality = 0;
        uint32 atmosphereReserved = 0;
        //参考半径与观察海拔，单位米
        float64 planetRadiusMeters = 6371000.0;
        float64 altitudeMeters = 0.0;
        float32 metersPerWorldUnit = 1.0f;
        float32 aerosolDensity = 1.0f;
        float32 sunRadianceScale = 20.0f;
        float32 atmosphereReservedTail = 0.0f;
        //浓雾参数：密度模型、能见度、雾顶高度与散射倍率
        uint32 denseFogEnabled = 0;
        uint32 denseFogMode = 0;
        float32 fogVisibilityMeters = 200.0f;
        float32 fogTopHeight = 100.0f;
        //原雾层厚度与底面过渡的位置，保留以维持其后字段的偏移
        float32 fogLayerHeightReserved = 0.0f;
        float32 fogFadeReserved = 0.0f;
        float32 fogScatteringScale = 1.0f;
        float32 fogSunScatteringScale = 1.0f;
        float32 denseFogReservedTail = 0.0f;
        float32 fogTopFadeMeters = 20.0f;
        //原浓雾调试视图的格子，保留以维持其后字段的偏移
        uint32 fogDebugViewReserved = 0;
        float32 denseFogReservedTail2 = 0.0f;
        vector3 upDirection = { 0.0f, 1.0f, 0.0f };
        color groundBackgroundColor;
    };
    static_assert(sizeof(EditorWorldRenderSettingsAbi) == 192);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, groundBackgroundColor) == 172);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, upDirection) == 160);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, skyMode) == 64);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, fogEnabled) == 68);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, quality) == 72);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, atmosphereReserved) == 76);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, planetRadiusMeters) == 80);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, altitudeMeters) == 88);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, metersPerWorldUnit) == 96);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, aerosolDensity) == 100);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, sunRadianceScale) == 104);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, atmosphereReservedTail) == 108);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, denseFogEnabled) == 112);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, denseFogMode) == 116);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, fogVisibilityMeters) == 120);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, fogTopHeight) == 124);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, fogLayerHeightReserved) == 128);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, fogFadeReserved) == 132);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, fogScatteringScale) == 136);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, fogSunScatteringScale) == 140);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, denseFogReservedTail) == 144);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, fogTopFadeMeters) == 148);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, fogDebugViewReserved) == 152);
    static_assert(offsetof(EditorWorldRenderSettingsAbi, denseFogReservedTail2) == 156);

    //读取世界级渲染设置。Key 借用 World 里的字符串，只在本次调用期间有效。
    uint8 ORBEDEN_NATIVE_CALL GetManagedWorldRenderSettings(void* context, EditorWorldRenderSettingsAbi* settings)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || !settings) return 0;

        const RenderSettings& source = editor->GetWorld().renderSettings;
        settings->skyboxKey = EditorTextAbi(source.skybox.GetInstanceId().GetPath());
        settings->skyboxEnabled = source.skyboxEnabled ? 1u : 0u;
        settings->ambientColor[0] = source.ambientColor.r;
        settings->ambientColor[1] = source.ambientColor.g;
        settings->ambientColor[2] = source.ambientColor.b;
        settings->ambientColor[3] = source.ambientColor.a;
        settings->ambientIntensity = source.ambientIntensity;
        settings->reflectionIntensity = source.reflectionIntensity;
        settings->reflectionEnvironmentKey = EditorTextAbi(source.reflectionEnvironment.GetInstanceId().GetPath());
        settings->skyMode = static_cast<uint32>(source.skyMode);
        settings->fogEnabled = source.atmosphere.fogEnabled ? 1u : 0u;
        settings->quality = static_cast<uint32>(source.atmosphere.quality);
        settings->planetRadiusMeters = source.atmosphere.planetRadiusMeters;
        settings->altitudeMeters = source.atmosphere.altitudeMeters;
        settings->upDirection = source.atmosphere.upDirection;
        settings->metersPerWorldUnit = source.atmosphere.metersPerWorldUnit;
        settings->aerosolDensity = source.atmosphere.aerosolDensity;
        settings->sunRadianceScale = source.atmosphere.sunRadianceScale;
        settings->groundBackgroundColor = source.atmosphere.groundBackgroundColor;
        settings->denseFogEnabled = source.atmosphere.denseFog.enabled ? 1u : 0u;
        settings->denseFogMode = static_cast<uint32>(source.atmosphere.denseFog.mode);
        settings->fogVisibilityMeters = source.atmosphere.denseFog.visibilityMeters;
        settings->fogTopHeight = source.atmosphere.denseFog.topHeightMeters;
        settings->fogScatteringScale = source.atmosphere.denseFog.scatteringScale;
        settings->fogSunScatteringScale = source.atmosphere.denseFog.sunScatteringScale;
        settings->fogTopFadeMeters = source.atmosphere.denseFog.topFadeMeters;
        return 1;
    }

    //写入世界级渲染设置
    void ORBEDEN_NATIVE_CALL SetManagedWorldRenderSettings(void* context, const EditorWorldRenderSettingsAbi* settings)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || editor->IsPlaying() || !settings) return;

        RenderSettings& target = editor->GetWorld().renderSettings;
        if (settings->skyboxKey.data && settings->skyboxKey.length > 0)
        {
            target.skybox.SetInstanceId(StringId(std::string(settings->skyboxKey.data, static_cast<usize>(settings->skyboxKey.length))));
        }
        else
        {
            target.skybox.SetInstanceId(StringId());
        }

        target.reflectionEnvironment.SetInstanceId(settings->reflectionEnvironmentKey.data && settings->reflectionEnvironmentKey.length > 0
            ? StringId(std::string(settings->reflectionEnvironmentKey.data, static_cast<usize>(settings->reflectionEnvironmentKey.length))) : StringId());
        target.skyboxEnabled = settings->skyboxEnabled != 0;
        target.ambientColor = color { settings->ambientColor[0], settings->ambientColor[1], settings->ambientColor[2], settings->ambientColor[3] };
        target.ambientIntensity = settings->ambientIntensity;
        target.reflectionIntensity = settings->reflectionIntensity;

        //写入天空模式与大气参数
        target.skyMode = static_cast<SkyMode>(settings->skyMode);
        target.atmosphere.fogEnabled = settings->fogEnabled != 0;
        target.atmosphere.quality = static_cast<AtmosphereQuality>(settings->quality);
        target.atmosphere.planetRadiusMeters = settings->planetRadiusMeters;
        target.atmosphere.altitudeMeters = settings->altitudeMeters;
        target.atmosphere.upDirection = settings->upDirection;
        target.atmosphere.metersPerWorldUnit = settings->metersPerWorldUnit;
        target.atmosphere.aerosolDensity = settings->aerosolDensity;
        target.atmosphere.sunRadianceScale = settings->sunRadianceScale;
        target.atmosphere.groundBackgroundColor = settings->groundBackgroundColor;

        //写入浓雾参数
        target.atmosphere.denseFog.enabled = settings->denseFogEnabled != 0;
        target.atmosphere.denseFog.mode = static_cast<DenseFogMode>(settings->denseFogMode);
        target.atmosphere.denseFog.visibilityMeters = settings->fogVisibilityMeters;
        target.atmosphere.denseFog.topHeightMeters = settings->fogTopHeight;
        target.atmosphere.denseFog.scatteringScale = settings->fogScatteringScale;
        target.atmosphere.denseFog.sunScatteringScale = settings->fogSunScatteringScale;
        target.atmosphere.denseFog.topFadeMeters = settings->fogTopFadeMeters;
        editor->GetWorld().SetDirty();
    }

    //执行编辑态粒子预览命令；Play 与 Player 只走运行时模拟
    uint8 ORBEDEN_NATIVE_CALL ControlManagedParticlePreview(void* context, int32 objectId, uint32 action)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || editor->IsPlaying() || objectId <= 0) return 0;
        if (action > static_cast<uint32>(ParticlePreviewAction::Stop)) return 0;

        ParticleSimulationSystem* simulation = ParticleSimulationSystem::Current();
        if (!simulation) return 0;

        bool accepted = simulation->ControlPreview(objectId, static_cast<ParticlePreviewAction>(action));
        if (accepted) editor->RequestRepaint();
        return accepted ? 1 : 0;
    }

    //读取编辑态粒子预览快照，不启动模拟
    uint8 ORBEDEN_NATIVE_CALL GetManagedParticlePreviewInfo(void* context, int32 objectId, ParticlePreviewInfoAbi* output)
    {
        if (!output) return 0;
        *output = ParticlePreviewInfoAbi();

        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || objectId <= 0) return 0;

        ParticleSimulationSystem* simulation = ParticleSimulationSystem::Current();
        if (!simulation) return 0;

        ParticlePlaybackInfo info = simulation->GetPlaybackInfo(objectId, true);
        output->state = static_cast<uint32>(info.state);
        output->aliveCount = info.aliveCount;
        output->trailCount = info.trailCount;
        output->time = info.time;
        output->emittedCount = info.emittedCount;
        output->rejectedCount = info.rejectedCount;
        return 1;
    }

    struct EditorValueAbi
    {
        Reflection::ValueKind kind = Reflection::ValueKind::Empty;
        ScriptInterop::InteropStatus status = ScriptInterop::InteropStatus::Ok;
        uint64 payload[2]{};
    };

    struct EditorPropertyAbi
    {
        EditorTextAbi name;
        EditorTextAbi referenceType;
        //字段的声明类型名，托管端按它找回同名枚举画下拉框
        EditorTextAbi typeName;
        EditorValueAbi value;
        Reflection::ValueKind declaredKind = Reflection::ValueKind::Empty;
        uint32 reserved = 0;
    };

    struct EditorComponentSnapshotAbi
    {
        EditorTextAbi stableId;
        const EditorPropertyAbi* properties = nullptr;
        int32 count = 0;
        uint32 generation = 0;
    };

    static_assert(sizeof(EditorTextAbi) == 16);
    static_assert(sizeof(EditorValueAbi) == 24);
    static_assert(sizeof(EditorPropertyAbi) == 80);
    static_assert(offsetof(EditorPropertyAbi, referenceType) == 16);
    static_assert(offsetof(EditorPropertyAbi, typeName) == 32);
    static_assert(offsetof(EditorPropertyAbi, value) == 48);
    static_assert(sizeof(EditorComponentSnapshotAbi) == 32);

    //读取内存中的类型化值
    template<typename T> T ReadEditorPayload(const EditorValueAbi& value)
    {
        T result{};
        static_assert(sizeof(T) <= sizeof(value.payload));
        std::memcpy(&result, value.payload, sizeof(T));
        return result;
    }

    //写入基础数值载荷
    template<typename T> void WriteEditorPayload(const Reflection::Value& source, EditorValueAbi& result)
    {
        T value{};
        if (!source.TryGet(value)) { result.status = ScriptInterop::InteropStatus::TypeMismatch; return; }
        static_assert(sizeof(T) <= sizeof(result.payload));
        std::memcpy(result.payload, &value, sizeof(T));
    }

    //映射 Inspector 的字段值类型
    Reflection::ValueKind GetEditorValueKind(Reflection::FieldKind kind, bool managed = false)
    {
        using F = Reflection::FieldKind;
        using V = Reflection::ValueKind;
        switch (kind)
        {
        case F::Bool: return V::Bool;
        case F::Int32: return V::Int32;
        case F::UInt32: return V::UInt32;
        case F::UInt64: return V::UInt64;
        case F::Float32: return V::Float32;
        case F::String: return V::String;
        case F::OrbEvent: return V::String;
        case F::StringId: case F::ObjectRef: return V::StringId;
        case F::Vector2: return V::Vector2;
        case F::Vector3: return V::Vector3;
        case F::Color: return V::Color;
        case F::Quaternion: return V::Quaternion;
        case F::EnsId: return managed ? V::StringId : V::EnsId;
        case F::Array: return V::Array;
        default: return V::Empty;
        }
    }

    //编码类型化快照，文本保存在调用方的复用存储中
    void EncodeEditorValue(const Reflection::Value& source, EditorValueAbi& result, std::string& storage)
    {
        using V = Reflection::ValueKind;
        result.kind = source.GetKind();
        switch (result.kind)
        {
        case V::Bool: WriteEditorPayload<bool>(source, result); break;
        case V::Int32: WriteEditorPayload<int32>(source, result); break;
        case V::UInt32: WriteEditorPayload<uint32>(source, result); break;
        case V::UInt64: WriteEditorPayload<uint64>(source, result); break;
        case V::Float32: WriteEditorPayload<float32>(source, result); break;
        case V::Vector2: WriteEditorPayload<vector2>(source, result); break;
        case V::Vector3: WriteEditorPayload<vector3>(source, result); break;
        case V::Color: WriteEditorPayload<color>(source, result); break;
        case V::Quaternion: WriteEditorPayload<quaternion>(source, result); break;
        case V::EnsId: WriteEditorPayload<EnsId>(source, result); break;
        case V::String: case V::StringId:
        {
            storage = source.ToString();
            EditorTextAbi text(storage);
            std::memcpy(result.payload, &text, sizeof(text));
            break;
        }
        default: result.status = ScriptInterop::InteropStatus::UnsupportedType; break;
        }
    }

    //解码托管侧写入的类型化值
    bool DecodeEditorValue(const EditorValueAbi& input, Reflection::Value& result)
    {
        using V = Reflection::ValueKind;
        switch (input.kind)
        {
        case V::Bool: result = Reflection::Value(ReadEditorPayload<bool>(input)); return true;
        case V::Int32: result = Reflection::Value(ReadEditorPayload<int32>(input)); return true;
        case V::UInt32: result = Reflection::Value(ReadEditorPayload<uint32>(input)); return true;
        case V::UInt64: result = Reflection::Value(ReadEditorPayload<uint64>(input)); return true;
        case V::Float32: result = Reflection::Value(ReadEditorPayload<float32>(input)); return true;
        case V::Vector2: result = Reflection::Value(ReadEditorPayload<vector2>(input)); return true;
        case V::Vector3: result = Reflection::Value(ReadEditorPayload<vector3>(input)); return true;
        case V::Color: result = Reflection::Value(ReadEditorPayload<color>(input)); return true;
        case V::Quaternion: result = Reflection::Value(ReadEditorPayload<quaternion>(input)); return true;
        case V::EnsId: result = Reflection::Value(ReadEditorPayload<EnsId>(input)); return true;
        //容器条目写入的是槽位数
        case V::Array: result = Reflection::Value(ReadEditorPayload<int32>(input)); return true;
        case V::String: case V::StringId:
        {
            EditorTextAbi text = ReadEditorPayload<EditorTextAbi>(input);
            if (text.length < 0 || (text.length && !text.data)) return false;
            std::string value(text.data ? text.data : "", text.length);
            result = input.kind == V::StringId ? Reflection::Value(StringId(value)) : Reflection::Value(value);
            return true;
        }
        default: return false;
        }
    }

    //一次读取完整组件属性，返回缓冲区有效至下一次快照读取
    ScriptInterop::InteropStatus ORBEDEN_NATIVE_CALL ReadComponentSnapshot(void* context, int32 objectId, EditorComponentSnapshotAbi* output)
    {
        using S = ScriptInterop::InteropStatus;
        if (!output) return S::InvalidArgument;
        *output = {};
        Component* component = FindEditorComponent(context, objectId);
        if (!component) return S::NotFound;
        Script* host = AsManagedScriptHost(component);
        const List<const Reflection::FieldInfo*>& fields = GetEditorComponentTypeFacts(component->GetType()).fields;
        //预留按字段数估算，引用列表的元素条目会让它按需增长；容量跨帧复用，稳定后不再分配
        usize capacity = host ? host->GetManagedFields().size() + 1 : fields.size();
        static thread_local List<EditorPropertyAbi> properties;
        //条目文本用 deque：元素条目个数不定，push 时不会搬动已有字符串，借出去的指针一直有效
        static thread_local std::deque<std::string> texts;
        properties.clear();
        properties.reserve(capacity);
        texts.clear();

        //普通容器按元素类型展开；保留原始文本，托管端用声明类型解析数值。
        auto appendArray = [&](const std::string& name, Reflection::FieldKind elementKind,
            const std::string& referenceType, const std::string& value, bool fixedSize, bool managed)
        {
            List<std::string> elements;
            if (!Reflection::ParseArrayValues(value, elements)) return;
            EditorPropertyAbi container;
            texts.push_back(name);
            container.name = EditorTextAbi(texts.back());
            container.declaredKind = Reflection::ValueKind::Array;
            container.reserved = fixedSize ? 1u : 0u;
            WriteEditorPayload<int32>(Reflection::Value(static_cast<int32>(elements.size())), container.value);
            container.value.kind = Reflection::ValueKind::Array;
            properties.push_back(container);
            for (usize index = 0; index < elements.size(); ++index)
            {
                EditorPropertyAbi entry;
                texts.push_back(name + "[" + std::to_string(index) + "]");
                entry.name = EditorTextAbi(texts.back());
                entry.declaredKind = GetEditorValueKind(elementKind, managed);
                if (!referenceType.empty())
                {
                    texts.push_back(referenceType);
                    entry.referenceType = EditorTextAbi(texts.back());
                }
                texts.push_back(elements[index]);
                entry.value.kind = Reflection::ValueKind::String;
                EditorTextAbi text(texts.back());
                std::memcpy(entry.value.payload, &text, sizeof(text));
                properties.push_back(entry);
            }
        };

        //生成托管宿主字段快照
        if (host)
        {
            EditorPropertyAbi enabled;
            enabled.name = EditorTextAbi("enabled");
            enabled.declaredKind = Reflection::ValueKind::Bool;
            texts.emplace_back();
            EncodeEditorValue(Reflection::Value(host->GetEnabled()), enabled.value, texts.back());
            properties.push_back(enabled);
            for (const auto& field : host->GetManagedFields())
            {
                if (!field.inspectorVisible) continue;
                if (field.kind == Reflection::FieldKind::Array)
                {
                    std::string elementType = field.typeName.substr(field.typeName.find('<') + 1);
                    elementType.pop_back();
                    auto elementKind = Script::GetManagedFieldKind(elementType);
                    std::string reference = elementKind == Reflection::FieldKind::ObjectRef
                        ? elementType.substr(4, elementType.size() - 5) : elementType == "EnsId" ? "EnsId" : "";
                    appendArray(field.name, elementKind, reference, field.value, false, true);
                    continue;
                }
                Reflection::ValueKind kind = GetEditorValueKind(field.kind, true);
                if (kind == Reflection::ValueKind::Empty) continue;
                EditorPropertyAbi entry;
                entry.name = EditorTextAbi(field.name);
                entry.declaredKind = kind;
                entry.typeName = EditorTextAbi(field.typeName);
                if (field.kind == Reflection::FieldKind::ObjectRef)
                {
                    texts.emplace_back(field.typeName);
                    std::string& reference = texts.back();
                    if (reference.starts_with("Ref<") && reference.ends_with(">")) reference = reference.substr(4, reference.size() - 5);
                    entry.referenceType = EditorTextAbi(reference);
                }
                if (field.kind == Reflection::FieldKind::EnsId) entry.referenceType = EditorTextAbi("EnsId");
                //传递原始文本，由托管快照在文本或声明类型变化时解析
                entry.value.kind = Reflection::ValueKind::String;
                texts.emplace_back(field.value);
                EditorTextAbi text(texts.back());
                std::memcpy(entry.value.payload, &text, sizeof(text));
                properties.push_back(entry);
            }
        }
        else
        {
            //直接读取原生类型化字段
            for (const auto* field : fields)
            {
                if (field->kind == Reflection::FieldKind::Array)
                {
                    appendArray(field->name, field->elementKind, field->elementKind == Reflection::FieldKind::EnsId
                        ? "EnsId" : field->objectRefTypeName ? field->objectRefTypeName : "",
                        field->GetValueAsString(component), field->fixedSize, false);
                    continue;
                }
                //引用列表展成一条容器条目加每个槽位一条元素条目。槽位数取字段自己报的真实长度：
                //列表文本分不出"0 个槽位"与"1 个空槽位"，两者都是空串
                if (field->kind == Reflection::FieldKind::ObjectRefList)
                {
                    int32 slotCount = field->GetListSize(component);
                    List<std::string> keys = ReadReferenceKeys(field, component);

                    EditorPropertyAbi container;
                    container.name = EditorTextAbi(field->name);
                    container.declaredKind = Reflection::ValueKind::Array;
                    if (field->objectRefTypeName) container.referenceType = EditorTextAbi(field->objectRefTypeName);
                    WriteEditorPayload<int32>(Reflection::Value(slotCount), container.value);
                    container.value.kind = Reflection::ValueKind::Array;
                    properties.push_back(container);

                    for (int32 slot = 0; slot < slotCount; ++slot)
                    {
                        EditorPropertyAbi element;
                        texts.emplace_back(std::string(field->name) + "[" + std::to_string(slot) + "]");
                        element.name = EditorTextAbi(texts.back());
                        element.declaredKind = Reflection::ValueKind::StringId;
                        if (field->objectRefTypeName) element.referenceType = EditorTextAbi(field->objectRefTypeName);
                        texts.emplace_back();
                        EncodeEditorValue(Reflection::Value(StringId(keys[static_cast<usize>(slot)])), element.value, texts.back());
                        properties.push_back(element);
                    }
                    continue;
                }

                Reflection::ValueKind kind = GetEditorValueKind(field->kind);
                if (kind == Reflection::ValueKind::Empty) continue;
                EditorPropertyAbi entry;
                entry.name = EditorTextAbi(field->name);
                entry.declaredKind = kind;
                if (field->typeName) entry.typeName = EditorTextAbi(field->typeName);
                if (field->kind == Reflection::FieldKind::EnsId) entry.referenceType = EditorTextAbi("EnsId");
                else if (field->kind == Reflection::FieldKind::ObjectRef && field->objectRefTypeName)
                    entry.referenceType = EditorTextAbi(field->objectRefTypeName);
                Reflection::Value value = field->kind == Reflection::FieldKind::ObjectRef
                    ? Reflection::Value(field->GetValueAsString(component)) : field->GetValue(component);
                texts.emplace_back();
                EncodeEditorValue(value, entry.value, texts.back());
                if (field->kind == Reflection::FieldKind::ObjectRef) entry.value.kind = kind;
                else if (entry.value.kind != kind) { entry.value.kind = kind; entry.value.status = S::TypeMismatch; }
                properties.push_back(entry);
            }
        }
        output->stableId = EditorTextAbi(component->GetInstanceId().GetPath());
        output->properties = properties.data();
        output->count = static_cast<int32>(properties.size());
        output->generation = Reflection::GetRegistryGeneration();
        return S::Ok;
    }

    //按字段名和精确值类型执行业务写入
    ScriptInterop::InteropStatus ORBEDEN_NATIVE_CALL SetComponentProperty(void* context, int32 objectId,
        const uint8* name, int32 length, const EditorValueAbi* input)
    {
        using S = ScriptInterop::InteropStatus;
        Component* component = FindEditorComponent(context, objectId);
        if (!component) return S::NotFound;
        if (prefabBridge && !prefabBridge->CanModifyPrefab(component->GetEnsId(), component->Is(Transform::StaticType()) ? 0 : 2)) return S::InvocationFailed;
        if (!input || !name || length <= 0) return S::InvalidArgument;
        Reflection::Value value;
        if (!DecodeEditorValue(*input, value)) return S::TypeMismatch;
        std::string fieldName = ReadUtf8(name, length);
        std::string arrayName;
        int32 arrayIndex = -1;
        bool arrayElement = ParseListElementName(fieldName, arrayName, arrayIndex);
        //数组的结构编辑与元素编辑共用一次文本提交，业务通知只在成功后执行。
        auto editArray = [&](List<std::string>& elements, Reflection::FieldKind elementKind, bool fixedSize, bool managed)
        {
            if (!arrayElement)
            {
                int32 count = 0;
                if (input->kind != Reflection::ValueKind::Array || !value.TryGet(count) || count < 0
                    || (fixedSize && static_cast<usize>(count) != elements.size())) return false;
                std::string initial;
                using F = Reflection::FieldKind;
                switch (elementKind)
                {
                case F::Bool: initial = "false"; break;
                case F::Int32: case F::UInt32: case F::UInt64: case F::Float32: initial = "0"; break;
                case F::Vector3: initial = "0 0 0"; break;
                case F::Color: initial = "0 0 0 0"; break;
                case F::Quaternion: initial = "0 0 0 1"; break;
                case F::EnsId: initial = managed ? "" : "0:0"; break;
                default: break;
                }
                elements.resize(static_cast<usize>(count), initial);
                return true;
            }
            if (arrayIndex < 0 || static_cast<usize>(arrayIndex) >= elements.size()
                || input->kind != GetEditorValueKind(elementKind, managed)) return false;
            elements[static_cast<usize>(arrayIndex)] = value.ToString();
            return true;
        };
        if (Script* host = AsManagedScriptHost(component))
        {
            if (fieldName == "enabled")
            {
                bool enabled;
                if (!value.TryGet(enabled)) return S::TypeMismatch;
                host->SetEnabled(enabled);
                return S::Ok;
            }
            for (const auto& field : host->GetManagedFields())
            {
                if (field.kind == Reflection::FieldKind::Array && (arrayElement ? arrayName : fieldName) == field.name && field.inspectorVisible)
                {
                    std::string elementType = field.typeName.substr(field.typeName.find('<') + 1);
                    elementType.pop_back();
                    List<std::string> elements;
                    if (!Reflection::ParseArrayValues(field.value, elements)
                        || !editArray(elements, Script::GetManagedFieldKind(elementType), false, true)) return S::TypeMismatch;
                    return host->SetManagedFieldValue(field.name, Reflection::FormatArrayValues(elements)) ? S::Ok : S::InvocationFailed;
                }
                if (field.name != fieldName || !field.inspectorVisible) continue;
                if (GetEditorValueKind(field.kind, true) != input->kind) return S::TypeMismatch;
                return host->SetManagedFieldValue(fieldName, value.ToString()) ? S::Ok : S::InvocationFailed;
            }
            return S::NotFound;
        }
        //引用列表：整份槽位 Key 文本读改写。"字段名"改槽位数（Array 值就是个数），"字段名[下标]"写单个槽位
        std::string elementFieldName;
        int32 elementIndex = -1;
        bool hasElementName = ParseListElementName(fieldName, elementFieldName, elementIndex);
        for (const auto* field : GetEditorComponentTypeFacts(component->GetType()).fields)
        {
            if (field->kind == Reflection::FieldKind::Array && (arrayElement ? arrayName : fieldName) == field->name)
            {
                List<std::string> elements;
                if (!Reflection::ParseArrayValues(field->GetValueAsString(component), elements)
                    || !editArray(elements, field->elementKind, field->fixedSize, false)) return S::TypeMismatch;
                return field->SetValueFromString(component, Reflection::FormatArrayValues(elements)) ? S::Ok : S::InvocationFailed;
            }
            if (field->kind != Reflection::FieldKind::ObjectRefList) continue;

            bool resize = fieldName == field->name && input->kind == Reflection::ValueKind::Array;
            bool writeElement = hasElementName && elementFieldName == field->name
                && input->kind == Reflection::ValueKind::StringId;
            if (!resize && !writeElement) continue;

            List<std::string> keys = ReadReferenceKeys(field, component);
            if (resize)
            {
                int32 count = 0;
                if (!value.TryGet(count) || count < 0) return S::TypeMismatch;
                keys.resize(static_cast<usize>(count));
            }
            else
            {
                //越界只报找不到：槽位的增加由改长度那条路径负责，这里不偷偷加长
                if (elementIndex >= static_cast<int32>(keys.size())) return S::NotFound;
                keys[static_cast<usize>(elementIndex)] = value.ToString();
            }
            return WriteReferenceKeys(field, component, keys) ? S::Ok : S::InvocationFailed;
        }
        for (const auto* field : GetEditorComponentTypeFacts(component->GetType()).fields)
        {
            if (fieldName != field->name) continue;
            if (GetEditorValueKind(field->kind) != input->kind) return S::TypeMismatch;
            bool written = field->kind == Reflection::FieldKind::ObjectRef
                ? field->SetValueFromString(component, value.ToString()) : field->SetValue(component, value);
            return written ? S::Ok : S::InvocationFailed;
        }
        return S::NotFound;
    }

    //读取字段注册代次以刷新托管类型菜单
    uint32 ORBEDEN_NATIVE_CALL GetEditorRegistryGeneration(void*)
    {
        return Reflection::GetRegistryGeneration();
    }

    int32 ORBEDEN_NATIVE_CALL GetManagedComponentCount(void* context, uint32 ensId, uint32 ensVersion)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        Ens* ens = editor ? editor->GetWorld().GetEns({ ensId, ensVersion }) : nullptr;
        return ens ? static_cast<int32>(ens->GetComponents().size()) : 0;
    }

    int32 ORBEDEN_NATIVE_CALL GetManagedComponentObjectId(void* context, uint32 ensId, uint32 ensVersion, int32 index)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        Ens* ens = editor ? editor->GetWorld().GetEns({ ensId, ensVersion }) : nullptr;
        if (!ens || index < 0 || index >= static_cast<int32>(ens->GetComponents().size())) return 0;

        Component* component = ens->GetComponents()[index];
        return component ? component->GetObjectId() : 0;
    }

    int32 ORBEDEN_NATIVE_CALL GetManagedComponentTypeName(void* context, int32 objectId, uint8* buffer, int32 bufferSize)
    {
        Component* component = FindEditorComponent(context, objectId);
        Script* host = AsManagedScriptHost(component);
        if (host)
        {
            const std::string& typeName = host->GetManagedTypeName();
            return CopyUtf8(typeName.empty() ? std::string("Missing Script") : typeName, buffer, bufferSize);
        }
        return component ? CopyUtf8(component->GetType()->GetName(), buffer, bufferSize) : 0;
    }

    int32 ORBEDEN_NATIVE_CALL GetManagedComponentDomain(void* context, int32 objectId)
    {
        return AsManagedScriptHost(FindEditorComponent(context, objectId)) ? 1 : 0;
    }

    //枚举符合声明类型的存活 Object 引用
    int32 ORBEDEN_NATIVE_CALL GetManagedReferenceObjects(void* context, const uint8* name, int32 length, uint8* buffer, int32 capacity)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor) return 0;
        std::string requested = ReadUtf8(name, length);
        if (requested.starts_with("Orbeden.")) requested.erase(0, 8);
        Type* expected = Object::FindType(requested);
        std::string result;
        for (TypeRuntimeId index = 0; index < Object::GetTypeCount(); ++index)
        {
            Type* type = Object::FindType(index);
            if (!type) continue;
            type->ForEachLiveObject([&](Object* object)
            {
                if (object->GetWorld() && object->GetWorld() != &editor->GetWorld()) return;
                Component* component = object->Cast<Component>();
                Script* host = AsManagedScriptHost(component);
                if (expected ? !object->Is(expected) : !host) return;
                Ens* ens = object->Cast<Ens>();
                if (!ens && component) ens = component->GetEns();
                if (ens && editor->GetEditorScene().IsTemporaryEns(ens->GetId())) return;
                const std::string& key = object->GetInstanceId().GetPath();
                std::string typeName = host ? host->GetManagedTypeName() : type->GetName();
                std::string label = ens ? ens->GetName() + " / " + typeName : key;
                EnsId owner = ens ? ens->GetId() : EnsId();
                result += std::to_string(object->GetObjectId()) + '\0' + key + '\0' + label + '\0'
                    + typeName + '\0' + std::to_string(owner.id) + '\0' + std::to_string(owner.version) + '\0';
            });
        }
        return CopyUtf8(result, buffer, capacity);
    }

    //读取场景引用的显示名称
    int32 ORBEDEN_NATIVE_CALL GetManagedReferenceLabel(void* context, const uint8* key, int32 length, uint8* buffer, int32 capacity)
    {
        Object* object = Object::FindObject(StringId(ReadUtf8(key, length)));
        if (!object) return 0;
        if (Ens* ens = object->Cast<Ens>()) return CopyUtf8(ens->GetName(), buffer, capacity);
        Component* component = object->Cast<Component>();
        if (!component || !component->GetEns())
        {
            const std::string& objectKey = object->GetInstanceId().GetPath();
            //显示存活的程序生成对象
            if (Object::IsRuntimeInstancePath(objectKey))
                return CopyUtf8(objectKey, buffer, capacity);
            std::string sourceKey = ResourceManager::GetSourceKey(objectKey);
            if (!FileSystem::Exist(PathDefines::GetContentFilePath(sourceKey))
                && !FileSystem::Exist(CookedAssetSerializer::GetBlobPath(objectKey))
                && AssetPipeline::SelectImporter(sourceKey) != AssetImporter::Glsl) return 0;
            return CopyUtf8(objectKey, buffer, capacity);
        }
        return CopyUtf8(component->GetEns()->GetName(), buffer, capacity);
    }

    //读取层级缓存的内容与结构序号
    void ORBEDEN_NATIVE_CALL GetManagedWorldEnsState(void* context, uint64* content, uint64* hierarchy)
    {
        World& world = static_cast<EditorSystem*>(context)->GetWorld();
        *content = world.GetContentRevision();
        *hierarchy = world.GetHierarchyRevision();
    }

    //读取视口节点状态，仅在改名后复制名称
    int32 ORBEDEN_NATIVE_CALL ReadManagedEnsHeader(void* context, EnsId id, uint64* revision,
        uint8* state, uint8* buffer, int32 capacity)
    {
        World& world = static_cast<EditorSystem*>(context)->GetWorld();
        Ens* ens = world.GetEns(id);
        *state = 0;
        if (!ens)
        {
            return -1;
        }

        Ens* parent = world.GetParent(id);
        *state = static_cast<uint8>(8 | (ens->GetWorldActive() ? 1 : 0) | (ens->GetEditorSelectable() ? 2 : 0)
            | (!parent || parent->GetWorldEditorSelectable() ? 4 : 0));
        if (*revision == ens->GetNameRevision())
        {
            return -1;
        }

        int32 length = CopyUtf8(ens->GetName(), buffer, capacity);
        if (length <= capacity)
        {
            *revision = ens->GetNameRevision();
        }
        return length;
    }

    //枚举当前 World 中可编辑的 Ens
    int32 ORBEDEN_NATIVE_CALL GetManagedWorldEns(void* context, EnsId* buffer, int32 capacity)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor) return 0;
        World& world = editor->GetWorld();
        editor->GetEditorScene().PruneSelection(world);
        int32 count = 0;
        List<EnsId> pending;
        world.ForEachEns([&](Ens& ens)
        {
            if (!ens.GetParent()) pending.push_back(ens.GetId());
        });
        std::reverse(pending.begin(), pending.end());
        while (!pending.empty())
        {
            EnsId id = pending.back();
            pending.pop_back();
            if (editor->GetEditorScene().IsTemporaryEns(id)) continue;
            if (buffer && count < capacity) buffer[count] = id;
            ++count;
            for (EnsId child = world.GetTransform(id)->lastChild; !child.IsNull(); child = world.GetTransform(child)->prev)
            {
                pending.push_back(child);
            }
        }
        return count;
    }

    //选择、切换或清空层级对象选择
    void ORBEDEN_NATIVE_CALL SelectManagedEns(void* context, EnsId ens, uint8 toggle)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor) return;
        if (ens.IsNull()) editor->GetEditorScene().ClearSelection();
        else if (editor->GetWorld().IsAlive(ens) && !editor->GetEditorScene().IsTemporaryEns(ens))
        {
            if (toggle) editor->GetEditorScene().ToggleEns(ens);
            else editor->GetEditorScene().SelectEns(ens);
        }
    }

    //把编辑器相机聚焦到指定 Ens
    void ORBEDEN_NATIVE_CALL FocusManagedEns(void* context, EnsId ens)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || !editor->GetWorld().IsAlive(ens)) return;
        editor->GetEditorScene().FocusEns(editor->GetWorld(), ens);
        //相机在面板绘制阶段才被改，当帧已经渲染完，必须自己催下一帧
        editor->RequestRepaint();
    }

    //移动节点并按需保持世界变换
    uint8 ORBEDEN_NATIVE_CALL MoveManagedEns(void* context, EnsId child, EnsId parent, EnsId before, uint8 preserveWorld)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        if (!editor || editor->IsPlaying()) return 0;
        if (prefabBridge && (!prefabBridge->CanModifyPrefab(child, 3) || !prefabBridge->CanModifyPrefab(parent, 2))) return 0;
        bool moved = editor->GetEditorScene().MoveEns(editor->GetWorld(), child, parent, before, preserveWorld != 0);
        if (moved) editor->RequestRepaint();
        return moved ? 1 : 0;
    }

    //匹配组件的声明类型或查询类型是否派生自 Component
    uint8 ORBEDEN_NATIVE_CALL MatchManagedComponentType(void* context, int32 objectId, const uint8* name, int32 length)
    {
        std::string requested = ReadUtf8(name, length);
        if (requested.starts_with("Orbeden.")) requested.erase(0, 8);
        Component* component = objectId != 0 ? FindEditorComponent(context, objectId) : nullptr;
        Type* type = objectId == 0 ? Object::FindType(requested) : component ? component->GetType() : nullptr;
        std::string target = objectId == 0 ? "Component" : requested;
        //沿缓存下来的继承链找名字，不再每次去跳一遍 GetBaseType()
        const List<std::string>& chain = GetEditorComponentTypeFacts(type).chain;
        return std::find(chain.begin(), chain.end(), target) != chain.end() ? 1 : 0;
    }

    //写入托管宿主的序列化字段
    uint8 ORBEDEN_NATIVE_CALL SetManagedScriptField(void* context,
        int32 objectId,
        const uint8* name,
        int32 nameLength,
        const uint8* typeName,
        int32 typeNameLength,
        const uint8* value,
        int32 valueLength,
        uint8 inspectorVisible)
    {
        Script* host = AsManagedScriptHost(FindEditorComponent(context, objectId));
        if (!host || (prefabBridge && !prefabBridge->CanModifyPrefab(host->GetEnsId(), 2))) return 0;
        std::string fieldType = ReadUtf8(typeName, typeNameLength);
        return host->SetManagedField(
            ReadUtf8(name, nameLength),
            fieldType,
            Script::GetManagedFieldKind(fieldType),
            ReadUtf8(value, valueLength),
            inspectorVisible != 0) ? 1 : 0;
    }

    //按类型注册顺序枚举可创建的原生组件类型。
    List<Type*> GetAddableNativeComponentTypes()
    {
        List<Type*> types;
        for (TypeRuntimeId typeRuntimeId = 0; typeRuntimeId < Object::GetTypeCount(); ++typeRuntimeId)
        {
            Type* type = Object::FindType(typeRuntimeId);
            if (!type || type == Component::StaticType() || type == Transform::StaticType() || type == Script::StaticType()) continue;
            if (type->Is(Component::StaticType()) && type->CanCreateObject()) types.push_back(type);
        }
        return types;
    }

    int32 ORBEDEN_NATIVE_CALL GetManagedAddableComponentTypeCount(void*)
    {
        return static_cast<int32>(GetAddableNativeComponentTypes().size());
    }

    int32 ORBEDEN_NATIVE_CALL GetManagedAddableComponentTypeName(void*, int32 index, uint8* buffer, int32 bufferSize)
    {
        List<Type*> types = GetAddableNativeComponentTypes();
        if (index < 0 || index >= static_cast<int32>(types.size())) return 0;
        return CopyUtf8(types[index]->GetName(), buffer, bufferSize);
    }

    int32 ORBEDEN_NATIVE_CALL AddManagedNativeComponent(void* context,
        uint32 ensId,
        uint32 ensVersion,
        const uint8* typeName,
        int32 typeNameLength,
        uint8 isManaged)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        Ens* ens = editor ? editor->GetWorld().GetEns({ ensId, ensVersion }) : nullptr;
        if (!ens || (prefabBridge && !prefabBridge->CanModifyPrefab(ens->GetId(), 2))) return 0;

        std::string requestedType = ReadUtf8(typeName, typeNameLength);
        Type* type = Object::FindType(requestedType);
        Component* component = nullptr;
        if (!isManaged && type && type != Script::StaticType()
            && type->Is(Component::StaticType()) && type->CanCreateObject())
        {
            component = ens->AddComponentInstance(type);
        }
        else if (isManaged)
        {
            Component* createdHost = ens->AddComponentInstance(Script::StaticType());
            Script* host = createdHost ? createdHost->Cast<Script>() : nullptr;
            if (host && host->SetManagedTypeName(requestedType)) component = host;
            else if (host) ens->RemoveComponent(host);
        }
        return component ? component->GetObjectId() : 0;
    }

    uint8 ORBEDEN_NATIVE_CALL RemoveManagedNativeComponent(void* context, int32 objectId)
    {
        Component* component = FindEditorComponent(context, objectId);
        if (!component || component->GetType() == Transform::StaticType()) return 0;
        Ens* ens = component->GetEns();
        return ens && (!prefabBridge || prefabBridge->CanModifyPrefab(ens->GetId(), 2)) && ens->RemoveComponent(component) ? 1 : 0;
    }

    int32 ORBEDEN_NATIVE_CALL CaptureManagedComponent(void* context, int32 objectId, uint8* buffer, int32 size)
    {
        return CopyUtf8(WorldSerializer::CaptureComponent(FindEditorComponent(context, objectId)), buffer, size);
    }

    //把组件移到指定的挂载位置；越界由原生侧夹紧。
    uint8 ORBEDEN_NATIVE_CALL MoveManagedComponent(void* context, int32 objectId, int32 index)
    {
        Component* component = FindEditorComponent(context, objectId);
        Ens* ens = component ? component->GetEns() : nullptr;
        if (!ens || (prefabBridge && !prefabBridge->CanModifyPrefab(ens->GetId(), 2))) return 0;
        return ens->MoveComponent(component, index) ? 1 : 0;
    }

    int32 ORBEDEN_NATIVE_CALL FindManagedComponent(void* context, const uint8* key, int32 length)
    {
        Object* object = Object::FindObject(StringId(ReadUtf8(key, length)));
        Component* component = object ? FindEditorComponent(context, object->GetObjectId()) : nullptr;
        return component ? component->GetObjectId() : 0;
    }

    void* ORBEDEN_NATIVE_CALL GetEditorHostBinding(void* context, int32 objectId, void** pointer)
    {
        if (!pointer) return nullptr;
        Script* host = AsManagedScriptHost(FindEditorComponent(context, objectId));
        *pointer = host;
        if (!host) return nullptr;
        static ScriptBindApi api;
        api = ScriptBindApi::Create(host->GetWorld());
        return &api;
    }

    int32 ORBEDEN_NATIVE_CALL RestoreManagedComponent(void* context, uint32 id, uint32 version,
        const uint8* snapshot, int32 length, int32 index)
    {
        EditorSystem* editor = static_cast<EditorSystem*>(context);
        Ens* ens = editor ? editor->GetWorld().GetEns({ id, version }) : nullptr;
        if (ens && prefabBridge && !prefabBridge->CanModifyPrefab(ens->GetId(), 2)) return 0;
        Component* component = ens ? WorldSerializer::RestoreComponent(*ens, ReadUtf8(snapshot, length), index) : nullptr;
        return component ? component->GetObjectId() : 0;
    }

    //注销项目程序集的面板
    void ORBEDEN_NATIVE_CALL UnregisterManagedPanel(void* context, const uint8* id, int32 length)
    {
        auto* registration = static_cast<ManagedPanelRegistrationContext*>(context);
        if (!registration || !registration->panelManager) return;
        std::string panelId = ReadUtf8(id, length);
        registration->panelManager->UnregisterPanel(panelId.c_str());
    }

    //把一个 C# Panel 注册到原生 PanelManager
    uint8 ORBEDEN_NATIVE_CALL RegisterManagedPanel(void* context,
        int32 handle,
        const uint8* id,
        int32 idLength,
        const uint8* title,
        int32 titleLength,
        uint8 defaultVisible,
        float32 defaultWidth,
        float32 defaultHeight,
        int32 defaultDock,
        float32 defaultDockRatio,
        int32 order,
        uint8 fixedWorkspace,
        uint8 showBorder)
    {
        ManagedPanelRegistrationContext* registration = static_cast<ManagedPanelRegistrationContext*>(context);
        if (!registration || !registration->editor || !registration->panelManager || handle < 0) return 0;
        if (defaultDock < static_cast<int32>(PanelDockPlacement::Center)
            || defaultDock > static_cast<int32>(PanelDockPlacement::Floating))
        {
            Log::Error("Managed Panel registration failed: invalid default dock placement.");
            return 0;
        }

        EditorPanelInfo info;
        info.id = ReadUtf8(id, idLength);
        info.title = ReadUtf8(title, titleLength);
        info.defaultVisible = defaultVisible != 0;
        info.defaultSize = { defaultWidth, defaultHeight };
        info.defaultDock = static_cast<PanelDockPlacement>(defaultDock);
        info.defaultDockRatio = defaultDockRatio;
        info.order = order;
        info.showBorder = showBorder != 0;
        info.fixedWorkspace = fixedWorkspace != 0;
        return registration->panelManager->RegisterPanel(
            std::make_unique<ManagedPanelAdapter>(*registration->editor, std::move(info), handle)) ? 1 : 0;
    }

    //读取日志保留窗口的序号范围
    int32 ORBEDEN_NATIVE_CALL EditorLogGetRange(int64* oldestRevision, int64* newestRevision)
    {
        int64 oldest = 0;
        int64 newest = 0;
        int32 count = Log::GetRange(oldest, newest);
        if (oldestRevision) *oldestRevision = oldest;
        if (newestRevision) *newestRevision = newest;
        return count;
    }

    //按序号取出一条日志
    int32 ORBEDEN_NATIVE_CALL EditorLogCopyEntry(int64 revision, uint8* text, int32 capacity, int32* level, int64* timestampMilliseconds)
    {
        LogLevel value = LogLevel::Info;
        int64 timestamp = 0;
        int32 length = Log::CopyEntry(revision, reinterpret_cast<char*>(text), capacity, value, timestamp);
        if (level) *level = static_cast<int32>(value);
        if (timestampMilliseconds) *timestampMilliseconds = timestamp;
        return length;
    }

    //统计保留窗口内各级别的条数
    void ORBEDEN_NATIVE_CALL EditorLogGetCounts(int32* counts)
    {
        if (!counts) return;
        Log::GetCounts(counts);
    }

    //接收托管侧日志，托管侧已经输出过控制台，这里只入保留窗口
    void ORBEDEN_NATIVE_CALL EditorLogAppend(int32 level, const uint8* text, int32 length)
    {
        Log::Append(static_cast<LogLevel>(level), ReadUtf8(text, length).c_str());
    }

    //清空日志保留窗口
    void ORBEDEN_NATIVE_CALL EditorLogClear()
    {
        Log::Clear();
    }

    //读取普通网格的 CPU 动态合批开关
    uint8 ORBEDEN_NATIVE_CALL GetManagedMeshDynamicBatching()
    {
        const RenderSystem* renderSystem = RenderSystem::Current();
        return !renderSystem || renderSystem->IsMeshDynamicBatchingEnabled() ? 1 : 0;
    }

    //切换普通网格的 CPU 动态合批
    void ORBEDEN_NATIVE_CALL SetManagedMeshDynamicBatching(uint8 value)
    {
        if (RenderSystem* renderSystem = RenderSystem::Current())
            renderSystem->SetMeshDynamicBatchingEnabled(value != 0);
    }

    //通过 FileSystem 写入并校验 UTF-8 帧分析文本
    uint8 ORBEDEN_NATIVE_CALL EditorProfilerExportFrameText(const uint8* path, int32 pathLength,
        const uint8* text, int32 textLength)
    {
        if (!path || pathLength <= 0 || !text || textLength <= 0) return 0;
        try
        {
            std::string filePath = ReadUtf8(path, pathLength);
            std::string content = ReadUtf8(text, textLength);
            FileSystem::WriteObject(filePath, content.data(), content.size());
            return FileSystem::LoadText(filePath) == content ? 1 : 0;
        }
        catch (const std::exception& exception)
        {
            Log::Error((std::string("Profiler frame export failed: ") + exception.what()).c_str());
            return 0;
        }
    }

    //切换性能采样采集状态
    void ORBEDEN_NATIVE_CALL EditorProfilerSetCapturing(uint8 value)
    {
        Profiler::SetCapturing(value != 0);
    }

    //判断是否正在按帧采集
    uint8 ORBEDEN_NATIVE_CALL EditorProfilerIsCapturing()
    {
        return Profiler::IsCapturing() ? 1 : 0;
    }

    //拷贝原始帧的 GPU 检查点区间
    int32 ORBEDEN_NATIVE_CALL EditorProfilerCopyGpuEvents(int64 frameIndex, ProfileGpuEvent* output, int32 capacity)
    {
        return Profiler::CopyFrameGpuEvents(frameIndex, output, capacity);
    }

    //清空帧历史
    void ORBEDEN_NATIVE_CALL EditorProfilerClearFrames()
    {
        Profiler::ClearFrames();
    }

    //读取帧历史的帧序号范围
    int32 ORBEDEN_NATIVE_CALL EditorProfilerGetFrameRange(int64* oldestFrame, int64* newestFrame)
    {
        int64 oldest = 0;
        int64 newest = 0;
        int32 count = Profiler::GetFrameRange(oldest, newest);
        if (oldestFrame) *oldestFrame = oldest;
        if (newestFrame) *newestFrame = newest;
        return count;
    }

    //拷贝帧摘要
    int32 ORBEDEN_NATIVE_CALL EditorProfilerCopyFrameSummaries(ProfileFrameSummary* output, int32 capacity)
    {
        return Profiler::CopyFrameSummaries(output, capacity);
    }

    //拷贝指定帧的采样事件
    int32 ORBEDEN_NATIVE_CALL EditorProfilerCopyFrameEvents(int64 frameIndex, ProfileEvent* output, int32 capacity)
    {
        return Profiler::CopyFrameEvents(frameIndex, output, capacity);
    }

    //读取名字驻留表的条数
    int32 ORBEDEN_NATIVE_CALL EditorProfilerGetNameCount()
    {
        return Profiler::GetNameCount();
    }

    //按编号拷贝采样名
    int32 ORBEDEN_NATIVE_CALL EditorProfilerCopyName(int32 nameId, uint8* text, int32 capacity)
    {
        return Profiler::CopyName(nameId, reinterpret_cast<char*>(text), capacity);
    }

    //指定按键是否按住；键号取 ImGuiKey。
    uint8 ORBEDEN_NATIVE_CALL EditorInputIsKeyDown(int32 key)
    {
        if (key < 0 || key >= ImGuiKey_NamedKey_COUNT) return 0;
        return ImGui::IsKeyDown(static_cast<ImGuiKey>(key)) ? 1 : 0;
    }

    //指定按键这一帧是否按下；键号取 ImGuiKey。
    uint8 ORBEDEN_NATIVE_CALL EditorInputIsKeyPressed(int32 key)
    {
        if (key < 0 || key >= ImGuiKey_NamedKey_COUNT) return 0;
        return ImGui::IsKeyPressed(static_cast<ImGuiKey>(key)) ? 1 : 0;
    }
}

bool ManagedEditorBridge::Initialize(EditorClrHost& host,
    EditorSystem& editor,
    EditorGUI& editorGUI,
    PanelManager& panelManager,
    const EditorGizmoApi& gizmoApi,
    const std::string& executablePath)
{
    if (initialized) return true;
    if (!host.IsInitialized())
    {
        Log::Warning("ManagedEditorBridge initialize skipped: EditorClrHost is not initialized.");
        return false;
    }

    std::filesystem::path managedDirectory = ExecutablePath::GetDirectory(executablePath) / "Managed";
    std::string editorAssemblyPath = InteropText::PathToUtf8((managedDirectory / "Orbeden.Editor.dll").lexically_normal());

    //绑定托管入口并注册面板
    clrHost = &host;
    ManagedInitializeEditorFn initializeEditor = nullptr;
    ManagedGetInitializationErrorFn getInitializationError = nullptr;
    if (!clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorInitializeMethod,
        reinterpret_cast<void**>(&initializeEditor))
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorDrawPanelMethod, &DrawPanelFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorSetPanelVisibleMethod, &SetPanelVisibleFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorInitializeScriptRuntimeMethod, &InitializeScriptRuntimeFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorShutdownScriptRuntimeMethod, &ShutdownScriptRuntimeFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorLoadScriptAssemblyMethod, &LoadScriptAssemblyFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorUpdateScriptRuntimeMethod, &UpdateScriptRuntimeFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorAdvanceCoScriptRuntimeMethod, &AdvanceCoScriptRuntimeFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorFixedUpdateScriptRuntimeMethod, &FixedUpdateScriptRuntimeFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorLateUpdateScriptRuntimeMethod, &LateUpdateScriptRuntimeFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorEnsWorldActiveChangedScriptRuntimeMethod, &EnsWorldActiveChangedScriptRuntimeFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorEnsDestroyedScriptRuntimeMethod, &EnsDestroyedScriptRuntimeFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorDrawGuiScriptRuntimeMethod, &DrawGuiScriptRuntimeFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorProcessInputScriptRuntimeMethod, &ProcessInputScriptRuntimeFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorPrepareRenderScriptRuntimeMethod, &PrepareRenderScriptRuntimeFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorLoadGameAssemblyMethod, &LoadGameAssemblyFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorAttachGameAssemblyMethod, &AttachGameAssemblyFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorUnloadGameAssemblyMethod, &UnloadGameAssemblyFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorDrawSceneGizmosMethod, &DrawSceneGizmosFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorPickSceneMethod, &PickSceneFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorDrawStatusBarMethod, &DrawStatusBarFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorDrawProgressOverlayMethod, &DrawProgressOverlayFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorPublishGameAotMethod, &PublishGameAotFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, "RevealSelectedEns", &RevealSelectedEnsFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, "ProcessWorldFile", &ProcessWorldFileFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, "CanModifyPrefab", &CanModifyPrefabFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorSaveProjectStateMethod, &SaveProjectStateFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorUndoMethod, &UndoFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorRedoMethod, &RedoFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorRequestRenameSelectedMethod, &RequestRenameSelectedFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorRequestDeleteSelectedMethod, &RequestDeleteSelectedFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorRequestReimportSelectedMethod, &RequestReimportSelectedFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorRequestReimportAllMethod, &RequestReimportAllFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorReadAssetImportSettingsMethod, &ReadAssetImportSettingsFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorRequestCopySelectedMethod, &RequestCopySelectedFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorRequestPasteSelectedMethod, &RequestPasteSelectedFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorRequestToggleActiveSelectedMethod, &RequestToggleActiveSelectedFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorRequestScriptBuildMethod, &RequestScriptBuildFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, "ReportRefreshProgress", &ReportRefreshProgressFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, "UpdateScriptBuild", &UpdateScriptBuildFunction)
        || !clrHost->BindFunction(editorAssemblyPath, EditorTypeName, EditorGetInitializationErrorMethod, reinterpret_cast<void**>(&getInitializationError)))
    {
        Log::Warning("ManagedEditorBridge initialize failed: managed entry binding failed.");
        Shutdown();
        return false;
    }

    //初始化托管运行时和面板元数据
    OrbedenEngineNativeApi engineApi = OrbedenEngineNativeApi::Create();
    static ManagedPanelRegistrationContext panelContext;
    panelContext = { &editor, &panelManager };
    EditorManagedApi editorApi;
    editorApi.engineApi = &engineApi;
    editorApi.gui = editorGUI.GetNativeApi();
    editorApi.gui.gameViewContext = &editor;
    editorApi.gui.drawGameView = reinterpret_cast<void*>(&EditorGuiDrawGameView);
    editorApi.application.context = &editor;
    editorApi.application.requestRepaint = reinterpret_cast<void*>(&RequestManagedRepaint);
    editorApi.application.isPlaying = reinterpret_cast<void*>(&IsManagedEditorPlaying);
    editorApi.application.getProjectText = reinterpret_cast<void*>(&GetManagedProjectText);
    editorApi.application.requestEditorAction = reinterpret_cast<void*>(&RequestManagedEditorAction);
    editorApi.application.getSelectedPlayerTarget = reinterpret_cast<void*>(&GetManagedPlayerTarget);
    editorApi.application.setSelectedPlayerTarget = reinterpret_cast<void*>(&SetManagedPlayerTarget);
    editorApi.application.mirrorTemplate = reinterpret_cast<void*>(&MirrorManagedTemplate);
    editorApi.application.isWorldDirty = reinterpret_cast<void*>(&IsManagedWorldDirty);
    editorApi.application.setWorldDirty = reinterpret_cast<void*>(&SetManagedWorldDirty);
    editorApi.application.requestProjectAction = reinterpret_cast<void*>(&RequestManagedProjectAction);
    editorApi.application.getWorldRenderSettings = reinterpret_cast<void*>(&GetManagedWorldRenderSettings);
    editorApi.application.setWorldRenderSettings = reinterpret_cast<void*>(&SetManagedWorldRenderSettings);
    editorApi.application.controlParticlePreview = reinterpret_cast<void*>(&ControlManagedParticlePreview);
    editorApi.application.getParticlePreviewInfo = reinterpret_cast<void*>(&GetManagedParticlePreviewInfo);
    editorApi.application.scriptBuildCompleted = reinterpret_cast<void*>(&CompleteManagedScriptBuild);
    editorApi.reimport.context = &editor;
    editorApi.reimport.getLoadedSources = reinterpret_cast<void*>(&GetLoadedSources);
    editorApi.gizmo = gizmoApi;
    editorApi.panels.context = &panelContext;
    editorApi.panels.unregisterPanel = reinterpret_cast<void*>(&UnregisterManagedPanel);
    editorApi.panels.registerPanel = reinterpret_cast<void*>(&RegisterManagedPanel);
    editorApi.assets.context = &editor;
    editorApi.assets.canModifyAssets = reinterpret_cast<void*>(&CanModifyManagedAssets);
    editorApi.assets.remapLiveReferences = reinterpret_cast<void*>(&RemapManagedLiveReferences);
    editorApi.assets.openWorld = reinterpret_cast<void*>(&OpenManagedWorld);
    editorApi.assets.getWorldKey = reinterpret_cast<void*>(&GetManagedWorldKey);
    editorApi.assets.saveWorld = reinterpret_cast<void*>(&SaveManagedWorld);
    editorApi.assets.setStartupWorld = reinterpret_cast<void*>(&SetManagedStartupWorld);
    editorApi.assets.createWorld = reinterpret_cast<void*>(&CreateManagedWorld);
    editorApi.assets.remapWorldKeys = reinterpret_cast<void*>(&RemapManagedWorldKeys);
    editorApi.assets.getProjectError = reinterpret_cast<void*>(&GetManagedProjectError);
    editorApi.assets.savePrefab = reinterpret_cast<void*>(&SaveManagedPrefab);
    editorApi.assets.instantiatePrefab = reinterpret_cast<void*>(&InstantiateManagedPrefab);
    editorApi.assets.captureEns = reinterpret_cast<void*>(&CaptureManagedEns);
    editorApi.assets.destroyEnsTree = reinterpret_cast<void*>(&DestroyManagedEnsTree);
    editorApi.assets.createEns = reinterpret_cast<void*>(&CreateManagedEns);
    editorApi.assets.reimportAsset = reinterpret_cast<void*>(&ReimportManagedAsset);
    editorApi.assets.reimportAllAssets = reinterpret_cast<void*>(&ReimportAllManagedAssets);
    editorApi.assets.loadCachedAsset = reinterpret_cast<void*>(&LoadCachedManagedAsset);
    editorApi.assets.saveMaterial = reinterpret_cast<void*>(&SaveManagedMaterial);
    editorApi.assets.remapObjectIdentities = reinterpret_cast<void*>(&RemapManagedObjectIdentities);
    editorApi.assets.changeWorldSnapshot = reinterpret_cast<void*>(&ChangeManagedWorldSnapshot);
    editorApi.components.context = &editor;
    editorApi.components.readComponentSnapshot = reinterpret_cast<void*>(&ReadComponentSnapshot);
    editorApi.components.setComponentProperty = reinterpret_cast<void*>(&SetComponentProperty);
    editorApi.components.getRegistryGeneration = reinterpret_cast<void*>(&GetEditorRegistryGeneration);
    editorApi.components.getComponentCount = reinterpret_cast<void*>(&GetManagedComponentCount);
    editorApi.components.getComponentObjectId = reinterpret_cast<void*>(&GetManagedComponentObjectId);
    editorApi.components.getComponentTypeName = reinterpret_cast<void*>(&GetManagedComponentTypeName);
    editorApi.components.getComponentDomain = reinterpret_cast<void*>(&GetManagedComponentDomain);
    editorApi.components.setManagedField = reinterpret_cast<void*>(&SetManagedScriptField);
    editorApi.components.getAddableTypeCount = reinterpret_cast<void*>(&GetManagedAddableComponentTypeCount);
    editorApi.components.getAddableTypeName = reinterpret_cast<void*>(&GetManagedAddableComponentTypeName);
    editorApi.components.addComponent = reinterpret_cast<void*>(&AddManagedNativeComponent);
    editorApi.components.removeComponent = reinterpret_cast<void*>(&RemoveManagedNativeComponent);
    editorApi.components.captureComponent = reinterpret_cast<void*>(&CaptureManagedComponent);
    editorApi.components.restoreComponent = reinterpret_cast<void*>(&RestoreManagedComponent);
    editorApi.components.findComponent = reinterpret_cast<void*>(&FindManagedComponent);
    editorApi.components.getHostBinding = reinterpret_cast<void*>(&GetEditorHostBinding);
    editorApi.components.getWorldEns = reinterpret_cast<void*>(&GetManagedWorldEns);
    editorApi.components.selectEns = reinterpret_cast<void*>(&SelectManagedEns);
    editorApi.components.moveEns = reinterpret_cast<void*>(&MoveManagedEns);
    editorApi.components.matchComponentType = reinterpret_cast<void*>(&MatchManagedComponentType);
    editorApi.components.getReferenceObjects = reinterpret_cast<void*>(&GetManagedReferenceObjects);
    editorApi.components.getReferenceLabel = reinterpret_cast<void*>(&GetManagedReferenceLabel);
    editorApi.components.focusEns = reinterpret_cast<void*>(&FocusManagedEns);
    editorApi.components.moveComponent = reinterpret_cast<void*>(&MoveManagedComponent);
    editorApi.log.getRange = reinterpret_cast<void*>(&EditorLogGetRange);
    editorApi.log.copyEntry = reinterpret_cast<void*>(&EditorLogCopyEntry);
    editorApi.log.getCounts = reinterpret_cast<void*>(&EditorLogGetCounts);
    editorApi.log.append = reinterpret_cast<void*>(&EditorLogAppend);
    editorApi.log.clear = reinterpret_cast<void*>(&EditorLogClear);
    editorApi.profiler.setCapturing = reinterpret_cast<void*>(&EditorProfilerSetCapturing);
    editorApi.profiler.isCapturing = reinterpret_cast<void*>(&EditorProfilerIsCapturing);
    editorApi.profiler.clearFrames = reinterpret_cast<void*>(&EditorProfilerClearFrames);
    editorApi.profiler.getFrameRange = reinterpret_cast<void*>(&EditorProfilerGetFrameRange);
    editorApi.profiler.copyFrameSummaries = reinterpret_cast<void*>(&EditorProfilerCopyFrameSummaries);
    editorApi.profiler.copyFrameEvents = reinterpret_cast<void*>(&EditorProfilerCopyFrameEvents);
    editorApi.profiler.getNameCount = reinterpret_cast<void*>(&EditorProfilerGetNameCount);
    editorApi.profiler.copyName = reinterpret_cast<void*>(&EditorProfilerCopyName);
    editorApi.exportProfilerFrameText = reinterpret_cast<void*>(&EditorProfilerExportFrameText);
    editorApi.copyProfilerGpuEvents = reinterpret_cast<void*>(&EditorProfilerCopyGpuEvents);
    editorApi.getWorldEnsState = reinterpret_cast<void*>(&GetManagedWorldEnsState);
    editorApi.readEnsHeader = reinterpret_cast<void*>(&ReadManagedEnsHeader);
    editorApi.restoreEnsReferences = reinterpret_cast<void*>(&RestoreManagedEnsReferences);
    editorApi.getMeshDynamicBatching = reinterpret_cast<void*>(&GetManagedMeshDynamicBatching);
    editorApi.setMeshDynamicBatching = reinterpret_cast<void*>(&SetManagedMeshDynamicBatching);
    editorApi.input.isKeyDown = reinterpret_cast<void*>(&EditorInputIsKeyDown);
    editorApi.input.isKeyPressed = reinterpret_cast<void*>(&EditorInputIsKeyPressed);
    if (initializeEditor(&editorApi) == 0)
    {
        //托管侧没有日志通道，失败原因只能靠这个出口带回原生侧。
        int32 errorLength = 0;
        const void* errorText = getInitializationError ? getInitializationError(&errorLength) : nullptr;
        std::string reason = errorText && errorLength > 0
            ? std::string(static_cast<const char*>(errorText), static_cast<usize>(errorLength))
            : "no diagnostic was reported";
        Log::Error(("ManagedEditorBridge initialize failed: " + reason).c_str());
        Shutdown();
        return false;
    }

    initialized = true;
    prefabBridge = this;
    return true;
}

void ManagedEditorBridge::Shutdown()
{
    DrawPanelFunction = nullptr;
    SetPanelVisibleFunction = nullptr;
    DrawSceneGizmosFunction = nullptr;
    PickSceneFunction = nullptr;
    DrawStatusBarFunction = nullptr;
    DrawProgressOverlayFunction = nullptr;
    InitializeScriptRuntimeFunction = nullptr;
    ShutdownScriptRuntimeFunction = nullptr;
    LoadScriptAssemblyFunction = nullptr;
    UpdateScriptRuntimeFunction = nullptr;
    AdvanceCoScriptRuntimeFunction = nullptr;
    FixedUpdateScriptRuntimeFunction = nullptr;
    LateUpdateScriptRuntimeFunction = nullptr;
    EnsWorldActiveChangedScriptRuntimeFunction = nullptr;
    EnsDestroyedScriptRuntimeFunction = nullptr;
    DrawGuiScriptRuntimeFunction = nullptr;
    ProcessInputScriptRuntimeFunction = nullptr;
    PrepareRenderScriptRuntimeFunction = nullptr;
    LoadGameAssemblyFunction = nullptr;
    AttachGameAssemblyFunction = nullptr;
    UnloadGameAssemblyFunction = nullptr;
    PublishGameAotFunction = nullptr;
    SaveProjectStateFunction = nullptr;
    ProcessWorldFileFunction = nullptr;
    CanModifyPrefabFunction = nullptr;
    RevealSelectedEnsFunction = nullptr;
    if (prefabBridge == this) prefabBridge = nullptr;
    UndoFunction = nullptr;
    RedoFunction = nullptr;
    RequestRenameSelectedFunction = nullptr;
    RequestDeleteSelectedFunction = nullptr;
    RequestReimportSelectedFunction = nullptr;
    RequestReimportAllFunction = nullptr;
    ReadAssetImportSettingsFunction = nullptr;
    RequestCopySelectedFunction = nullptr;
    RequestPasteSelectedFunction = nullptr;
    RequestToggleActiveSelectedFunction = nullptr;
    RequestScriptBuildFunction = nullptr;
    ReportRefreshProgressFunction = nullptr;
    UpdateScriptBuildFunction = nullptr;
    initialized = false;
    clrHost = nullptr;
}

void ManagedEditorBridge::DrawPanel(int32 handle,
    EnsId selectedEns,
    const EnsId* selectedEnsList,
    int32 selectedEnsCount,
    const std::string& selectedStableIds,
    const std::string& stableId)
{
    if (!initialized || !DrawPanelFunction) return;

    ManagedDrawPanelFn drawPanel = reinterpret_cast<ManagedDrawPanelFn>(DrawPanelFunction);
    drawPanel(handle,
        selectedEns.id,
        selectedEns.version,
        selectedEnsList,
        selectedEnsCount,
        reinterpret_cast<const uint8*>(selectedStableIds.data()),
        static_cast<int32>(selectedStableIds.size()),
        reinterpret_cast<const uint8*>(stableId.data()),
        static_cast<int32>(stableId.size()));
}

void ManagedEditorBridge::SetPanelVisible(int32 handle, bool visible)
{
    if (!initialized || !SetPanelVisibleFunction) return;

    ManagedSetPanelVisibleFn setPanelVisible = reinterpret_cast<ManagedSetPanelVisibleFn>(SetPanelVisibleFunction);
    setPanelVisible(handle, visible ? 1 : 0);
}

//用编辑器托管栈提供的入口点填满脚本域表：编辑态与 Play 必须共用同一份 CoreCS，
//否则脚本运行时的静态状态会分裂（CLR 宿主按路径绑定会得到同身份的第二份程序集）。
bool ManagedEditorBridge::FillScriptRuntimeEntryPoints(ScriptEntryPoints& entryPoints) const
{
    if (!InitializeScriptRuntimeFunction || !ShutdownScriptRuntimeFunction || !LoadScriptAssemblyFunction
        || !UpdateScriptRuntimeFunction || !AdvanceCoScriptRuntimeFunction || !FixedUpdateScriptRuntimeFunction || !LateUpdateScriptRuntimeFunction
        || !EnsWorldActiveChangedScriptRuntimeFunction || !EnsDestroyedScriptRuntimeFunction
        || !DrawGuiScriptRuntimeFunction || !ProcessInputScriptRuntimeFunction || !PrepareRenderScriptRuntimeFunction)
        return false;

    entryPoints.loadAssembly = reinterpret_cast<ScriptEntryPoints::LoadAssemblyFunction>(LoadScriptAssemblyFunction);
    entryPoints.initialize = reinterpret_cast<ScriptEntryPoints::InitializeFunction>(InitializeScriptRuntimeFunction);
    entryPoints.shutdown = reinterpret_cast<ScriptEntryPoints::ShutdownFunction>(ShutdownScriptRuntimeFunction);
    entryPoints.update = reinterpret_cast<ScriptEntryPoints::UpdateFunction>(UpdateScriptRuntimeFunction);
    entryPoints.advanceCo = reinterpret_cast<ScriptEntryPoints::UpdateFunction>(AdvanceCoScriptRuntimeFunction);
    entryPoints.fixedUpdate = reinterpret_cast<ScriptEntryPoints::UpdateFunction>(FixedUpdateScriptRuntimeFunction);
    entryPoints.lateUpdate = reinterpret_cast<ScriptEntryPoints::UpdateFunction>(LateUpdateScriptRuntimeFunction);
    entryPoints.ensWorldActiveChanged = reinterpret_cast<ScriptEntryPoints::EnsWorldActiveChangedFunction>(EnsWorldActiveChangedScriptRuntimeFunction);
    entryPoints.ensDestroyed = reinterpret_cast<ScriptEntryPoints::EnsDestroyedFunction>(EnsDestroyedScriptRuntimeFunction);
    entryPoints.drawGui = reinterpret_cast<ScriptEntryPoints::DrawGuiFunction>(DrawGuiScriptRuntimeFunction);
    entryPoints.processInput = reinterpret_cast<ScriptEntryPoints::UpdateFunction>(ProcessInputScriptRuntimeFunction);
    entryPoints.prepareRender = reinterpret_cast<ScriptEntryPoints::UpdateFunction>(PrepareRenderScriptRuntimeFunction);
    return entryPoints.IsValid();
}

void ManagedEditorBridge::LoadGameAssembly(const std::string& assemblyPath)
{
    if (!initialized || !LoadGameAssemblyFunction) return;

    ManagedLoadGameAssemblyFn loadGameAssembly = reinterpret_cast<ManagedLoadGameAssemblyFn>(LoadGameAssemblyFunction);
    loadGameAssembly(reinterpret_cast<const uint8*>(assemblyPath.data()),
        static_cast<int32>(assemblyPath.size()));
}

//接管脚本域已经建立会话的游戏程序集：进入 Play 时影子程序集是先由脚本域装的，
//这里若走 LoadGameAssembly 的卸载重装，Play 域里的实例会指向被释放的那一份类型。
void ManagedEditorBridge::AttachGameAssembly(const std::string& assemblyPath)
{
    if (!initialized || !AttachGameAssemblyFunction) return;

    ManagedLoadGameAssemblyFn attachGameAssembly = reinterpret_cast<ManagedLoadGameAssemblyFn>(AttachGameAssemblyFunction);
    attachGameAssembly(reinterpret_cast<const uint8*>(assemblyPath.data()),
        static_cast<int32>(assemblyPath.size()));
}

void ManagedEditorBridge::UnloadGameAssembly()
{
    if (!initialized || !UnloadGameAssemblyFunction) return;

    ManagedUnloadGameAssemblyFn unloadGameAssembly = reinterpret_cast<ManagedUnloadGameAssemblyFn>(UnloadGameAssemblyFunction);
    unloadGameAssembly();
}

//调用托管场景拾取扩展
bool ManagedEditorBridge::PickScene(const vector3& origin, const vector3& direction, float32 maximumDistance,
    EnsId& ens, vector3& point)
{
    ens = EnsId();
    point = vector3();
    if (!initialized || !PickSceneFunction) return false;
    ManagedPickSceneFn pick = reinterpret_cast<ManagedPickSceneFn>(PickSceneFunction);
    EditorScenePickHit hit;
    if (!pick({ origin.x, origin.y, origin.z }, { direction.x, direction.y, direction.z }, maximumDistance, &hit)) return false;
    ens = hit.ens;
    point = { hit.position.x, hit.position.y, hit.position.z };
    return !ens.IsNull();
}

void ManagedEditorBridge::DrawSceneGizmos(SceneGizmoPass pass)
{
    if (!initialized || !DrawSceneGizmosFunction) return;

    ManagedDrawSceneGizmosFn drawSceneGizmos = reinterpret_cast<ManagedDrawSceneGizmosFn>(DrawSceneGizmosFunction);
    drawSceneGizmos(static_cast<uint8>(pass));
}

void ManagedEditorBridge::DrawStatusBar()
{
    if (!initialized || !DrawStatusBarFunction) return;

    ManagedDrawEditorFn drawStatusBar = reinterpret_cast<ManagedDrawEditorFn>(DrawStatusBarFunction);
    drawStatusBar();
}

//处理编辑场景文件和运行场景产物
bool ManagedEditorBridge::ProcessWorldFile(EditorWorldFileOperation operation, const std::string& source,
    const std::string& target, std::string& error)
{
    error.clear();
    if (!initialized || !ProcessWorldFileFunction) { error = "Editor world processor is unavailable."; return false; }
    using Function = uint8(CORECLR_DELEGATE_CALLTYPE*)(uint8, const uint8*, int32, const uint8*, int32, uint8*, int32);
    char buffer[4096]{};
    bool success = reinterpret_cast<Function>(ProcessWorldFileFunction)(static_cast<uint8>(operation),
        reinterpret_cast<const uint8*>(source.data()), static_cast<int32>(source.size()),
        reinterpret_cast<const uint8*>(target.data()), static_cast<int32>(target.size()),
        reinterpret_cast<uint8*>(buffer), sizeof(buffer)) != 0;
    if (!success) error = buffer;
    return success;
}

//校验预制体实例编辑操作
bool ManagedEditorBridge::CanModifyPrefab(EnsId ens, uint8 operation)
{
    if (!initialized || !CanModifyPrefabFunction) return true;
    using Function = uint8(CORECLR_DELEGATE_CALLTYPE*)(EnsId, uint8);
    return reinterpret_cast<Function>(CanModifyPrefabFunction)(ens, operation) != 0;
}

bool ManagedEditorBridge::SaveProjectState()
{
    if (!initialized || !SaveProjectStateFunction) return true;
    ManagedCommandFn saveProjectState = reinterpret_cast<ManagedCommandFn>(SaveProjectStateFunction);
    return saveProjectState() != 0;
}

//读取源资源的导入设置表
bool ManagedEditorBridge::ReadAssetImportSettings(std::string& settingsTable)
{
    settingsTable.clear();
    if (!initialized || !ReadAssetImportSettingsFunction) return false;
    auto readSettings = reinterpret_cast<ManagedReadAssetImportSettingsFn>(ReadAssetImportSettingsFunction);
    int32 length = readSettings(nullptr, 0);
    for (uint32 attempt = 0; attempt < 3 && length >= 0; ++attempt)
    {
        settingsTable.resize(length);
        int32 written = readSettings(reinterpret_cast<uint8*>(settingsTable.data()), length);
        if (written == length) return true;
        length = written;
    }
    settingsTable.clear();
    return false;
}

bool ManagedEditorBridge::Undo()
{
    if (!initialized || !UndoFunction) return false;
    ManagedCommandFn undo = reinterpret_cast<ManagedCommandFn>(UndoFunction);
    return undo() != 0;
}

bool ManagedEditorBridge::Redo()
{
    if (!initialized || !RedoFunction) return false;
    ManagedCommandFn redo = reinterpret_cast<ManagedCommandFn>(RedoFunction);
    return redo() != 0;
}

//在层级面板定位场景选中的节点
void ManagedEditorBridge::RevealSelectedEns(EnsId ens)
{
    if (!initialized || !RevealSelectedEnsFunction) return;
    using Function = void(CORECLR_DELEGATE_CALLTYPE*)(EnsId);
    reinterpret_cast<Function>(RevealSelectedEnsFunction)(ens);
}

void ManagedEditorBridge::RequestRenameSelected()
{
    if (!initialized || !RequestRenameSelectedFunction) return;
    ManagedDrawEditorFn requestRename = reinterpret_cast<ManagedDrawEditorFn>(RequestRenameSelectedFunction);
    requestRename();
}

void ManagedEditorBridge::RequestDeleteSelected()
{
    if (!initialized || !RequestDeleteSelectedFunction) return;
    ManagedDrawEditorFn requestDelete = reinterpret_cast<ManagedDrawEditorFn>(RequestDeleteSelectedFunction);
    requestDelete();
}

void ManagedEditorBridge::RequestReimportSelected()
{
    if (!initialized || !RequestReimportSelectedFunction) return;
    ManagedDrawEditorFn requestReimport = reinterpret_cast<ManagedDrawEditorFn>(RequestReimportSelectedFunction);
    requestReimport();
}

void ManagedEditorBridge::RequestReimportAll()
{
    if (!initialized || !RequestReimportAllFunction) return;
    ManagedDrawEditorFn requestReimportAll = reinterpret_cast<ManagedDrawEditorFn>(RequestReimportAllFunction);
    requestReimportAll();
}

//检查脚本内容指纹或记录构建输入
bool ManagedEditorBridge::UpdateScriptBuild(ScriptBuildOperation operation, bool native) const
{
    if (!initialized || !UpdateScriptBuildFunction)
    {
        return operation == ScriptBuildOperation::Check;
    }
    using Function = uint8(CORECLR_DELEGATE_CALLTYPE*)(uint8, uint8);
    return reinterpret_cast<Function>(UpdateScriptBuildFunction)(static_cast<uint8>(operation), native ? 1 : 0) != 0;
}

void ManagedEditorBridge::RequestScriptBuild(const std::string& scriptProject, bool reimport, bool outdated)
{
    if (!initialized || !RequestScriptBuildFunction) return;
    ManagedRequestScriptBuildFn requestScriptBuild = reinterpret_cast<ManagedRequestScriptBuildFn>(RequestScriptBuildFunction);
    requestScriptBuild(reinterpret_cast<const uint8*>(scriptProject.data()), static_cast<int32>(scriptProject.size()),
        reimport ? 1 : 0, outdated ? 1 : 0);
}

void ManagedEditorBridge::ReportRefreshProgress(const std::string& stage, float32 ratio)
{
    if (!initialized || !ReportRefreshProgressFunction) return;
    using Function = void(CORECLR_DELEGATE_CALLTYPE*)(const uint8*, int32, float32);
    reinterpret_cast<Function>(ReportRefreshProgressFunction)(
        reinterpret_cast<const uint8*>(stage.data()), static_cast<int32>(stage.size()), ratio);
}

//绘制后台任务的进度浮层，必须在顶层窗口上下文调用
void ManagedEditorBridge::DrawProgressOverlay()
{
    if (!initialized || !DrawProgressOverlayFunction) return;
    ManagedDrawEditorFn drawProgressOverlay = reinterpret_cast<ManagedDrawEditorFn>(DrawProgressOverlayFunction);
    drawProgressOverlay();
}

void ManagedEditorBridge::RequestCopySelected()
{
    if (!initialized || !RequestCopySelectedFunction) return;
    ManagedDrawEditorFn requestCopy = reinterpret_cast<ManagedDrawEditorFn>(RequestCopySelectedFunction);
    requestCopy();
}

void ManagedEditorBridge::RequestPasteSelected()
{
    if (!initialized || !RequestPasteSelectedFunction) return;
    ManagedDrawEditorFn requestPaste = reinterpret_cast<ManagedDrawEditorFn>(RequestPasteSelectedFunction);
    requestPaste();
}

void ManagedEditorBridge::RequestToggleActiveSelected()
{
    if (!initialized || !RequestToggleActiveSelectedFunction) return;
    ManagedDrawEditorFn requestToggleActive = reinterpret_cast<ManagedDrawEditorFn>(RequestToggleActiveSelectedFunction);
    requestToggleActive();
}

bool ManagedEditorBridge::PublishGameAot(const std::string& repositoryRoot,
    const std::string& projectRoot,
    const std::string& scriptProject,
    const std::string& configuration,
    const std::string& targetPlatform,
    std::string& error)
{
    error.clear();
    if (!initialized || !PublishGameAotFunction)
    {
        error = "Editor managed NativeAOT publisher is not initialized.";
        return false;
    }

    std::array<uint8, 4096> errorBuffer{};
    ManagedPublishGameAotFn publishGameAot = reinterpret_cast<ManagedPublishGameAotFn>(PublishGameAotFunction);
    uint8 succeeded = publishGameAot(
        reinterpret_cast<const uint8*>(repositoryRoot.data()), static_cast<int32>(repositoryRoot.size()),
        reinterpret_cast<const uint8*>(projectRoot.data()), static_cast<int32>(projectRoot.size()),
        reinterpret_cast<const uint8*>(scriptProject.data()), static_cast<int32>(scriptProject.size()),
        reinterpret_cast<const uint8*>(configuration.data()), static_cast<int32>(configuration.size()),
        reinterpret_cast<const uint8*>(targetPlatform.data()), static_cast<int32>(targetPlatform.size()),
        errorBuffer.data(), static_cast<int32>(errorBuffer.size()));
    error = reinterpret_cast<const char*>(errorBuffer.data());
    return succeeded != 0;
}

bool ManagedEditorBridge::IsInitialized() const
{
    return initialized;
}
