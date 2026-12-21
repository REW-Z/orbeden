#pragma once

#include "Application.h"
#include "Defines/types.h"

#include <chrono>

//性能采样分类，按采样名前缀推导
enum class ProfileCategory : int32
{
    Other = 0,
    Script = 1,
    Render = 2,
    Physics = 3,
    FileIO = 4,
    Editor = 5,
    Capacity = 6,
};

//性能采样数据
struct ProfileSample
{
public:
    const char* name = nullptr;
    int64 timeTotalMicroseconds = 0;
    int32 invokeCount = 0;
    int32 nameLength = 0;

    ProfileSample* parent = nullptr;
    ProfileSample* firstChild = nullptr;
    ProfileSample* lastChild = nullptr;
    ProfileSample* next = nullptr;

    //以下字段只供按帧采集使用，追加在末尾保持已有字段偏移不变
    int32 nameId = -1;
    int32 nodeId = -1;
    int32 depth = 0;
    int32 frameEventIndex = -1;
    int32 frameEventSlot = -1;
    int32 category = 0;
};

//一帧内的一次采样调用
struct ProfileEvent
{
    int32 nameId = -1;
    int32 nodeId = -1;
    int32 parentNodeId = -1;
    int32 category = 0;
    int32 depth = 0;
    int64 startMicroseconds = 0;
    int64 durationMicroseconds = 0;
};

//GPU 检查点之间的时间区间
struct ProfileGpuEvent
{
    int32 nameId = -1;
    float64 startMicroseconds = 0;
    float64 durationMicroseconds = 0;
};

//GPU 计时结果状态
enum class ProfileGpuStatus : int32
{
    Unavailable = 0,
    Pending = 1,
    Ready = 2,
};

//一帧的采样摘要
struct ProfileFrameSummary
{
    int64 frameIndex = 0;
    int64 deltaTimeMicroseconds = 0;
    int64 categoryMicroseconds[6] = {};
    int64 rootMicroseconds = 0;

    //限帧等待：帧率节流主动睡掉的时间，与"其它未计时间"分开统计
    int64 waitMicroseconds = 0;

    int32 eventCount = 0;
    int32 droppedEventCount = 0;
    int32 gpuEventCount = 0;
    int32 droppedGpuEventCount = 0;
    ProfileGpuStatus gpuStatus = ProfileGpuStatus::Unavailable;

    //游戏绘制提交次数，包含游戏 UI，实例化绘制计为一次
    int32 drawCallCount = 0;
};

//性能剖析器
class Profiler : public IEngineSystem
{
private:
    static ProfileSample* currentSample;
    static ProfileSample* headSample;
    static ProfileSample* tailSample;

public:
    //应用关闭时写出并清空采样数据
    void OnShutdown() override;

    //开始采样
    static ProfileSample* StartSample(const char* name);
    //按完整字节范围读取名称，无需结尾零字符
    static ProfileSample* StartSample(const char* name, int32 length);

    //保存采样
    static void StoreSample(const char* name, int64 elapsedMicroseconds, ProfileSample* sample);

    //写入剖析日志
    static void WriteProfileLog(const char* path = "./Log/profilerLog.txt");

    //清空采样数据与帧历史
    static void Clear();

    //开始新的一帧
    static void NewFrame();

    //结束当前帧，记录这一帧自身的耗时
    static void EndFrame();

    //累加当前帧的限帧等待时间
    static void AddFrameWait(int64 microseconds);

    //累加当前帧一次实际提交的绘制
    static void RecordDrawCall();

    //开关按帧采集，停止时保留已采集的数据供查看
    static void SetCapturing(bool value);

    //判断是否正在按帧采集
    static bool IsCapturing();

    //读取当前采集帧编号
    static int64 GetCaptureFrameIndex();
    //读取采集历史的代次
    static uint64 GetCaptureGeneration();
    //驻留 GPU 检查点名称
    static int32 GetGpuNameId(const char* name);
    //标记原始帧的 GPU 计时结果待回填
    static void MarkGpuPending(uint64 generation, int64 frameIndex);
    //回填原始帧的 GPU 计时结果
    static void StoreGpuEvents(uint64 generation, int64 frameIndex, const ProfileGpuEvent* events, int32 count, int32 dropped);
    //拷贝指定帧的 GPU 检查点区间
    static int32 CopyFrameGpuEvents(int64 frameIndex, ProfileGpuEvent* output, int32 capacity);

    //释放采集缓冲并清空帧历史
    static void ReleaseCapture();

    //清空帧历史，不动采样树
    static void ClearFrames();

    //读取帧历史的帧序号范围，返回窗口内的帧数
    static int32 GetFrameRange(int64& oldestFrame, int64& newestFrame);

    //拷贝帧摘要，按帧序号升序，返回写入数量
    static int32 CopyFrameSummaries(ProfileFrameSummary* output, int32 capacity);

    //拷贝指定帧的采样事件，返回写入数量
    static int32 CopyFrameEvents(int64 frameIndex, ProfileEvent* output, int32 capacity);

    //读取名字驻留表的条数
    static int32 GetNameCount();

    //按编号拷贝采样名，返回完整 UTF-8 字节数，不含结尾零字符
    static int32 CopyName(int32 nameId, char* text, int32 capacity);
};

//在当前作用域排除编辑器绘制计数
class ScopedDrawCallExclusion
{
public:
    //按指定条件暂停当前线程的绘制计数
    explicit ScopedDrawCallExclusion(bool exclude = true);
    //恢复进入作用域前的绘制计数状态
    ~ScopedDrawCallExclusion();
    ScopedDrawCallExclusion(const ScopedDrawCallExclusion&) = delete;
    ScopedDrawCallExclusion& operator=(const ScopedDrawCallExclusion&) = delete;

private:
    bool previouslyExcluded;
};

//自动作用域采样
class AutoProfile
{
private:
    const char* name = nullptr;
    ProfileSample* sample = nullptr;
    std::chrono::steady_clock::time_point startTime;

public:
    //开始作用域采样
    AutoProfile(const char* str);

    //结束作用域采样
    ~AutoProfile();
};

//按采样名前缀推导分类，名字用前缀标记区间：Script/、Render/、Physics/、FileIO/、Editor/
#define ORBEDEN_PROFILE_JOIN_INNER(a, b) a##b
#define ORBEDEN_PROFILE_JOIN(a, b) ORBEDEN_PROFILE_JOIN_INNER(a, b)
#define PROFILE(name) AutoProfile ORBEDEN_PROFILE_JOIN(profileScope, __LINE__)(name)
