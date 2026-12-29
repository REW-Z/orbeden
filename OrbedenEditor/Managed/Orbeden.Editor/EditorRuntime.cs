using System;
using System.Runtime.InteropServices;
using System.Text;
using Orbeden;

namespace OrbedenEditor;

/// <summary>与原生桥共用的场景辅助绘制阶段。</summary>
internal enum SceneGizmoPass : byte
{
    Extensions = 0,
    ComponentEditors = 1,
    CommitEdits = 2,
}

/// <summary>Editor 托管入口，由 C++ EditorSystem 调用。</summary>
public static class EditorRuntime
{
[StructLayout(LayoutKind.Sequential, Pack = 8)]
    private unsafe struct EditorManagedApi
    {
        public IntPtr EngineApi;
        public EditorGuiNativeApi Gui;
        public EditorApplicationNativeApi Application;
        public EditorGizmoApi Gizmo;
        public EditorPanelNativeApi Panels;
        public EditorAssetNativeApi Assets;
        public EditorComponentNativeApi Components;
        public EditorLogNativeApi Log;
        public EditorProfilerNativeApi Profiler;
        public EditorAssetReimportNativeApi Reimport;
        public EditorInputNativeApi Input;
        public delegate* unmanaged[Cdecl]<byte*, int, byte*, int, byte> ExportProfilerFrameText;
        public delegate* unmanaged[Cdecl]<byte> GetMeshDynamicBatching;
        public delegate* unmanaged[Cdecl]<byte, void> SetMeshDynamicBatching;
        public delegate* unmanaged[Cdecl]<long, ProfileGpuEvent*, int, int> CopyProfilerGpuEvents;
        public delegate* unmanaged[Cdecl]<IntPtr, ulong*, ulong*, void> GetWorldEnsState;
        public delegate* unmanaged[Cdecl]<IntPtr, EnsId, ulong*, byte*, byte*, int, int> ReadEnsHeader;
        public delegate* unmanaged[Cdecl]<IntPtr, byte*, int, byte> RestoreEnsReferences;
    }

    //初始化失败原因的非托管副本，供原生侧读取。
    private static IntPtr initializationErrorPointer = IntPtr.Zero;
    private static int initializationErrorLength;

    /// <summary>初始化 Editor 托管桥接。</summary>
    [UnmanagedCallersOnly]
    public static unsafe byte Initialize(IntPtr editorApi)
    {
        try
        {
            ValidateNativeApiLayout();

            if (editorApi == IntPtr.Zero)
            {
                EditorAssetCache.Stop();
                EditorPrefabSession.Clear();
                OrbedenCoreRuntime.InitializeEngineBindings(IntPtr.Zero);
                NativeEditorGUI.Initialize(default);
                NativeEditorLog.Initialize(default);
                NativeEditorProfiler.Initialize(default);
                EditorConsole.Install();
                EditorApplication.Initialize(default);
                Gizmos.Initialize(default);
                EditorAssetsNative.Initialize(default, null);
                EditorAssetReimportNative.Initialize(default);
                EditorInput.Initialize(default);
                EditorNativeComponents.Initialize(default);
                EditorGUI.SetObjectFieldAssetProvider(null);
                return 0;
            }

            EditorManagedApi api = *(EditorManagedApi*)editorApi;
            OrbedenCoreRuntime.InitializeEngineBindings(api.EngineApi);
            NativeEditorGUI.Initialize(api.Gui);
            NativeEditorLog.Initialize(api.Log);
            NativeEditorProfiler.Initialize(api.Profiler, api.ExportProfilerFrameText, api.CopyProfilerGpuEvents);

            //面板注册期间的警告也要进 Console 面板，所以先装日志通道
            EditorConsole.Install();
            EditorTheme.ApplyCurrent();
            EditorApplication.Initialize(api.Application, api.GetMeshDynamicBatching, api.SetMeshDynamicBatching);
            EditorPropertyHistory.Clear();
            Gizmos.Initialize(api.Gizmo);
            EditorAssetsNative.Initialize(api.Assets, api.RestoreEnsReferences);
            EditorAssetReimportNative.Initialize(api.Reimport);
            EditorInput.Initialize(api.Input);
            EditorNativeComponents.Initialize(api.Components, api.GetWorldEnsState, api.ReadEnsHeader);
            EditorAssetCatalog.Instance.Refresh();
            EditorGUI.SetObjectFieldAssetProvider(EditorAssetCatalog.Instance);
            //内置组件编辑器在初始化成功后就可用，不依赖游戏程序集
            CustomEditorRegistry.RegisterBuiltins();
            //UI 编辑器属于引擎，初始化时登记常驻项；重复初始化各自幂等
            UIEditorRegistration.Register();
            return EditorPanelRegistry.Initialize(api.Panels) ? (byte)1 : (byte)0;
        }
        catch (Exception ex)
        {
            SetInitializationError(ex.ToString());
            Console.Error.WriteLine($"Editor managed initialization failed: {ex}");
            return 0;
        }
    }

    /// <summary>返回上一次初始化失败的原因，由原生侧在 Initialize 返回 0 后取回写进日志。</summary>
    [UnmanagedCallersOnly]
    public static unsafe IntPtr GetInitializationError(int* length)
    {
        if (length != null) *length = initializationErrorLength;
        return initializationErrorPointer;
    }

    //托管侧没有日志通道，失败原因只能存在非托管内存里等原生侧来取。
    private static void SetInitializationError(string message)
    {
        if (initializationErrorPointer != IntPtr.Zero) Marshal.FreeHGlobal(initializationErrorPointer);

        byte[] bytes = InteropText.EncodeUtf8(message);
        initializationErrorPointer = Marshal.AllocHGlobal(bytes.Length);
        Marshal.Copy(bytes, 0, initializationErrorPointer, bytes.Length);
        initializationErrorLength = bytes.Length;
    }

    /// <summary>加载当前项目的用户游戏程序集。</summary>
    [UnmanagedCallersOnly]
    public static unsafe void LoadGameAssembly(byte* assemblyPath, int assemblyPathLength)
    {
        EditorPropertyHistory.Clear();
        string path = ReadUtf8(assemblyPath, assemblyPathLength);
        if (path.Length == 0) return;
        //这是编辑器显式的“装载这个程序集”入口：先释放旧会话，同路径重编译后也要拿到新代码。
        ManagedAssemblySession.Unload();
        //会话先建立，面板再刷新：两者必须看到同一份 Type 实例。
        ManagedAssemblySession.Load(path, typeof(OrbedenEditor.ComponentEditor).Assembly);
        EditorPanelRegistry.LoadGameAssembly(path);
    }

    /// <summary>接管脚本域已经装载的游戏程序集：不换会话，只让编辑器侧看到同一份 Type。</summary>
    [UnmanagedCallersOnly]
    public static unsafe void AttachGameAssembly(byte* assemblyPath, int assemblyPathLength)
    {
        string path = ReadUtf8(assemblyPath, assemblyPathLength);
        if (path.Length == 0) return;
        //进入 Play 时影子程序集已由脚本域建立会话并登记了包装：这里再走一次卸载重装，
        //Play 域里已构造的实例会持有被释放程序集的类型，组件查找会静默失配。
        EditorPropertyHistory.Clear();
        EditorPanelRegistry.LoadGameAssembly(path);
    }

    /// <summary>卸载当前用户游戏程序集引用。</summary>
    [UnmanagedCallersOnly]
    public static void UnloadGameAssembly()
    {
        EditorPropertyHistory.Clear();
        //先广播给面板清自己的缓存，再释放会话；会话卸载回调负责编辑器静态表。
        EditorPanelRegistry.UnloadGameAssembly();
        ManagedAssemblySession.Unload();
    }

    /// <summary>保存托管 Editor 面板暂存的项目数据。</summary>
    [UnmanagedCallersOnly]
    public static byte SaveProjectState()
    {
        try
        {
            if (!EditorPanelRegistry.SavePendingChanges()) return 0;
            ScriptRuntimeRegistry.FlushHostFields();
            return 1;
        }
        catch (Exception ex) { Console.Error.WriteLine($"Editor managed save failed: {ex}"); return 0; }
    }

    /// <summary>撤销最近一次属性或组件事务。</summary>
    [UnmanagedCallersOnly]
    public static byte Undo()
    {
        try { return EditorPropertyHistory.Undo() ? (byte)1 : (byte)0; }
        catch (Exception ex) { Console.Error.WriteLine($"Undo failed: {ex}"); return 0; }
    }

    /// <summary>重做最近一次属性或组件事务。</summary>
    [UnmanagedCallersOnly]
    public static byte Redo()
    {
        try { return EditorPropertyHistory.Redo() ? (byte)1 : (byte)0; }
        catch (Exception ex) { Console.Error.WriteLine($"Redo failed: {ex}"); return 0; }
    }

    /// <summary>在层级面板定位场景选中的节点</summary>
    [UnmanagedCallersOnly]
    public static void RevealSelectedEns(EnsId ens)
    {
        try
        {
            Ens target = Ens.FromId(ens);
            EnsPanel.Ping(target.IsValid ? target.ResourceKey : string.Empty, select: false);
        }
        catch (Exception ex) { Console.Error.WriteLine($"Hierarchy reveal failed: {ex}"); }
    }

    /// <summary>请求当前聚焦的面板开始重命名选中项。</summary>
    [UnmanagedCallersOnly]
    public static void RequestRenameSelected()
    {
        try { EditorSelection.Rename(); }
        catch (Exception ex) { Console.Error.WriteLine($"Editor rename dispatch failed: {ex}"); }
    }

    /// <summary>请求当前聚焦的面板删除选中项。</summary>
    [UnmanagedCallersOnly]
    public static void RequestDeleteSelected()
    {
        try { EditorSelection.Delete(); }
        catch (Exception ex) { Console.Error.WriteLine($"Editor delete dispatch failed: {ex}"); }
    }

    /// <summary>请求当前聚焦的面板重新导入选中资源。</summary>
    [UnmanagedCallersOnly]
    public static void RequestReimportSelected()
    {
        try { EditorSelection.Reimport(); }
        catch (Exception ex) { Console.Error.WriteLine($"Editor reimport dispatch failed: {ex}"); }
    }

    /// <summary>请求重新导入全部已加载资源，不依赖当前选择。</summary>
    [UnmanagedCallersOnly]
    public static void RequestReimportAll()
    {
        //必须带上设置表：不传会让颜色空间、网格缩放、上轴这些导入设置退回语义推断
        try { EditorAssetsNative.ReimportAllAssets(EditorAssetCache.EncodeAllSettings()); }
        catch (Exception ex) { Console.Error.WriteLine($"Editor reimport all failed: {ex}"); }
    }

    /// <summary>导出源资源的导入设置表供 Player 打包使用。</summary>
    [UnmanagedCallersOnly]
    public static unsafe int ReadAssetImportSettings(byte* output, int capacity)
    {
        try
        {
            byte[] bytes = InteropText.EncodeUtf8(EditorAssetCache.EncodeAllSettings());
            if (output != null && capacity >= bytes.Length) bytes.CopyTo(new Span<byte>(output, capacity));
            return bytes.Length;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"Editor import settings export failed: {ex}");
            return -1;
        }
    }

    /// <summary>检查脚本构建指纹或记录构建前后的输入快照。</summary>
    [UnmanagedCallersOnly]
    public static byte UpdateScriptBuild(byte operation, byte native)
    {
        try
        {
            return EditorScriptFiles.UpdateBuild((ScriptBuildOperation)operation, native != 0) ? (byte)1 : (byte)0;
        }
        catch (Exception exception)
        {
            EditorConsole.Error("Script fingerprint update failed: " + exception.Message);
            return operation == (byte)ScriptBuildOperation.Check ? (byte)1 : (byte)0;
        }
    }

    /// <summary>沿用刷新中的计时和显示位置，原生阶段不能中断模块与场景切换。</summary>
    [UnmanagedCallersOnly]
    public static unsafe void ReportRefreshProgress(byte* stage, int length, float ratio)
    {
        try
        {
            if (length == 0) EditorProgress.End();
            else EditorProgress.Report("Refresh", ReadUtf8(stage, length), ratio);
        }
        catch (Exception ex) { Console.Error.WriteLine($"Editor refresh progress failed: {ex}"); }
    }

    /// <summary>开始一次后台脚本构建；原生已完成工程准备与过期判断。</summary>
    [UnmanagedCallersOnly]
    public static unsafe void RequestScriptBuild(byte* scriptProject, int scriptProjectLength, byte reimport, byte outdated)
    {
        try { EditorRefresh.Start(ReadUtf8(scriptProject, scriptProjectLength), reimport != 0, outdated != 0); }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"Editor script build dispatch failed: {ex}");
            EditorRefresh.Abort(ex.Message);
        }
    }

    /// <summary>绘制后台任务的进度浮层。原生在顶层窗口上下文每帧调用一次。</summary>
    [UnmanagedCallersOnly]
    public static void DrawProgressOverlay()
    {
        try { EditorProgress.DrawModal(); }
        catch (Exception ex) { Console.Error.WriteLine($"Editor progress overlay draw failed: {ex}"); }
    }

    /// <summary>
    /// 编辑态脚本域初始化。入口点必须由编辑器托管栈提供：CLR 宿主按路径绑定脚本入口会拿到
    /// 同身份的第二份 OrbedenCore.CSharp，脚本运行时的静态状态会与编辑器分家。
    /// </summary>
    [UnmanagedCallersOnly]
    public static void InitializeScriptRuntime(IntPtr nativeApi, uint executionMode) =>
        GameScriptRuntime.Initialize(nativeApi, executionMode);

    /// <summary>装载游戏程序集；Play 与会话共用的脚本域入口。装载随行的游戏 Editor 扩展程序集
    /// 需要解析编辑器合同，这里传入编辑器自身这一份，与编辑态装载入口保持一致。</summary>
    [UnmanagedCallersOnly]
    public static unsafe byte LoadScriptAssembly(byte* assemblyPath, int assemblyPathLength)
    {
        if (assemblyPath == null || assemblyPathLength <= 0) return 0;
        string path = InteropText.DecodeUtf8(new ReadOnlySpan<byte>(assemblyPath, assemblyPathLength));
        return GameScriptRuntime.LoadAssembly(path, typeof(OrbedenEditor.ComponentEditor).Assembly) ? (byte)1 : (byte)0;
    }

    /// <summary>脚本域帧阶段入口；全部转发到编辑器这一份 GameScriptRuntime。</summary>
    [UnmanagedCallersOnly]
    public static void UpdateScriptRuntime(float deltaTime) => GameScriptRuntime.Update(deltaTime);

    /// <summary>在普通更新后推进托管协程</summary>
    [UnmanagedCallersOnly]
    public static void AdvanceCoScriptRuntime(float deltaTime) => GameScriptRuntime.AdvanceCo(deltaTime);

    [UnmanagedCallersOnly]
    public static void FixedUpdateScriptRuntime(float fixedDeltaTime) => GameScriptRuntime.FixedUpdate(fixedDeltaTime);

    [UnmanagedCallersOnly]
    public static void LateUpdateScriptRuntime(float deltaTime) => GameScriptRuntime.LateUpdate(deltaTime);

    [UnmanagedCallersOnly]
    public static void DrawGuiScriptRuntime() => GameScriptRuntime.DrawGUI();

    [UnmanagedCallersOnly]
    public static void EnsWorldActiveChangedScriptRuntime(EnsId ens, byte worldActive) =>
        GameScriptRuntime.OnEnsWorldActiveChanged(ens, worldActive != 0);

    [UnmanagedCallersOnly]
    public static void EnsDestroyedScriptRuntime(EnsId ens) => GameScriptRuntime.OnEnsDestroyed(ens);

    [UnmanagedCallersOnly]
    public static void ProcessInputScriptRuntime(float deltaTime) => GameScriptRuntime.ProcessInput(deltaTime);

    [UnmanagedCallersOnly]
    public static void PrepareRenderScriptRuntime(float deltaTime) => GameScriptRuntime.PrepareRender(deltaTime);

    /// <summary>编辑态脚本域关闭；与 InitializeScriptRuntime 同属一份程序集。</summary>
    [UnmanagedCallersOnly]
    public static void ShutdownScriptRuntime() => GameScriptRuntime.Shutdown();

    /// <summary>请求当前聚焦的面板复制选中项。</summary>
    [UnmanagedCallersOnly]
    public static void RequestCopySelected()
    {
        try { EditorSelection.Copy(); }
        catch (Exception ex) { Console.Error.WriteLine($"Editor copy dispatch failed: {ex}"); }
    }

    /// <summary>请求当前聚焦的面板粘贴剪贴板内容。</summary>
    [UnmanagedCallersOnly]
    public static void RequestPasteSelected()
    {
        try { EditorSelection.Paste(); }
        catch (Exception ex) { Console.Error.WriteLine($"Editor paste dispatch failed: {ex}"); }
    }

    /// <summary>请求当前聚焦的面板切换选中项的激活状态。</summary>
    [UnmanagedCallersOnly]
    public static void RequestToggleActiveSelected()
    {
        try { EditorSelection.ToggleActive(); }
        catch (Exception ex) { Console.Error.WriteLine($"Editor toggle active dispatch failed: {ex}"); }
    }

    /// <summary>绘制指定 C# Editor Panel。</summary>
    [UnmanagedCallersOnly]
    public static unsafe void DrawPanel(int handle,
        uint ensId,
        uint ensVersion,
        EnsId* selectedEns,
        int selectedEnsCount,
        byte* selectedStableIds,
        int selectedStableIdsLength,
        byte* stableId,
        int stableIdLength)
    {
        try
        {
            EnsId[] selection = selectedEns == null || selectedEnsCount <= 0
                ? []
                : new ReadOnlySpan<EnsId>(selectedEns, selectedEnsCount).ToArray();
            EnsId active = new(ensId, ensVersion);
            if (selection.Length == 0 && !active.IsNull) selection = [active];
            EditorPanelContext context = new(
                active,
                selection,
                ReadUtf8List(selectedStableIds, selectedStableIdsLength, selection.Length),
                ReadUtf8(stableId, stableIdLength));
            EditorPanelRegistry.DrawPanel(handle, context);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"Editor Panel dispatch failed: {ex}");
        }
    }

    /// <summary>设置指定 C# Editor Panel 可见状态。</summary>
    [UnmanagedCallersOnly]
    public static void SetPanelVisible(int handle, byte visible)
    {
        try
        {
            EditorPanelRegistry.SetPanelVisible(handle, visible != 0);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"Editor Panel visibility dispatch failed: {ex}");
        }
    }

    /// <summary>执行指定阶段的场景扩展、组件编辑器或手柄改动提交。</summary>
    [UnmanagedCallersOnly]
    public static void DrawSceneGizmos(byte pass)
    {
        try
        {
            switch ((SceneGizmoPass)pass)
            {
                case SceneGizmoPass.Extensions:
                    EditorSceneExtensions.DrawOverlay();
                    break;
                case SceneGizmoPass.ComponentEditors:
                    CustomEditorRegistry.DrawScene();
                    break;
                case SceneGizmoPass.CommitEdits:
                    while (Gizmos.TakeEditBatch(out EditorGizmoEdit[] edits))
                    {
                        CommitGizmoEditBatch(edits);
                    }
                    break;
                default:
                    throw new ArgumentOutOfRangeException(nameof(pass), pass, "Unknown scene Gizmo pass.");
            }
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"Editor Scene Handles draw failed: {ex}");
        }
    }

    /// <summary>把场景射线交给源码包的拾取扩展。</summary>
    [UnmanagedCallersOnly]
    public static unsafe byte PickScene(vector3 origin, vector3 direction, float maximumDistance, EditorScenePickHit* output)
    {
        if (output == null) return 0;
        *output = default;
        EditorScenePickRay ray = new(origin, direction, maximumDistance);
        if (!EditorSceneExtensions.TryPick(ray, out EditorScenePickHit hit)) return 0;
        *output = hit;
        return 1;
    }

    /// <summary>绘制编辑器底部状态栏内容。</summary>
    [UnmanagedCallersOnly]
    public static void DrawStatusBar()
    {
        try
        {
            //后台任务在这里每帧推进一次；它只碰状态与原生调用，不做 ImGui 绘制，
            //因此放在状态栏的侧栏上下文里是安全的（进度浮层另走 DrawProgressOverlay）
            EditorRefresh.Pump();
            EditorStatusBar.Draw();
            EditorRecentProjects.TrackCurrentProject();
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"Editor Status Bar draw failed: {ex}");
        }
    }

    //把一次手柄拖拽记成一条撤销事务，撤销/重做直接写局部变换
    private static void CommitGizmoEditBatch(EditorGizmoEdit[] edits)
    {
        string label = edits[0].Mode switch
        {
            1 => "Rotate Ens",
            2 => "Scale Ens",
            _ => "Move Ens",
        };
        EditorPropertyHistory.PushAction(label,
            () => RestoreGizmoTransforms(edits, useEndValues: false),
            () => RestoreGizmoTransforms(edits, useEndValues: true));
        EditorApplication.MarkWorldDirty();
    }

    //按整批撤销记录恢复各节点的局部变换
    private static void RestoreGizmoTransforms(EditorGizmoEdit[] edits, bool useEndValues)
    {
        foreach (EditorGizmoEdit edit in edits)
        {
            if (!Ens.FromId(edit.Ens).IsValid)
            {
                throw new InvalidOperationException("Cannot restore transform batch: an Ens no longer exists.");
            }
        }

        foreach (EditorGizmoEdit edit in edits)
        {
            Transform transform = Ens.FromId(edit.Ens).Transform;
            transform.localPosition = useEndValues ? edit.EndPosition : edit.StartPosition;
            transform.localRotation = useEndValues ? edit.EndRotation : edit.StartRotation;
            transform.localScale = useEndValues ? edit.EndScale : edit.StartScale;
        }
        EditorApplication.MarkWorldDirty();
    }

    /// <summary>发布当前项目的 NativeAOT 库。</summary>
    [UnmanagedCallersOnly]
    public static unsafe byte PublishGameAot(byte* repositoryRoot,
        int repositoryRootLength,
        byte* projectRoot,
        int projectRootLength,
        byte* scriptProject,
        int scriptProjectLength,
        byte* configuration,
        int configurationLength,
        byte* targetPlatform,
        int targetPlatformLength,
        byte* errorBuffer,
        int errorBufferSize)
    {
        bool succeeded = PlayerBuildPipeline.Publish(
            ReadUtf8(repositoryRoot, repositoryRootLength),
            ReadUtf8(projectRoot, projectRootLength),
            ReadUtf8(scriptProject, scriptProjectLength),
            ReadUtf8(configuration, configurationLength),
            ReadUtf8(targetPlatform, targetPlatformLength),
            out string error);
        WriteUtf8(errorBuffer, errorBufferSize, error);
        return succeeded ? (byte)1 : (byte)0;
    }

    /// <summary>处理编辑场景文件和运行场景产物</summary>
    [UnmanagedCallersOnly]
    public static unsafe byte ProcessWorldFile(byte operation, byte* source, int sourceLength,
        byte* target, int targetLength, byte* error, int errorCapacity)
    {
        try
        {
            return EditorPrefabSession.ProcessWorldFile((EditorWorldFileOperation)operation,
                ReadUtf8(source, sourceLength), ReadUtf8(target, targetLength)) ? (byte)1 : (byte)0;
        }
        catch (Exception ex) { WriteUtf8(error, errorCapacity, ex.Message); Console.Error.WriteLine(ex.Message); return 0; }
    }

    /// <summary>校验预制体实例编辑操作</summary>
    [UnmanagedCallersOnly]
    public static byte CanModifyPrefab(EnsId ens, byte operation)
    {
        try { return EditorPrefabSession.CanModify(Ens.FromId(ens), (EditorPrefabEditOperation)operation) ? (byte)1 : (byte)0; }
        catch (Exception ex) { Console.Error.WriteLine(ex.Message); return 0; }
    }

    //从 C++ 传入的 UTF-8 指针读取字符串。
    private static unsafe string ReadUtf8(byte* text, int length)
    {
        if (text == null || length <= 0) return string.Empty;
        return InteropText.DecodeUtf8(new ReadOnlySpan<byte>(text, length));
    }

    //读取以 NUL 分隔并与 Ens 选择列表对齐的 UTF-8 字符串。
    private static unsafe IReadOnlyList<string> ReadUtf8List(byte* value, int length, int expectedCount)
    {
        if (value == null || length <= 0 || expectedCount <= 0) return [];
        List<string> result = new(expectedCount);
        int start = 0;
        for (int index = 0; index < length && result.Count < expectedCount; ++index)
        {
            if (value[index] != 0) continue;
            result.Add(InteropText.DecodeUtf8(new ReadOnlySpan<byte>(value + start, index - start)));
            start = index + 1;
        }
        if (start < length && result.Count < expectedCount)
        {
            result.Add(InteropText.DecodeUtf8(new ReadOnlySpan<byte>(value + start, length - start)));
        }
        while (result.Count < expectedCount) result.Add(string.Empty);
        return result;
    }

    //把 UTF-8 文本写入 C++ 提供的缓冲区。
    private static unsafe void WriteUtf8(byte* buffer, int bufferSize, string text)
    {
        if (buffer == null || bufferSize <= 0) return;

        Span<byte> output = new(buffer, bufferSize);
        output.Clear();
        InteropText.WriteUtf8Terminated(text.AsSpan(), output);
    }

    //在读取 C++ Editor 函数表前验证托管 ABI 的固定尺寸。
    private static unsafe void ValidateNativeApiLayout()
    {
        ValidateFunctionTable<EditorGuiNativeApi>(nameof(EditorGuiNativeApi), 100);
        ValidateFunctionTable<EditorApplicationNativeApi>(nameof(EditorApplicationNativeApi), 16);
        ValidateFunctionTable<EditorGizmoApi>(nameof(EditorGizmoApi), 9);
        ValidateFunctionTable<EditorPanelNativeApi>(nameof(EditorPanelNativeApi), 3);
        ValidateFunctionTable<EditorAssetNativeApi>(nameof(EditorAssetNativeApi), 21);
        ValidateFunctionTable<EditorComponentNativeApi>(nameof(EditorComponentNativeApi), 25);
        ValidateFunctionTable<EditorLogNativeApi>(nameof(EditorLogNativeApi), 5);
        ValidateFunctionTable<EditorProfilerNativeApi>(nameof(EditorProfilerNativeApi), 8);
        ValidateFunctionTable<EditorAssetReimportNativeApi>(nameof(EditorAssetReimportNativeApi), 2);
        ValidateFunctionTable<EditorInputNativeApi>(nameof(EditorInputNativeApi), 2);
        ValidateFunctionTable<EditorManagedApi>(nameof(EditorManagedApi), 199);
        if (Marshal.OffsetOf<EditorManagedApi>(nameof(EditorManagedApi.GetWorldEnsState)).ToInt32() != 196 * IntPtr.Size
            || Marshal.OffsetOf<EditorManagedApi>(nameof(EditorManagedApi.ReadEnsHeader)).ToInt32() != 197 * IntPtr.Size
            || Marshal.OffsetOf<EditorManagedApi>(nameof(EditorManagedApi.RestoreEnsReferences)).ToInt32() != 198 * IntPtr.Size)
            throw new TypeLoadException("Editor Ens hierarchy ABI layout mismatch.");
        if (Marshal.OffsetOf<EditorManagedApi>(nameof(EditorManagedApi.GetMeshDynamicBatching)).ToInt32() != 193 * IntPtr.Size
            || Marshal.OffsetOf<EditorManagedApi>(nameof(EditorManagedApi.SetMeshDynamicBatching)).ToInt32() != 194 * IntPtr.Size)
            throw new TypeLoadException("Editor mesh batching ABI layout mismatch.");
        ValidateSize<EditorTextAbi>(nameof(EditorTextAbi), 16);
        ValidateSize<EditorValueAbi>(nameof(EditorValueAbi), 24);
        ValidateSize<EditorPropertyAbi>(nameof(EditorPropertyAbi), 80);
        //尺寸相同也可能字段次序不同，把新增字段的位置一并钉住
        if (Marshal.OffsetOf<EditorPropertyAbi>(nameof(EditorPropertyAbi.TypeName)).ToInt32() != 32
            || Marshal.OffsetOf<EditorPropertyAbi>(nameof(EditorPropertyAbi.Value)).ToInt32() != 48)
            throw new TypeLoadException("EditorPropertyAbi ABI layout mismatch.");
        ValidateSize<EditorComponentSnapshotAbi>(nameof(EditorComponentSnapshotAbi), 32);
        ValidateSize<EditorRectPrimitive>(nameof(EditorRectPrimitive), 36);
        ValidateSize<EditorScenePickHit>(nameof(EditorScenePickHit), 20);
        ValidateSize<EditorGizmoEdit>(nameof(EditorGizmoEdit), 92);
        ValidateSize<ProfileEvent>(nameof(ProfileEvent), 40);
        ValidateSize<ProfileGpuEvent>(nameof(ProfileGpuEvent), 24);
        ValidateSize<ProfileFrameSummary>(nameof(ProfileFrameSummary), 104);
        if (Marshal.OffsetOf<ProfileFrameSummary>(nameof(ProfileFrameSummary.DrawCallCount)).ToInt32() != 100
            || Marshal.OffsetOf<ProfileFrameSummary>(nameof(ProfileFrameSummary.GpuEventCount)).ToInt32() != 88
            || Marshal.OffsetOf<ProfileGpuEvent>(nameof(ProfileGpuEvent.StartMicroseconds)).ToInt32() != 8
            || Marshal.OffsetOf<EditorManagedApi>(nameof(EditorManagedApi.CopyProfilerGpuEvents)).ToInt32() != 195 * IntPtr.Size)
            throw new TypeLoadException("Editor GPU profiler ABI layout mismatch.");
    }

    //验证全由函数指针槽组成的函数表尺寸。
    private static unsafe void ValidateFunctionTable<T>(string name, int slotCount) where T : unmanaged
    {
        int expectedSize = checked(slotCount * IntPtr.Size);
        if (sizeof(T) != expectedSize)
            throw new TypeLoadException($"{name} ABI size mismatch: expected {expectedSize}, actual {sizeof(T)}.");
    }

    //验证结构体的托管布局与原生侧一致。
    private static unsafe void ValidateSize<T>(string name, int expectedSize) where T : unmanaged
    {
        if (sizeof(T) != expectedSize)
            throw new TypeLoadException($"{name} ABI size mismatch: expected {expectedSize}, actual {sizeof(T)}.");
    }
}
