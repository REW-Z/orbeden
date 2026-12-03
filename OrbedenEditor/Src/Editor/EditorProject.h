#pragma once

#include "Defines/Version.h"
#include "Editor/EditorLayoutState.h"
#include "Platform/Window.h"

#include <string>
#include <utility>
#include <functional>

class Application;

enum class EditorWorldFileOperation : uint8 { PrepareOpen, CommitOpen, Save, Cook };
using EditorWorldFileProcessor = std::function<bool(EditorWorldFileOperation, const std::string&, const std::string&, std::string&)>;

//项目存档版本与当前引擎的比对结果。
enum class ProjectVersionStatus
{
    Current,     //与当前引擎一致，可以直接加载
    Outdated,    //落后于当前引擎，提示更新
    Newer,       //由更新版本的 Orbeden 创建，只提示不拦
};

//编辑器 GUI 配置，存在项目文件的 <EditorGuiConfig> 块里。
//块名与属性名与托管侧 EditorGuiSettings.cs 逐字对应，改一处必须改两处。
struct EditorGuiConfigState
{
public:
    //属性行标签列的宽度；标签画在左列，控件从这一列起算
    float32 labelWidth = 120.0f;
    //字体文件路径；空表示用 ImGui 内置默认字体。保留值 "builtin:vector" 表示内置的可缩放字体
    std::string font;
    //字号（像素）；只对非点阵字体有意义
    float32 fontSize = 16.0f;
    //编辑器渲染后端；不影响 Player 的渲染配置
    WindowGraphicsApi graphicsApi = WindowGraphicsApi::OpenGL;
};

//只读探测得到的项目版本信息。
//同时带上更新需要的路径：被探测的项目未必是当前已打开的那个，
//不能靠 EditorProject 的现有成员推导。
struct ProjectVersionProbe
{
    ProjectVersionStatus status = ProjectVersionStatus::Current;
    uint32 storedVersion = 0;
    std::string projectFilePath;
    std::string projectRoot;
    std::string projectName;
};

//编辑器当前打开的项目，负责读取 .oeproj 并加载启动 World。
class EditorProject
{
private:
    Application& app;
    std::string projectRoot;
    std::string projectName;
    //打包后 Player 启动时装载的场景。编辑器不关心它，PIE 用的也是当前打开的场景。
    std::string startupWorld;
    //开发者最后编辑过的场景，随切换持久化。重新打开项目时回到它，让工作现场不被启动场景冲掉。
    //引用的场景已不存在时退回 startupWorld。
    std::string lastWorld;
    //当前正在编辑的场景，相对内容根。打开项目时取自 lastWorld，之后可以切换到别的场景。
    std::string currentWorld;
    std::string projectFilePath;
    EditorLayoutState editorLayout;
    //Play 期间的面板布局：只含显隐、浮窗位置与独立窗口状态，不含停靠树和编辑器相机
    EditorLayoutState editorPlayLayout;
    bool hasEditorPlayLayout = false;
    EditorGuiConfigState editorGuiConfig;
    //宽高同时为 0 表示跟随 GamePanel
    int32 gameViewWidth = 0;
    int32 gameViewHeight = 0;
    std::string lastError;
    bool worldLoaded = false;
    std::string temporaryWorldSnapshot;
    std::string originalWorldSnapshot;
    EditorWorldFileProcessor worldFileProcessor;

public:
    explicit EditorProject(Application& application);

    //设置编辑场景文件处理入口
    void SetWorldFileProcessor(EditorWorldFileProcessor processor);
    //捕获普通场景快照
    std::string CaptureWorldSnapshot();
    //恢复普通场景快照
    bool RestoreWorldSnapshot(const std::string& xml);
    //进入缓存中的临时场景
    bool OpenTemporaryWorld(const std::string& xml);
    //返回原编辑场景
    bool CloseTemporaryWorld();
    //判断当前是否编辑临时场景
    bool IsTemporaryWorld() const { return !temporaryWorldSnapshot.empty(); }

    //只读探测项目版本；不改变任何编辑器状态，加载前的版本比对使用。
    static bool ProbeProjectFile(const std::string& projectFile, ProjectVersionProbe& outProbe, std::string& outError);
    static bool ProbeProjectFolder(const std::string& folder, ProjectVersionProbe& outProbe, std::string& outError);

    //写入项目版本号；写成功代表一次更新完成，必须在其它步骤全部成功后调用。
    static bool WriteProjectVersion(const std::string& projectFile, uint32 version, std::string& outError);

    //一次读改写里增删若干根标签属性；避免重复写文件。
    static bool UpdateProjectRootAttributes(const std::string& projectFile,
        const List<std::pair<std::string, std::string>>& attributes,
        const List<std::string>& removedAttributes,
        std::string& outError);

    //从项目目录中查找并加载 .oeproj
    bool LoadProjectFolder(const std::string& folder);

    //读取指定 .oeproj，只落项目身份与内容根；场景由调用方在原生模块装载后 ReloadWorld 加载
    bool LoadProjectFile(const std::string& projectFile);

    //保存当前场景到磁盘
    bool SaveWorld();

    //重新读取当前场景；项目刚打开、原生模块已装载时也走这里
    bool ReloadWorld();

    //切换到项目内的另一个场景并加载。路径以内容根为基准，场景放在任何目录都能打开。
    bool OpenWorld(const std::string& relativePath);

    //获取启动 World 资源 Key
    const std::string& GetStartupWorldKey() const;

    //设置并持久化启动 World
    bool SetStartupWorld(const std::string& key);

    //同步移动或删除后的 World 配置
    bool RemapWorldKeys(const std::string& oldKey, const std::string& newKey, bool prefix);

    //创建默认空 World 文件
    bool CreateWorld(const std::string& key);

    //判断当前场景是否已经完整加载到内存。
    bool IsWorldLoaded() const;

    //标记内存 World 已清空，保存必须等待磁盘重载。
    void MarkWorldPendingReload();

    //保存编辑器布局状态到项目文件
    bool SaveEditorLayout(const EditorLayoutState& layout);

    //获取编辑器布局状态
    const EditorLayoutState& GetEditorLayout() const;

    //保存 Play 期间的面板布局到项目文件
    bool SaveEditorPlayLayout(const EditorLayoutState& layout);

    //获取上次 Play 期间的面板布局
    const EditorLayoutState& GetEditorPlayLayout() const;

    //判断项目文件里是否已有 Play 布局
    bool HasEditorPlayLayout() const;

    //获取编辑器 GUI 配置；打开项目时从 .oeproj 读入，缺失走默认值
    const EditorGuiConfigState& GetEditorGuiConfig() const;

    //读取项目游戏视图分辨率，(0, 0) 表示跟随 GamePanel
    std::pair<int32, int32> GetGameViewResolution() const;

    //保存项目游戏视图分辨率，(0, 0) 表示跟随 GamePanel
    bool SaveGameViewResolution(int32 width, int32 height);

    //重新从项目文件读取编辑器 GUI 配置；文件被编辑器面板改写后用它刷新
    bool ReloadEditorGuiConfig();

    //写回编辑器 GUI 配置块：读最新文件、只替换这一块、原子替换。
    //托管侧 EditorGuiSettings 写的是同一个块，两边必须都走这种读改写，才不会互相抹掉。
    static bool WriteEditorGuiConfig(const std::string& projectFile, const EditorGuiConfigState& config,
        std::string& outError);

    //获取当前项目根目录
    const std::string& GetProjectRoot() const;

    //获取当前项目名
    const std::string& GetProjectName() const;

    //获取内容根目录：资源、场景与脚本的根，内部结构完全自由。
    std::string GetContentRootPath() const;

    //获取 C# 开发构建输出目录
    std::string GetManagedRootPath() const;

    //获取原生模块产物的目录
    std::string GetNativeBuildPath() const;

    //获取当前场景完整路径
    std::string GetWorldPath() const;

    //获取当前场景相对内容根的 Key
    const std::string& GetCurrentWorldKey() const;

    //获取项目文件完整路径
    const std::string& GetProjectFilePath() const;

    //获取最近一次错误
    const std::string& GetLastError() const;

    //判断是否已经打开项目
    bool HasProject() const;
};
