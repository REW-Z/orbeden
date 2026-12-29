#pragma once

#include "Editor/EditorClrHost.h"
#include "Scripting/ScriptSystem.h"
#include "Runtime/EnsId.h"

#include <string>

class EditorSystem;
class EditorGUI;
class PanelManager;
struct EditorGizmoApi;
enum class EditorWorldFileOperation : uint8;

//脚本指纹操作，与托管 ScriptBuildOperation 对应
enum class ScriptBuildOperation : uint8 { Check, Begin, Complete };

//与托管入口共用的场景辅助绘制阶段
enum class SceneGizmoPass : uint8
{
    Extensions = 0,
    ComponentEditors = 1,
    CommitEdits = 2,
};

//Editor 托管桥，负责 C++ 与 C# Editor Runtime 之间的调用。
class ManagedEditorBridge
{
private:
    EditorClrHost* clrHost = nullptr;
    void* DrawPanelFunction = nullptr;
    void* SetPanelVisibleFunction = nullptr;
    void* DrawSceneGizmosFunction = nullptr;
    void* PickSceneFunction = nullptr;
    void* DrawStatusBarFunction = nullptr;
    void* DrawProgressOverlayFunction = nullptr;
    void* InitializeScriptRuntimeFunction = nullptr;
    void* ShutdownScriptRuntimeFunction = nullptr;
    void* LoadScriptAssemblyFunction = nullptr;
    void* UpdateScriptRuntimeFunction = nullptr;
    void* AdvanceCoScriptRuntimeFunction = nullptr;
    void* FixedUpdateScriptRuntimeFunction = nullptr;
    void* LateUpdateScriptRuntimeFunction = nullptr;
    void* EnsWorldActiveChangedScriptRuntimeFunction = nullptr;
    void* EnsDestroyedScriptRuntimeFunction = nullptr;
    void* DrawGuiScriptRuntimeFunction = nullptr;
    void* ProcessInputScriptRuntimeFunction = nullptr;
    void* PrepareRenderScriptRuntimeFunction = nullptr;
    void* LoadGameAssemblyFunction = nullptr;
    void* AttachGameAssemblyFunction = nullptr;
    void* UnloadGameAssemblyFunction = nullptr;
    void* PublishGameAotFunction = nullptr;
    void* SaveProjectStateFunction = nullptr;
    void* UndoFunction = nullptr;
    void* RedoFunction = nullptr;
    void* RequestRenameSelectedFunction = nullptr;
    void* RequestDeleteSelectedFunction = nullptr;
    void* RequestReimportSelectedFunction = nullptr;
    void* RequestReimportAllFunction = nullptr;
    void* ReadAssetImportSettingsFunction = nullptr;
    void* RequestCopySelectedFunction = nullptr;
    void* RequestPasteSelectedFunction = nullptr;
    void* RequestToggleActiveSelectedFunction = nullptr;
    void* RequestScriptBuildFunction = nullptr;
    void* ReportRefreshProgressFunction = nullptr;
    void* UpdateScriptBuildFunction = nullptr;
    void* ProcessWorldFileFunction = nullptr;
    void* CanModifyPrefabFunction = nullptr;
    void* RevealSelectedEnsFunction = nullptr;
    bool initialized = false;

public:
    //检查脚本指纹或记录构建快照
    bool UpdateScriptBuild(ScriptBuildOperation operation, bool native) const;
    //在层级面板定位场景选中的节点
    void RevealSelectedEns(EnsId ens);
    //处理编辑场景文件和运行场景产物
    bool ProcessWorldFile(EditorWorldFileOperation operation, const std::string& source,
        const std::string& target, std::string& error);
    //校验预制体实例编辑操作
    bool CanModifyPrefab(EnsId ens, uint8 operation);
    //初始化 Editor 托管桥
    bool Initialize(EditorClrHost& host,
        EditorSystem& editor,
        EditorGUI& editorGUI,
        PanelManager& panelManager,
        const EditorGizmoApi& gizmoApi,
        const std::string& executablePath);

    //关闭 Editor 托管桥
    void Shutdown();

    //绘制一个 C# Editor Panel
    void DrawPanel(int32 handle,
        EnsId selectedEns,
        const EnsId* selectedEnsList,
        int32 selectedEnsCount,
        const std::string& selectedStableIds,
        const std::string& stableId);

    //设置 C# Editor Panel 可见状态
    void SetPanelVisible(int32 handle, bool visible);

    // 用编辑器托管栈提供的入口点填满脚本域表：编辑态与 Play 共用同一份 CoreCS，避免脚本运行时分裂。
    bool FillScriptRuntimeEntryPoints(ScriptEntryPoints& entryPoints) const;

    // 加载用户游戏程序集。
    void LoadGameAssembly(const std::string& assemblyPath);

    // 接管脚本域已经装载的游戏程序集：只刷新编辑器侧引用，不换托管会话。
    void AttachGameAssembly(const std::string& assemblyPath);

    // 卸载用户游戏程序集引用。
    void UnloadGameAssembly();

    //执行指定阶段的场景扩展、组件编辑器或手柄改动提交
    void DrawSceneGizmos(SceneGizmoPass pass);

    //将场景射线交给托管源码包进行拾取
    bool PickScene(const vector3& origin, const vector3& direction, float32 maximumDistance,
        EnsId& ens, vector3& point);

    //绘制底部状态栏内容。
    void DrawStatusBar();

    //绘制后台任务的进度浮层，必须在顶层窗口上下文调用。
    void DrawProgressOverlay();

    //保存托管 Editor 暂存的项目数据。
    bool SaveProjectState();

    //读取源资源的导入设置表
    bool ReadAssetImportSettings(std::string& settingsTable);

    //撤销最近一次托管属性或组件事务。
    bool Undo();

    //重做最近一次托管属性或组件事务。
    bool Redo();

    //请求当前聚焦的面板开始重命名选中项。
    void RequestRenameSelected();

    //请求当前聚焦的面板删除选中项。
    void RequestDeleteSelected();

    //请求当前聚焦的面板重新导入选中资源。
    void RequestReimportSelected();

    //请求重新导入全部已加载资源。
    void RequestReimportAll();

    //请求当前聚焦的面板复制选中项。
    void RequestCopySelected();

    //请求当前聚焦的面板粘贴剪贴板内容。
    void RequestPasteSelected();

    //请求当前聚焦的面板切换选中项的激活状态。
    void RequestToggleActiveSelected();

    //请求托管侧异步构建脚本工程；reimport 为真时先重导已加载资源，outdated 为假时跳过编译。
    void RequestScriptBuild(const std::string& scriptProject, bool reimport, bool outdated);

    //原生阶段与托管脚本构建共用一次进度，空阶段表示结束
    void ReportRefreshProgress(const std::string& stage, float32 ratio = -1.0f);

    // 使用 Editor C# 发布用户游戏 NativeAOT 库。
    bool PublishGameAot(const std::string& repositoryRoot,
        const std::string& projectRoot,
        const std::string& scriptProject,
        const std::string& configuration,
        const std::string& targetPlatform,
        std::string& error);

    //判断 Editor 托管桥是否可用
    bool IsInitialized() const;
};
