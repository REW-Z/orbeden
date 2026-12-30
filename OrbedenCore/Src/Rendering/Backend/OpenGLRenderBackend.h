#pragma once

#include "Rendering/Backend/OpenGLContext.h"
#include "Rendering/Backend/RenderBackend.h"

#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

//OpenGL 渲染后端
class OpenGLRenderBackend : public RenderBackend
{
private:
    enum class UniformValueType : uint8
    {
        None,
        Matrix4,
        Vector3,
        Color,
        Int,
        Float,
    };

    struct UniformState
    {
        int32 location = -1;
        UniformValueType type = UniformValueType::None;
        uint8 value[16 * sizeof(float32)] = {};
    };

    struct UniformNameHash
    {
        using is_transparent = void;

        //直接计算 uniform 名称的哈希
        usize operator()(std::string_view name) const noexcept { return std::hash<std::string_view>{}(name); }
    };

    struct ProgramUniformState
    {
        bool hasDrawParameters = false;
        bool storageDrawParameters = false;
        std::unordered_map<std::string, UniformState*, UniformNameHash, std::equal_to<>> names;
        //不同名称可能指向同一 uniform 位置
        std::unordered_map<int32, UniformState> locations;
    };

    struct Readback
    {
        uint32 target = 0;
        uint32 buffer = 0;
        usize capacity = 0;
        usize bytes = 0;
        void* fence = nullptr;
    };
    List<Readback> readbacks;

    //保存并恢复像素打包状态，目标可以是主机内存或像素缓冲
    bool PackColorPixels(GpuRenderTargetID target, usize bytes, uint32 buffer, void* destination);

    OpenGLContext context;
    uint32 storageInstanceCapacity = 0;
    int32 storageAlignment = 1;
    int32 uniformAlignment = 1;
    struct ComputeProgram
    {
        uint32 id = 0;
        uint32 textureMask = 0;
        int32 groupBase = -1;
    };
    std::unordered_map<std::string, ComputeProgram> computePrograms;
    std::map<std::weak_ptr<const IndirectBatch>, uint32, std::owner_less<>> indirectBuffers;
    uint32 drawParameterBuffer = 0;
    void* clipControlFunction = nullptr;
    bool reversedDepth = false;
    GpuShaderProgramID currentShaderProgram;
    GpuVertexInputID currentVertexInput;
    uint32 currentTextureSlot = 0;
    bool depthTestEnabled = false;
    bool depthWriteEnabled = false;
    bool blendEnabled = false;
    DepthCompare depthCompare = DepthCompare::Less;
    CullMode cullMode = CullMode::None;
    //实例化能力，初始化时按 GL_MAX_VERTEX_ATTRIBS 判定一次
    bool instancingSupported = false;
    //硬件各向异性过滤上限，1 表示不支持
    float32 maximumAnisotropy = 1.0f;
    //片元纹理槽上限，初始化时按 GL_MAX_TEXTURE_IMAGE_UNITS 查询一次
    uint32 fragmentTextureUnitCount = 0;
    //当前混合方程，BeginFrame 重设为 Alpha 基线
    BlendMode blendMode = BlendMode::Alpha;
    bool rasterStateValid = false;
    PolygonMode polygonMode = PolygonMode::Fill;
    bool depthBiasEnabled = false;
    float32 depthBiasSlope = 0.0f;
    float32 depthBiasConstant = 0.0f;
    //当前顶点输入绑定的实例缓冲及其字节偏移，用于绘制前校验范围
    GpuVertexBufferID boundInstanceBuffer;
    usize boundInstanceOffset = 0;
    std::unordered_map<uint32, uint32> renderTargetColorAttachments;
    std::unordered_map<uint32, GpuRenderTargetFormat> renderTargetFormats;
    std::unordered_map<uint32, uint32> indexBufferCounts;
    //顶点/索引缓冲的容量字节数，流式上传据此拒绝越界请求
    std::unordered_map<uint32, usize> vertexBufferCapacities;
    std::unordered_map<uint32, usize> indexBufferCapacities;
    std::unordered_map<uint32, uint32> vertexInputIndexBuffers;
    std::unordered_map<uint32, uint32> vertexInputIndexCounts;
    std::unordered_map<uint32, GpuVertexLayout> vertexInputLayouts;
    std::unordered_map<uint32, uint32> boundTexture2Ds;
    std::unordered_map<uint32, uint32> boundCubeTextures;
    //按程序保存 uniform 位置和最近提交值
    std::unordered_map<uint32, ProgramUniformState> programUniforms;
    ProgramUniformState* currentUniforms = nullptr;

public:
    //释放后端持有的 GPU 资源
    ~OpenGLRenderBackend() override { Shutdown(); }
    bool Initialize(IWindow* window) override;
    bool SupportsReversedDepth() const override { return clipControlFunction != nullptr; }
    void Shutdown() override;
    void BeginFrame() override;
    void EndFrame() override;
    void BeginPass(const RenderPassDesc& desc) override;
    void EndPass() override;
    //仅在录制期间等待此前 OpenGL 工作完成并记录 CPU 阻塞耗时
    void WaitForIdle() override;
    void Present() override;
    GpuSurfaceID CreateSurface(IWindow* window) override;
    void DeleteSurface(GpuSurfaceID id) override;
    void SetSurface(GpuSurfaceID id) override;
    void SetScissor(bool enabled, int32 x, int32 y, int32 width, int32 height) override;

    GpuVertexBufferID CreateVertexBuffer(const GpuBufferDesc& desc) override;
    void DeleteVertexBuffer(GpuVertexBufferID id) override;
    GpuIndexBufferID CreateIndexBuffer(const GpuBufferDesc& desc) override;
    void DeleteIndexBuffer(GpuIndexBufferID id) override;
    GpuVertexInputID CreateVertexInput(const GpuVertexInputDesc& desc) override;
    void DeleteVertexInput(GpuVertexInputID id) override;
    GpuTextureID CreateTexture(const GpuTextureDesc& desc) override;
    void DeleteTexture(GpuTextureID id) override;
    bool UploadTextureRegion(GpuTextureID id, int32 x, int32 y, int32 width, int32 height,
        int32 channels, const uint8* pixels, int32 rowStride) override;
    bool ReadDepthPixel(GpuRenderTargetID target, int32 x, int32 y, float32& depth) override;
    //读取线性 RGBA8 颜色附件的第零级
    bool ReadColorPixels(GpuRenderTargetID target, std::span<uint8> pixels) override;
    //登记颜色基级的异步传输，每个目标最多一个未完成请求
    bool RequestColorReadback(GpuRenderTargetID target, usize bytes) override;
    //完成时复制至目标数组，1 已完成、0 等待中、-1 请求无效
    int32 PollColorReadback(GpuRenderTargetID target, List<uint8>& pixels) override;
    //撤销接收方对暂存缓冲的占用
    void CancelColorReadback(GpuRenderTargetID target) override;
    GpuDepthTextureID CreateDepthTexture(const GpuDepthTextureDesc& desc) override;
    void DeleteDepthTexture(GpuDepthTextureID id) override;
    GpuCubeTextureID CreateCubeTexture(const GpuCubeTextureDesc& desc) override;
    void DeleteCubeTexture(GpuCubeTextureID id) override;
    GpuRenderTargetID CreateRenderTarget(const GpuRenderTargetDesc& desc) override;
    /// <summary>更新渲染目标的深度附件。</summary>
    void AttachRenderTargetDepthTexture(GpuRenderTargetID target, GpuDepthTextureID depthTexture) override;
    void DeleteRenderTarget(GpuRenderTargetID id) override;
    GpuTextureID GetRenderTargetColorTexture(GpuRenderTargetID id) const override;
    void GenerateRenderTargetMipmaps(GpuRenderTargetID id) override;
    bool CopyRenderTarget(const GpuRenderTargetCopyDesc& desc) override;
    GpuShaderProgramID CreateShaderProgram(const GpuShaderProgramDesc& desc) override;
    void DeleteShaderProgram(GpuShaderProgramID id) override;
    bool HasShaderParameter(GpuShaderProgramID program, const char* name) override;

    void OnBindShaderProgram(GpuShaderProgramID id) override;
    void BindVertexInput(GpuVertexInputID id) override;
    void BindTexture(uint32 slot, GpuTextureID id) override;
    void BindDepthTexture(uint32 slot, GpuDepthTextureID id) override;
    void BindCubeTexture(uint32 slot, GpuCubeTextureID id) override;
    uint32 GetInstanceCapacity(GpuShaderProgramID program) const override;
    bool BindDrawParameters(std::span<const DrawParameterData> data, usize& uploadedBytes) override;
    DrawParameterLayout GetDrawParameterLayout(GpuShaderProgramID program) const override;
    bool BindDrawParameterRange(GpuVertexBufferID id, usize byteOffset, usize count) override;
    void DrawIndexed(uint32 indexStart, uint32 indexCount) override;
    bool DispatchAndDrawIndexed(const std::shared_ptr<const IndirectBatch>& batch, std::span<const float32> header,
        std::span<const GpuComputeDispatch> dispatches = {}) override;
    void DrawIndexedInstanced(uint32 indexStart, uint32 indexCount, uint32 instanceCount) override;

    bool SupportsInstancing() const override;
    uint32 GetFragmentTextureUnitCount() const override;
    bool UploadVertexBuffer(GpuVertexBufferID id, const void* data, usize size, usize capacity) override;
    bool UploadIndexBuffer(GpuIndexBufferID id, const uint32* data, uint32 count, uint32 capacity) override;
    bool BindInstanceBuffer(GpuVertexBufferID id, usize byteOffset) override;

private:
    void SetUniformMatrix4(const char* name, const matrix4x4& value);
    void SetUniformVector3(const char* name, const vector3& value);
    void SetUniformColor(const char* name, const color& value);
    void SetUniformInt(const char* name, int32 value);
    void SetUniformFloat(const char* name, float32 value);
    void SetDepthTest(bool enabled);
    void SetDepthCompare(DepthCompare compare);
    void SetDepthWrite(bool enabled);
    void SetBlend(bool enabled);
    void SetBlendMode(BlendMode mode);
    void SetCullMode(CullMode mode);
    //提交参数块与绘制状态
    void ApplyDrawState();
    //提交当前着色器参数
    void ApplyParameters();
    IWindow* window = nullptr;
    uint32 currentSurface = 0;
    uint32 nextSurface = 1;
    uint32 nextVertexInput = 1;
    std::unordered_map<uint32, IWindow*> surfaces;
    std::unordered_set<uint32> pendingSurfaces;
    std::unordered_map<uint32, GpuVertexInputDesc> vertexInputDescriptions;
    std::unordered_map<uint32, std::unordered_map<uint32, uint32>> vertexArrays;
    struct TextureInfo { int32 width, height, channels; bool mipmaps; };
    std::unordered_map<uint32, TextureInfo> textureInfo;
    std::unordered_set<uint32> ownedTextures;
    //创建当前窗口的原生顶点输入
    uint32 CreateVertexArray(const GpuVertexInputDesc& desc);
    //获取当前窗口的原生顶点输入
    uint32 GetVertexArray(GpuVertexInputID id);
    void ActivateTextureSlot(uint32 slot);
    void BindTexture2D(uint32 slot, uint32 texture);
    void InvalidateTexture2D(uint32 texture);
    //获取指定程序的 uniform 缓存
    UniformState* GetUniformState(GpuShaderProgramID program, const char* name);
    //缓存变化的 uniform 值并返回待提交位置
    int32 UpdateUniformValue(const char* name, UniformValueType type, const void* data, usize size);

    //按容量分配或覆盖顶点缓冲存储
    bool WriteVertexBuffer(uint32 buffer, const void* data, usize size, usize capacity);
    //按容量分配或覆盖索引缓冲存储，并刷新引用它的顶点输入缓存
    bool WriteIndexBuffer(uint32 buffer, const uint32* data, uint32 count, uint32 capacity);
    //在实例化绘制前校验索引范围、实例缓冲范围和 GL 上界，失败时写入日志
    bool ValidateInstancedRange(uint32 indexStart, uint32 indexCount, uint32 instanceCount);
};
