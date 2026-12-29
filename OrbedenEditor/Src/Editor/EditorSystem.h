#pragma once

#include "Application.h"
#include "Editor/EditorGUI.h"
#include "Editor/EditorProject.h"
#include "Editor/EditorScene.h"
#include "Editor/ManagedEditorBridge.h"
#include "Editor/NativeGameModule.h"
#include "Editor/PanelManager.h"
#include "Editor/EditorPlayMode.h"
#include "Runtime/EnsId.h"

#include <atomic>
#include <future>
#include <string>

class ManagedPanelAdapter;
class GlfwWindow;

//编辑器快捷键的生效范围
enum class EditorShortcutScope
{
    Global,    //任何位置都生效
    SceneView, //鼠标位于场景视口内才生效
    Gizmo,     //手柄正在拖拽时才生效
};

//一条编辑器快捷键；menu 为空表示只参与分发，不出现在菜单里
struct EditorShortcut
{
    const char* menu = nullptr;
    const char* menuLabel = nullptr;
    const char* display = nullptr;
    ImGuiKey key = ImGuiKey_None;
    bool ctrl = false;
    bool shift = false;
    bool alt = false;
    EditorShortcutScope scope = EditorShortcutScope::Global;
    //执行快捷键动作，函数指针而不是 lambda：整张表是静态常量
    void (*action)(EditorSystem& editor) = nullptr;
};

//编辑器主系统
class EditorSystem
{
private:
    Application& app;
    EditorGUI editorGUI;
    EditorProject project;
    std::string executablePath;
    std::string dialogDirectory;
    std::string dialogError;
    std::string projectStatus;
    std::string pendingProjectFile;
    std::string updateError;
    char pathBuffer[1024] = {};
    char newProjectNameBuffer[128] = {};
    bool openProjectDialog = false;
    bool newProjectDialog = false;
    //版本落后于当前引擎的待更新项目。用户选择"退出"时直接丢弃，编辑器状态不受影响。
    bool updateProjectDialog = false;
    ProjectVersionProbe pendingUpdate;
    bool previousInputEnabled = true;
    std::string windowTitle;
    EditorLayoutState playPanelLayout;
    PanelManager panelManager;
    EditorClrHost clrHost;
    ManagedEditorBridge managedBridge;
    EditorScene editorScene;
    EditorPlayMode playMode;
    RenderTargetID gameViewTarget;
    int32 gameViewTargetWidth = 0;
    int32 gameViewTargetHeight = 0;
    int32 gameViewPanelPixelWidth = 0;
    int32 gameViewPanelPixelHeight = 0;
    int32 gameViewRequestedWidth = 0;
    int32 gameViewRequestedHeight = 0;
    NativeGameModule nativeGameModule;
    int32 selectedPlayerTargetPlatform = 0;
    std::atomic_bool repaintRequested = true;
    bool continuousRepaint = false;

    //一次后台脚本构建的结果。完成回调发生在托管侧绘制中途，
    //切换程序集与进入 Play 都不能在那时做，所以只记结果，留到帧边界统一应用
    struct ScriptBuildResult
    {
        bool succeeded = false;
        bool cancelled = false;
        bool compiled = false;
        int32 reimportedCount = 0;
    };
    //每个同步阶段开始前先提交一帧带阶段名的进度。手动构建 C# 直接从 Managed 开始。
    enum class BuildStage
    {
        Idle, Opening, Prepare, CheckNative, SaveWorld, BuildNative, WaitNative, ReloadNative,
        CollectShaders, LoadShaders, CheckManaged, Managed, PrecompileShaders, ReloadManaged, Finish
    };
    BuildStage buildStage = BuildStage::Idle;
    bool IsScriptBuildRunning() const { return buildStage != BuildStage::Idle; }
    bool blockRefreshShortcut = false;
    std::string refreshScriptProject;
    std::future<int32> nativeBuild;
    bool refreshBuiltNative = false;
    List<std::string> refreshShaderKeys;
    usize refreshShaderIndex = 0;
    //托管侧改完编辑器外观配置后的重建请求；帧边界处理
    bool editorGuiConfigPending = false;
    WindowGraphicsApi pendingGraphicsApi = WindowGraphicsApi::None;
    std::string graphicsBackendStatus;
    bool pendingPlayAfterScriptBuild = false;
    ScriptBuildResult pendingScriptBuildResult;

public:
    EditorSystem(Application& application, const char* startupExecutablePath);
    ~EditorSystem();

    //每帧更新编辑器状态
    void Update(World& world, float deltaTime);

    //请求编辑器重绘并唤醒事件循环
    void RequestRepaint();

    //获取并清除编辑器重绘请求
    bool TakeRepaintRequest();

    //判断编辑器是否需要连续重绘
    bool NeedsContinuousRepaint() const;

    //绘制 EditorGUI
    void RenderEditorGUI();

    //请求打开项目选择弹窗
    void RequestOpenProjectDialog();

    /// <summary>延迟到帧更新阶段打开指定项目文件，避免在托管面板绘制中切换程序集。</summary>
    void RequestOpenProjectFile(const std::string& path);

    //请求打开新建项目弹窗
    void RequestNewProjectDialog();

    //请求保存当前场景
    void RequestSaveCurrentWorld();

    /// <summary>保存当前编辑状态，失败时阻止模板写回。</summary>
    bool SaveCurrentWorld();

    /// <summary>从磁盘重新构建并加载项目内容，丢弃重置前的场景和缓存。</summary>
    bool ReloadProjectContent();

    //打开项目内的另一个场景。路径以项目根为基准。
    bool OpenWorld(const std::string& relativeKey);

    //请求构建当前项目 C# 脚本
    void RequestBuildScripts();

    //同步当前项目的 SDK 运行库与构建引用
    void UpdateProjectSdk();

    //请求刷新：重导已加载资源，脚本过期时重新编译并重载程序集
    void RequestRefresh();

    //请求在帧边界应用项目的外观与渲染后端配置
    void RequestEditorGuiConfig();

    //在帧边界重建主窗口与编辑器 GPU 资源
    bool ApplyPendingGraphicsBackend(std::unique_ptr<GlfwWindow>& mainWindow);

    //读取后端切换结果
    const std::string& GetGraphicsBackendStatus() const { return graphicsBackendStatus; }

    //读取当前活动的渲染后端名称
    const char* GetGraphicsBackendName() const;

    //接收托管侧后台脚本构建的结算；只记结果，帧边界才应用
    void CompleteScriptBuild(bool succeeded, bool cancelled, bool compiled, int32 reimportedCount);

    //请求构建并热重载当前项目 C++ 模块。
    void RequestBuildNative();

    //请求进入 Play-In-Editor
    void RequestPlay();

    //请求停止 Play-In-Editor
    void RequestStop();

    //请求构建发布版 Player
    void RequestBuildPlayer();

    //判断是否正在 Play-In-Editor
    bool IsPlaying() const;

    //绘制游戏视图纹理并登记输入区域
    void DrawGameView();

    //应用并保存游戏视图分辨率，(0, 0) 表示跟随 GamePanel
    bool SetGameViewResolution(int32 width, int32 height);

    //判断是否已经打开项目
    bool HasProject() const;

    //读取编辑项目的 World 配置
    EditorProject& GetProject() { return project; }

    //获取当前项目名
    const std::string& GetProjectName() const;

    //获取当前项目根目录
    const std::string& GetProjectRoot() const;

    //获取项目内容根目录：资源、场景与脚本的根，内部结构完全自由。
    std::string GetProjectContentRootPath() const;

    //获取项目托管输出目录
    std::string GetProjectManagedRootPath() const;

    //获取原生模块产物目录
    std::string GetProjectNativeBuildPath() const;

    //定位新项目模板目录（优先 exe 旁的分发副本，回退源码树）。
    std::string GetProjectTemplateDirectory() const;

    //定位仓库根目录，找不到返回空串。
    std::string GetRepositoryRoot() const;

    //定位源码树里的模板根：示例写回只能落在这里，不能落进 exe 旁那份随构建刷新的分发副本。
    std::string GetSourceTemplateRoot() const;

    //获取启动场景完整路径
    std::string GetWorldPath() const;

    //获取项目操作状态文本
    const std::string& GetProjectStatusText() const;

    //获取 Player 目标平台数量
    int32 GetPlayerTargetPlatformCount() const;

    //获取当前 Player 目标平台索引
    int32 GetSelectedPlayerTargetPlatformIndex() const;

    //获取 Player 目标平台显示名
    const char* GetPlayerTargetPlatformName(int32 index) const;

    //判断 Player 目标平台当前是否可用（未接通的平台在打包界面置灰）
    bool IsPlayerTargetPlatformAvailable(int32 index) const;

    //设置当前 Player 目标平台
    void SetSelectedPlayerTargetPlatformIndex(int32 index);

    //获取当前 Player 目标平台显示名
    const char* GetSelectedPlayerTargetPlatformName() const;

    //获取当前World
    World& GetWorld();

    //获取当前World
    const World& GetWorld() const;

    //获取编辑器背景场景
    EditorScene& GetEditorScene();

    //获取编辑器背景场景
    const EditorScene& GetEditorScene() const;

private:
    friend class ManagedPanelAdapter;

    //获取当前项目脚本工程路径
    std::string GetProjectScriptProjectPath() const;

    //获取当前项目游戏程序集名
    std::string GetProjectGameAssemblyName() const;

    //获取当前项目游戏程序集路径
    std::string GetProjectGameAssemblyPath() const;


    //刷新 Inspector 使用的用户游戏程序集
    bool RefreshInspectorGameAssembly();

    //关闭编辑态脚本域；Play 中不动运行时
    void ShutdownEditorScriptRuntime();

    //按编辑模式重建脚本域：构造托管包装与帧系统，不执行游戏生命周期
    bool ReloadEditorScriptRuntime();

    //构建并热重载项目 C++ 模块。
    bool BuildNativeGameModule(bool saveWorldBeforeReload);
    bool PrepareNativeBuild(std::string& command);
    bool ReloadNativeGameModule(bool preserveLoadedWorld);

    //把内容根内的资源 cook 到 ResourceCache，并重建当前场景
    bool CookPlayerContent(std::string& error);

    //清空包内 Content 后同步 cook 产物，再把 .oeproj 复制到包根
    bool SyncPlayerPackage(const std::string& packageRoot, std::string& error);

    //查找仓库根目录
    std::string FindRepositoryRoot() const;

    //查找当前 Editor 可用的 OrbedenCore.CSharp.dll

    std::string FindRuntimeCSharpDll() const;

    //同步当前项目的 SDK 引用与 VSCode 配置
    bool SyncProjectSdk(std::string& outError) const;

    //获取 Play/Inspector 需要复制的托管依赖目录
    List<std::string> GetManagedDependencyDirectories() const;

    //运行外部命令
    bool RunCommand(const std::string& command, const char* actionName);

    //准备脚本构建：定位脚本工程、修复 MSBuild 配置、同步 Core C# 运行库引用
    bool PrepareScriptBuild(std::string& outScriptProject, std::string& outError) const;

    //刷新和脚本构建共用的帧边界调度
    void AdvanceScriptBuild();
    void SetBuildStage(BuildStage stage, const std::string& label);
    void EndScriptBuild();
    void AbortRefresh();

    //完成构建并处理排队的 Play
    void ApplyCompletedScriptBuild();

    //收集资源刷新涉及的图形着色器
    void CollectRefreshShaders();

    //推进 Ctrl+R 的图形着色器预编译
    bool AdvanceShaderRefresh();

    //进入 Play-In-Editor；产物检查由调用方完成
    void StartPlayMode();

    //创建或调整游戏视图输出目标
    bool RefreshGameViewTarget();

    //释放游戏视图输出目标
    void ReleaseGameViewTarget();

    //绘制一个托管面板
    void DrawManagedPanel(int32 handle);

    //设置托管面板可见状态
    void SetManagedPanelVisible(int32 handle, bool visible);

    //保存当前编辑器布局
    void SaveEditorLayout();

    //应用当前项目编辑器布局
    void ApplyEditorLayout();

    //按项目文件里的 <EditorGuiConfig> 重设标签列宽度与字体
    void ApplyEditorGuiConfig();

    //项目加载成功后的统一收尾，Load 与 New Project 两条路径共用
    void FinishProjectLoad(const std::string& successLabel, const std::string& pendingNativeLabel);

    //加载一个项目
    void LoadProjectFromFolder(const std::string& folder);

    //对 pendingUpdate 指向的项目执行模板更新
    bool RunProjectUpdate(std::string& outError);

    //绘制项目更新弹窗
    void DrawUpdateProjectDialog();

    //打开项目选择弹窗
    void OpenProjectDialog();

    //打开新建项目弹窗
    void OpenNewProjectDialog();

    //绘制顶部菜单栏
    void DrawMainMenuBar();

    //获取编辑器快捷键表，菜单显示文本与按键分发共用这一份
    const List<EditorShortcut>& GetEditorShortcuts();

    //分发编辑器快捷键；Play 期间整套失效，按键交给游戏
    void ProcessEditorShortcuts();

    //绘制指定菜单里的快捷键条目
    void DrawShortcutMenuItems(const char* menu);

    //获取场景标题：<场景名> * - <项目名>，未保存时带星号
    std::string GetSceneTitle() const;

    //按场景标题更新主窗口标题
    void UpdateWindowTitle();

    //绘制顶部播放工具栏
    void DrawPlayToolbar();

    //绘制底部状态栏
    void DrawStatusBar();

    //绘制项目文件夹选择弹窗
    void DrawProjectDialog();

    //绘制新建项目弹窗
    void DrawNewProjectDialog();

    //设置路径输入缓存
    void SetDialogDirectory(const std::string& path);
};
