/**
 * @file rxInternal.h
 * @brief RT 层内部结构：Runtime / Surface / Session
 *
 * 这一层把公共 ABI（include/render/renderx.h，全 POD、零 STL）翻译成
 * 内部 RHI 调用。翻译边界只在本目录内，公共头里看不到任何 RHI 类型。
 *
 * 与被替换掉的 rendererRuntime/rendererSession 的结构性差异：
 *
 * 1. **一个 Runtime = 一个设备 + N 个 Surface**。旧 Runtime 的
 *    RuntimeDesc 里带 nativeWindowHandle/width/height，设备与窗口一对一
 *    绑死；第二个窗口只能再建一个 Runtime，于是各自持有一份 2048x2048
 *    字体图集与全套管线。窗口参数现在下移到 SurfaceDesc。
 * 2. **句柄是世代式的**（core/slotMap）。旧实现用 `unordered_map<uint64,...>`
 *    + 单调递增 id，句柄无校验、非法值直接解引用；Runtime/Session 句柄
 *    更是裸 `reinterpret_cast` 指针。
 * 3. **管线不再每帧 push_back**。旧 resolvePipeline 每帧每笔命令都往
 *    m_pipelines 追加一个重复句柄，且 destroy 时与 PipelineStateManager
 *    重复销毁同一批句柄（双重释放）。这里按 (格式, 空间, 拓扑, 状态)
 *    做键缓存，只建一次。
 * 4. **pushConstants 取代字符串 uniform**。所有 RT shader 共用一个
 *    std140 块 PushConstants（见 kPushConstantBytes），Session 每帧写一次。
 */
#pragma once

#include "render/renderx.h"

#include "core/slotMap.h"
#include "rhi/rhiCommandList.h"
#include "rhi/rhiGpuDevice.h"
#include "rhi/rhiLog.h"
#include "rhi/rhiSurface.h"
#include "rt/rxIncremental.h"

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace Render::RT::detail
{

    /**
     * @brief MSAA 采样数归一化：只接受 1/2/4/8，且不超过后端上限。
     *
     * 0（旧调用方的零初始化）与任何非法值都按 1 处理，即「关闭 MSAA」，
     * 保证引入采样数前的行为完全不变。上限不是 2 的幂（或 < 2）时按
     * 关闭处理——宁可没有抗锯齿，也不要附件与管线采样数不一致。
     */
    constexpr uint32_t normalizeSampleCount(uint32_t requested, uint32_t maxSupported) noexcept
    {
        const uint32_t valid = (requested == 2 || requested == 4 || requested == 8) ? requested : 1;
        if (valid <= 1)
        {
            return 1;
        }
        if (maxSupported < 2)
        {
            return 1;
        }
        // 上限本身可能不是 2/4/8（例如 16）：取不超过上限的最大合法档位
        if (valid > maxSupported)
        {
            return maxSupported >= 8 ? 8 : (maxSupported >= 4 ? 4 : 2);
        }
        return valid;
    }

    /**
     * @brief 所有 RT shader 共用的 pushConstant 块（std140 布局）
     *
     * 与 shader 里的 `layout(std140) uniform PushConstants` 逐字段对应。
     * 任何一侧改动都必须同步另一侧——std140 不会报错，只会算出错误的偏移。
     *
     * 布局分两段：
     *   0..79    2D 与 3D 共用：uView 0..63（mat4，16 对齐）、
     *            uViewport 64..71（vec2，8 对齐）、uPointSize 72..75、uPad0 76..79
     *   80..127  3D 材质段，只有 Mesh3D / Mesh3DWire 的着色器会读取
     *
     * 全部着色器（含 2D）都声明完整的 128 字节块，声明只有 rx_push_constants.glsl
     * 一处。让 2D 只声明前 80 字节在 GL 上虽然合法，但等于把「同一块有两种长度」
     * 引入构建期，日后插入字段时两种声明的偏移会悄悄错位。
     *
     * 光照**不在这里**：它是逐 pass 而非逐命令的量，160 字节挂在每条命令上纯属浪费，
     * 走 FrameUniforms（1 号 UBO），见下方。
     */
    struct PushConstants
    {
        float view[16]{};      ///< 列主序；Screen 空间管线忽略此值
        float viewport[2]{};   ///< 视口像素尺寸，屏幕空间与 WorldPinned 需要
        float pointSize = 1.0f;
        /**
         * 显式占位，让 C++ 结构体尺寸与 std140 的「块尺寸向上取整到 16 的倍数」
         * 一致。曾是 uSdfScale：旧文本管线名为 SDF，图集里却是 stb_truetype
         * 的覆盖率位图，片元还对它做 smoothstep（等于硬阈值化，反而削掉了
         * 抗锯齿边缘）。字形改走 R8 覆盖率 + 直接取 alpha 后该字段再无消费方。
         */
        float pad0 = 0.0f;

        // ---- 3D 材质段（偏移 80 起）----
        // std140 要求 vec3/vec4 按 16 字节对齐，字段顺序不能随意调整：
        //   matDiffuse  @80  （80 = 5*16，天然对齐）
        //   matAmbient  @96  + pad1 @108
        //   matSpecular @112 + matShininess @124（float 可以塞进同一个 16 字节槽）
        float matDiffuse[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
        float matAmbient[3]{};
        float pad1 = 0.0f;
        float matSpecular[3]{};
        float matShininess = 1.0f;
    };
    static_assert(sizeof(PushConstants) == 128, "PushConstants must match the std140 block in the shaders");
    static_assert(offsetof(PushConstants, matDiffuse) == 80, "3D material block must start at offset 80");
    static_assert(offsetof(PushConstants, matSpecular) == 112, "std140 requires vec3 to be 16-byte aligned");

    constexpr uint32_t kPushConstantBytes = sizeof(PushConstants);

    /**
     * @brief 逐 pass 的 uniform 块（1 号 UBO，块名 FrameUniforms，std140）
     *
     * 目前只承载 3D 光照。放这里而不是 PushConstants 的理由：光照在一帧内不变，
     * 而 PushConstants 会在每次换管线/换材质时重推——把 160 字节挂上去等于
     * 每条命令都重传一遍常量。
     *
     * 与公共 ABI 的 Lighting3DDesc 完全同构，因此可以直接 memcpy；
     * 字段布局同时必须与 rx_lighting_3d.glsl 的 std140 块逐字节一致。
     */
    struct FrameUniforms
    {
        Lighting3DDesc lighting{};
    };
    static_assert(sizeof(FrameUniforms) == 160, "FrameUniforms must match the std140 block in the shaders");

    constexpr uint32_t kFrameUniformBytes = sizeof(FrameUniforms);

    /**
     * FrameUniforms 的槽位：(set = 0, binding = 1)。
     *
     * binding 0 不可用：GL 后端把 pushConstant 落在 0 号 UBO binding point
     * （见 glDevice.h 的 kPushConstantBinding），用户声明的 UniformBuffer
     * 从 1 开始顺序分配。glName 必须与 shader 里的块名逐字符一致，
     * 否则 GL 后端找不到 block、绑定静默失效。
     */
    constexpr uint32_t kFrameUniformBinding = 1;
    constexpr const char* kFrameUniformBlockName = "FrameUniforms";
    /// 光照 UBO 的帧轮转深度：与后端 maxFramesInFlight 对齐（下限 2）。
    /// 单缓冲时，Metal 3 帧 in flight 下本帧的 CPU 直写会踩到 GPU 仍在
    /// 读取的上一/上上帧数据（§4.10：随机错光/闪烁，无报错）。
    constexpr uint32_t kFrameUniformMaxFrames = 4;
    /// 单帧 UBO 的对齐步长：Metal 的 uniformBufferOffsetAlignment 上限是 256，
    /// 取最大对齐可以覆盖全部后端（GL/Null 按 256 对齐同样合法）。
    constexpr uint32_t kFrameUniformStride = 256;
    static_assert(kFrameUniformBytes <= kFrameUniformStride, "FrameUniforms exceeds the per-frame UBO stride");

    /// 顶点格式对应的属性布局，供建管线时展开
    struct VertexLayout
    {
        RHI::VertexAttribute attributes[3]{};
        uint32_t attributeCount = 0;
        uint32_t stride = 0;
    };

    /// 某顶点格式 + 空间对应的内建 shader 名
    struct ShaderPair
    {
        const char* vertex = nullptr;
        const char* fragment = nullptr;
    };

    struct Runtime;
    struct Surface;
    struct Session;
    /// 保留式绘制列表解析出来的批次（定义见 rxIncremental.h）。Session 只按
    /// 指针使用它，因此这里前置声明即可。
    struct ResolvedBatch;

    /// 公共日志回调 → RHI 日志回调的桥。
    /// 两侧的 LogLevel 是不同的枚举类型（公共 ABI 与内部 RHI 必须独立演进），
    /// 布局虽相同但不能用函数指针强转——那是未定义行为，且会触发
    /// -Wcast-function-type-mismatch。用一个静态桥函数显式翻译。
    struct LogBridge
    {
        rxLogCallback callback = nullptr;
        void* userData = nullptr;

        static void forward(RHI::LogLevel level, const char* message, void* userData);
    };

    // ==================== Runtime ====================

    /**
     * @brief 瞬态环形缓冲
     *
     * 每帧顶点流的分配器。实现要点：
     * - CPU 侧影子内存 + 帧末上传，不依赖持久映射，因此 Null 后端与
     *   不支持 GL_MAP_PERSISTENT_BIT 的驱动上行为一致。
     * - 多段轮转（段数 ≥ 后端 maxFramesInFlight，下限 2）：本帧写第 N 段时
     *   GPU 可能还在读之前某帧的段。段数必须覆盖 CPU 领先 GPU 的最大帧数，
     *   否则覆写仍被读取的段会让画面随机缺块。旧实现固定两段，而 Metal
     *   声明 3 帧 in flight——第 N 帧会与 N-2 帧撞段。
     * - 容量不足时为该次分配单独开一个缓冲，帧末释放，而不是回绕覆盖
     *   已提交的命令（回绕覆盖的表现是「画面随机少一部分」，极难定位）。
     */
    class TransientRing
    {
    public:
        /// owner 提供设备与日志出口；溢出缓冲也要在 owner 的句柄表里登记
        /// segmentCount：环的段数，必须 ≥ 后端 maxFramesInFlight（CPU 最多领先
        /// GPU 的帧数），否则第 N 帧会覆写 GPU 仍在读取的段——画面随机缺块。
        bool initialize(Runtime* owner, uint64_t capacityBytes, uint32_t segmentCount = 2);
        void shutdown();

        /// 切换到下一段并重置游标，释放上一帧的溢出缓冲
        void beginFrame();
        /// 分配 sizeBytes 字节；失败时 out->cpuPtr 为空
        bool allocate(uint64_t sizeBytes, TransientAlloc* out);
        /// 把本帧写入的区间上传到 GPU。每次 Submit 前调用。
        void flush();

        uint64_t usedBytesThisFrame() const { return m_cursor - m_segmentBase; }
        /// 单段容量（环总量 = 本值 × kSegmentCount）
        uint64_t capacityBytes() const { return m_capacity; }
        /// 历史峰值用量（跨帧），用于判断容量是否够用
        uint64_t highWaterBytes() const { return m_highWater; }
        BufferHandle publicHandle() const { return m_publicHandle; }
        RHI::BufferHandle rhiBuffer() const { return m_buffer; }
        void setPublicHandle(BufferHandle handle) { m_publicHandle = handle; }

    private:
        Runtime* m_owner = nullptr;
        RHI::IGpuDevice* m_device = nullptr;
        RHI::RhiLogger m_log;
        RHI::BufferHandle m_buffer{};
        BufferHandle m_publicHandle = BufferHandle::Invalid;
        std::vector<uint8_t> m_staging;
        uint64_t m_capacity = 0;       ///< 单段容量
        uint64_t m_segmentBase = 0;    ///< 当前段起始偏移
        uint64_t m_cursor = 0;         ///< 当前写入位置（绝对偏移）
        uint64_t m_flushed = 0;        ///< 已上传到的位置
        uint32_t m_segment = 0;
        /// 历史峰值用量（跨帧）。容量该给多大是个需要实测回答的问题，
        /// 因此这里留一个可读的峰值，而不是只在溢出时才后知后觉。
        uint64_t m_highWater = 0;
        /// 段数在 initialize 时按后端 maxFramesInFlight 对齐（下限 2）
        uint32_t m_segmentCount = 2;
        static constexpr uint32_t kMinSegmentCount = 2;

        /// 容量不足时的溢出缓冲，帧末统一释放
        struct Overflow
        {
            RHI::BufferHandle buffer{};
            BufferHandle publicHandle = BufferHandle::Invalid;
            std::vector<uint8_t> staging;
        };
        std::vector<Overflow> m_overflow;

        /**
         * @brief 销毁全部溢出缓冲，并从 owner 的公共句柄表里摘除它们
         *
         * 摘除公共句柄不是可省略的收尾动作：句柄表在 `Runtime::destroy()` 末尾
         * 会被统一遍历并逐个 `destroyBuffer`，表里若还留着已销毁的 RHI 句柄，
         * 就是一次双重销毁（表现为 `destroyBuffer: 句柄已失效（重复销毁？）`）。
         * beginFrame 与 shutdown 都要走这条路径，故收敛成一处。
         */
        void releaseOverflowBuffers();
    };

    /**
     * 深度与填充状态。
     *
     * 2D 全程不需要深度（顺序由排序键决定），因此 resolvePipeline 过去把
     * 「深度关、实心填充」写死成常量。3D 打破了这个前提：网格要开深度测试
     * 与深度写入，选中高亮要 LessEqual + 不写深度，线框要 Wireframe。
     * 与其在 resolvePipeline 上继续加平铺参数，不如把这组状态提成一个显式
     * 的结构，由顶点格式给出默认值、内建管线表按需覆盖。
     */
    struct PipelineStateHint
    {
        uint8_t depthTest = 0;
        uint8_t depthWrite = 0;
        DepthFunc depthFunc = DepthFunc::LessEqual;
        FillMode fillMode = FillMode::Solid;
        /// 深度偏移。两者都为 0 表示关闭，见 PipelineDesc::depthBiasConstant。
        float depthBiasConstant = 0.0f;
        float depthBiasSlope = 0.0f;
        /// 是否开启颜色混合。默认开（2D 覆盖层现状），3D 不透明网格显式关掉。
        uint8_t blendEnable = 1;
    };

    /// 管线缓存键：同一组状态只建一条管线
    struct PipelineKey
    {
        VertexFormat vertexFormat = VertexFormat::P3C3;
        RenderSpace space = RenderSpace::World;
        PrimitiveTopology topology = PrimitiveTopology::Triangles;
        /**
         * 颜色附件的像素格式。
         *
         * **必须进缓存键**：MTLRenderPipelineState / VkPipeline 在创建时就把
         * 附件格式烘进对象，绑到格式不同的 RenderPass 上会被后端直接拒绝——
         * Metal 在 setRenderPipelineState 时报 validation 错误，录制期却
         * 静默失效，表现为「管线建出来了、绘制也提交了，画面全空」。
         *
         * 同一个 Runtime 里确实会同时存在两种格式：交换链（CAMetalLayer 只
         * 接受 BGRA8Unorm）与离屏渲染目标（Runtime::createRenderTargetTexture
         * 固定 RGBA8Unorm）。不区分就会出现「先建的那条赢，另一种格式静默
         * 画不出来」。
         *
         * GL 后端不使用该字段（GL 的附件格式由 FBO 决定，与管线对象无关），
         * 因此对 GL 只是可能多出几条等价管线，行为不变。
         */
        RHI::Format colorFormat = RHI::Format::BGRA8Unorm;
        /**
         * 深度附件的像素格式，Unknown 表示本管线不接深度附件。
         *
         * 与 colorFormat 同理必须进缓存键：Metal 把 depthAttachmentPixelFormat
         * 烘进 MTLRenderPipelineState，管线的深度格式与 RenderPass 实际挂的
         * 深度纹理不一致会被校验层直接拒绝。同一个 Runtime 里：
         *   - 2D 交换链 / 无深度表面 → Unknown
         *   - enableDepth 的 3D 表面 → D32Float（SurfaceDesc 固定）
         *   - 带深度纹理的离屏 RT   → D32Float（createRenderTargetTexture 固定）
         * 不区分就会出现「无深度的那条 3D 管线赢，绑到带深度的 pass 上报错」。
         *
         * GL 后端不使用该字段（GL 的深度附件由 FBO 决定，与程序对象无关），
         * 对 GL 只是可能多出等价管线，行为不变。
         */
        RHI::Format depthFormat = RHI::Format::Unknown;
        uint8_t depthTest = 0;
        uint8_t depthWrite = 0;
        uint8_t blendEnable = 0;
        BlendFactor srcBlend = BlendFactor::SrcAlpha;
        BlendFactor dstBlend = BlendFactor::OneMinusSrcAlpha;
        DepthFunc depthFunc = DepthFunc::LessEqual;
        /**
         * 线宽（像素）。属于管线固定状态：Vulkan 与 Metal 都不允许在命令
         * 录制期修改，因此不同线宽必须是不同管线。
         * 已按 kLineWidthQuantum 量化并按 Capabilities::maxLineWidth 钳制，
         * 否则浮点抖动会把管线数量炸开。
         */
        float lineWidth = 1.0f;
        /**
         * 多边形填充模式。与线宽同理，属于管线固定状态：
         * Vulkan 的 VK_POLYGON_MODE_LINE 与 Metal 的 MTLTriangleFillModeLines
         * 都写在管线对象里，录制期不可改，因此线框必须是另一条管线。
         */
        FillMode fillMode = FillMode::Solid;
        /// 深度偏移。与 fillMode 同理属于管线固定状态，故进缓存键。
        float depthBiasConstant = 0.0f;
        float depthBiasSlope = 0.0f;
        std::string shaderName;  ///< 空表示按格式+空间取默认（只覆盖顶点着色器）
        /**
         * 片段着色器覆盖。空表示按格式取默认。
         *
         * 需要单独一维是因为「同格式同空间同拓扑、只有片元不同」确实存在：
         * ScreenTextured 采样 RGBA 位图，ScreenGlyph 采样 R8 覆盖率图集，
         * 二者都是 P2T2C4 + Screen + Triangles。若不进键，两者会命中同一条
         * 缓存管线——先建的那条赢，另一条静默画错。
         */
        std::string fragmentShaderName;

        bool operator==(const PipelineKey& other) const;
    };

    struct PipelineKeyHash
    {
        size_t operator()(const PipelineKey& key) const;
    };

    /// 字形图集。定义在 rxFont.h：只有它需要 stb_truetype 的类型。
    struct Font;

    /**
     * 字体字节 blob 缓存键：宿主传入的 (data 指针, size)。
     *
     * 同一 TTF 会按不同 pixelHeight / SDF 建多个 FontHandle；这里让第二个
     * 及以后的 createFont 复用第一份内部拷贝，而不是再读一遍 16MB。
     * 宿主须在销毁这些 FontHandle 之前保持源字节存活（地址不被复用）。
     */
    struct FontBlobKey
    {
        const void* data = nullptr;
        uint64_t size = 0;

        bool operator==(const FontBlobKey& other) const noexcept
        {
            return data == other.data && size == other.size;
        }
    };

    struct FontBlobKeyHash
    {
        size_t operator()(const FontBlobKey& key) const noexcept
        {
            const auto p = reinterpret_cast<uintptr_t>(key.data);
            return static_cast<size_t>(p ^ (key.size + 0x9e3779b97f4a7c15ULL + (p << 6) + (p >> 2)));
        }
    };


    struct Runtime
    {
        RHI::IGpuDevice* device = nullptr;
        /// 公共回调的落点。必须与 Runtime 同生命周期：它的地址被当作
        /// userData 传进 RHI，RHI 侧只在回调时读取。
        LogBridge logBridge;
        RHI::RhiLogger log;
        Capabilities caps{};

        std::vector<Surface*> surfaces;
        std::vector<Session*> sessions;

        /**
         * MSAA 采样数（1 = 关闭）。
         *
         * 取 RuntimeDesc::sampleCount 并归一化（只接受 1/2/4/8）。
         * 必须 Runtime 级而不是 Surface 级：Metal 的 rasterSampleCount 烘在
         * 管线对象里，而管线缓存在 Runtime 内共享；两条采样数不同的表面
         * 会用同一条管线，附件与管线不匹配会被校验层拒绝。
         */
        uint32_t sampleCount = 1;

        /// 公共 BufferHandle → RHI 缓冲。世代式，销毁后旧句柄立即失效。
        SlotMap<uint64_t, RHI::BufferHandle> buffers;
        SlotMap<uint64_t, RHI::TextureHandle> textures;

        /// pipelineIndex（DrawCommand 里是 uint16）→ RHI 管线。
        /// 索引从 1 起算，0 恒为「无效/让 Runtime 自己解析」。
        std::vector<RHI::PipelineHandle> pipelines;
        std::unordered_map<PipelineKey, uint16_t, PipelineKeyHash> pipelineCache;
        uint16_t defaults[static_cast<size_t>(DefaultPipeline::Count)]{};

        /**
         * 与 pipelines 平行：该管线是否声明了 FrameUniforms 块。
         *
         * 记账而不是每次绑定都试一遍：若无条件对所有管线 bindBindGroup，
         * 2D 管线没声明这个 binding，GL 后端每次换管线都会 warn 一条
         * 「当前管线未声明 set=0 binding=1」——一帧上百条，日志直接失去价值。
         */
        std::vector<uint8_t> pipelineNeedsLighting;

        /**
         * 与 pipelines 平行：每条管线的缓存键。
         *
         * 只为一件事存在：调用方显式指定 pipelineIndex 时，若当前渲染目标的
         * 颜色/深度附件格式与该管线创建时的格式不一致，需要按同一组状态补建
         * 一条变体（见 pipelineWithFormats）。
         */
        std::vector<PipelineKey> pipelineKeys;

        /**
         * 3D 光照参数的 UBO 与绑定组。
         *
         * 挂在 Runtime 而非 Session：Session 只持有 CPU 侧的 FrameUniforms 值，
         * GPU 资源按设备共享一份。同一 Runtime 同时只允许一个活动帧
         * （见 frameSession），因此「写 UBO → 录制 → 提交」始终串行。
         *
         * 槽 0 永久保留给中性参数（白色环境光、曝光 1、无方向光），供关闭
         * 光照的 Session 绑定；槽 1..kFrameUniformMaxFrames 按帧轮转。
         * 轮转的理由：本帧写第 N 槽时 GPU 可能还在读之前的槽，单缓冲直写
         * 在 Metal 的 3 帧 in flight 下就是 CPU 踩 GPU 正在读的内存——画面
         * 随机错光。中性槽从不覆写，所以关闭光照的 Session 不会读到别的
         * Session 留下的参数。
         *
         * 懒创建：第一次开帧时创建（纯 2D 进程只付 1.25KB，可忽略）。
         */
        RHI::BufferHandle lightingUbo{};
        /// 当前帧的光照绑定组，uploadLighting3D 每帧重建并指向轮转槽
        RHI::BindGroupHandle lightingBindGroup{};
        /// 关闭光照时使用的固定绑定组（槽 0，中性参数）
        RHI::BindGroupHandle neutralLightingBindGroup{};
        /// 下一个要写入的轮转槽下标（0..kFrameUniformMaxFrames-1），
        /// 实际 UBO 偏移为 (下标 + 1) * kFrameUniformStride
        uint32_t lightingFrameSlot = 0;

        /// materials[0] 保留为「无材质」
        std::vector<MaterialDesc> materials;
        /// removeMaterial 释放、addMaterial 待复用的槽位栈。
        /// 槽位内容在释放时已清零，因此复用前不需要再清理。
        std::vector<uint16_t> m_freeMaterials;

        /// shader 名 → 已创建的 RHI shader，避免同一 shader 被反复编译
        std::unordered_map<std::string, RHI::ShaderHandle> shaders;

        /// 纹理 → 绑定组。绑定组按 (纹理, 默认采样器) 懒创建并缓存。
        std::unordered_map<uint64_t, RHI::BindGroupHandle> textureBindGroups;
        RHI::SamplerHandle defaultSampler{};

        TransientRing transient;

        /**
         * 持久几何仓与保留式绘制列表。
         *
         * 二者都是「跨帧存活」的对象，与瞬态环互补：瞬态环服务每帧全变的
         * 数据（预览线、橡皮筋），几何仓服务帧间基本不变的常驻场景。
         * 存指针而非值：对象内部有 vector，SlotMap 的稠密数组在扩容时会
         * 移动元素，而 GeometryStore 的地址被 DrawList/Session 短期持有。
         */
        SlotMap<uint64_t, GeometryStore*> geometryStores;
        SlotMap<uint64_t, DrawList*> drawLists;

        /**
         * 字体（字形光栅化器 + 专属 R8 图集）。
         *
         * 挂在 Runtime 而非 Session：图集是 GPU 纹理，多窗口共享一份即可。
         * 旧实现把图集放在与窗口一对一绑定的 Runtime 上，两个窗口就是两份
         * 2048x2048 图集。存指针的理由同 geometryStores：内部有 vector，
         * 而地址会被 rxFontGlyph 的调用序列短期持有。
         */
        SlotMap<uint64_t, Font*> fonts;

        /**
         * 字体字节 blob 缓存：宿主 (data, size) → 内部拷贝的 weak_ptr。
         *
         * 同一 TTF 按不同 pixelHeight / 覆盖率 vs SDF 会 createFont 多次；
         * 第二次起 lock 成功即复用第一份拷贝。weak_ptr 让最后一个引用它的
         * Font 销毁后缓存自然过期，不会钉死 16MB 字节。
         */
        std::unordered_map<FontBlobKey, std::weak_ptr<const std::vector<uint8_t>>, FontBlobKeyHash> fontBlobCache;

        /**
         * 当前处于 BeginFrame/EndFrame 之间的 Session（nullptr = 无活动帧）。
         *
         * 同一 Runtime 同时只允许一个活动帧。原因有二：
         * 1. RHI 设备只有一套帧内状态（m_inFrame），交错开帧会被设备拒绝，
         *    而且 RT 层会先 acquire 图像再被拒，交换链图像悬空；
         * 2. 瞬态环由整个 Runtime 共享，切段只在帧边界做；多 Session 共享
         *    同一段只有在「逐窗口 Begin→End 顺序提交」下才安全，而该模式
         *    等价于每个 Session 开帧推进一段。
         *
         * 多窗口支持的是「一个 Runtime + N 个 Surface/Session，依次提交」，
         * 不是「并行录制」。要并行录制需要 Runtime 级 Frame 对象（未实现）。
         */
        Session* frameSession = nullptr;

        /// 线宽量化步长：把连续线宽收敛到有限的管线数量
        static constexpr float kLineWidthQuantum = 0.5f;

        bool create(const RuntimeDesc& desc);
        void destroy();

        // ---- 资源 ----
        BufferHandle createBuffer(const BufferDesc& desc);
        void destroyBuffer(BufferHandle handle);
        RxResult uploadBuffer(BufferHandle handle, uint64_t offset, uint64_t sizeBytes, const void* data);
        RHI::BufferHandle resolveBuffer(BufferHandle handle);

        TextureHandle createTexture(const TextureDesc& desc);
        void destroyTexture(TextureHandle handle);
        RxResult updateTexture(TextureHandle handle, const TextureDesc& desc);
        TextureHandle createRenderTargetTexture(const RenderTargetDesc& desc);
        RHI::BindGroupHandle bindGroupForTexture(TextureHandle handle);

        uint16_t addMaterial(const MaterialDesc& desc);
        RxResult updateMaterial(uint16_t index, const MaterialDesc& desc);
        /// 释放材质槽位，供后续 addMaterial 复用。
        ///
        /// 槽位本身不移除（materialIndex 是绘制命令里的下标，重排会让所有
        /// 已提交命令的引用全部错位），只把它标成空闲并清空内容。
        /// 调用方负责在此之前先把引用该索引的命令改写为 0（无材质）。
        RxResult removeMaterial(uint16_t index);

        // ---- 增量渲染 ----
        GeometryStoreHandle createGeometryStore(const GeometryStoreDesc& desc);
        void destroyGeometryStore(GeometryStoreHandle handle);
        GeometryStore* resolveGeometryStore(GeometryStoreHandle handle);

        DrawListHandle createDrawList(const DrawListDesc& desc);
        void destroyDrawList(DrawListHandle handle);
        DrawList* resolveDrawList(DrawListHandle handle);

        // ---- 字体 ----
        //
        // 实现在 rxFont.cpp：光栅化与图集打包不涉及 Runtime 的其他状态，
        // 只用到 device 与 textures，单独一个翻译单元避免 rxRuntime.cpp
        // 再长 400 行、也避免把 stb_truetype 拖进它的编译。
        RxResult createFont(const FontDesc& desc, FontHandle* outFont);
        void destroyFont(FontHandle handle);
        Font* resolveFont(FontHandle handle);
        /// 供 destroy() 收尾。单独一个函数是因为 rxRuntime.cpp 只有 Font 的
        /// 前向声明，对不完整类型 delete 是未定义行为。
        void destroyAllFonts();
        /**
         * @brief 把所有几何仓的脏区提交到 GPU
         *
         * 由 Session 在任何绘制之前调用。放在 Runtime 而非 Session 上是因为
         * 几何仓由整个 Runtime 共享：多窗口时只应上传一次，
         * 若每个 Session 各自 flush，第二个窗口会重传同一批字节。
         *
         * @return 本次实际上传的字节数（用于 FrameStats::geometryUploadBytes）
         */
        uint64_t flushGeometryStores();

        // ---- 管线 ----
        uint16_t createPipeline(const PipelineDesc& desc);
        uint16_t defaultPipeline(DefaultPipeline kind) const;
        /// 按绘制命令的格式/空间/拓扑/线宽解析一条管线（带缓存）。
        /// fragmentShaderOverride 非空时替换按格式选出的默认片段着色器，
        /// 用于「同格式同空间、只有片元不同」的管线（ScreenTextured vs ScreenGlyph）。
        /// stateOverride 非空时覆盖按顶点格式取的深度/填充默认值（见 defaultStateFor）。
        uint16_t resolvePipeline(VertexFormat format, RenderSpace space, PrimitiveTopology topology,
                                 RHI::Format colorFormat, RHI::Format depthFormat,
                                 float lineWidth = 1.0f,
                                 const char* fragmentShaderOverride = nullptr,
                                 const PipelineStateHint* stateOverride = nullptr);
        RHI::PipelineHandle rhiPipeline(uint16_t index);
        /**
         * @brief 取指定管线的「同状态、指定附件格式」变体
         *
         * 调用方显式给了 pipelineIndex 时用它。同一个 Runtime 里会同时存在
         * 交换链（Metal 的 CAMetalLayer 只接受 BGRA8Unorm）与离屏目标
         * （RGBA8Unorm）两种颜色附件格式，而内建管线是按交换链格式预热的。
         *
         * 「管线格式必须与附件格式一致」是 Metal/Vulkan 的 API 契约，不是
         * 性能建议：把 BGRA8 的管线绑到 RGBA8 的附件上，Metal 校验层会直接
         * 报 validation error。实测（Apple Silicon）像素结果仍然正确、没有
         * 通道互换，但按契约这属于未定义行为，不同 GPU/驱动不保证一致。
         *
         * 深度格式同理：内建 3D 管线预热时还没有 Surface（depthFormat=Unknown），
         * 首次画到 enableDepth 的表面（D32Float）时在这里补建深度变体。
         *
         * 格式一致时原样返回入参，因此常规（窗口）路径没有任何额外开销。
         */
        uint16_t pipelineWithFormats(uint16_t index, RHI::Format colorFormat,
                                     RHI::Format depthFormat);
        /// 诊断入口：按「离屏/窗口颜色 + 深度有无」确保变体存在（对应 rxPipelineEnsureVariant）
        uint16_t ensurePipelineVariant(uint16_t baseIndex, bool offscreenColor, bool depthAttached)
        {
            const RHI::Format colorFormat = offscreenColor ? RHI::Format::RGBA8Unorm : defaultColorFormat();
            const RHI::Format depthFormat = depthAttached ? RHI::Format::D32Float : RHI::Format::Unknown;
            return pipelineWithFormats(baseIndex, colorFormat, depthFormat);
        }
        /// 该管线是否声明了 FrameUniforms 块（即需要绑定光照绑定组）
        bool pipelineNeedsLighting3D(uint16_t index) const;

        // ---- 3D 光照 ----
        /// 懒创建光照 UBO 与绑定组。纯 2D 路径永不调用，因此不占 GPU 内存。
        bool ensureLighting3DResources();
        /// 把本帧的 FrameUniforms 写进 UBO。失败只记日志：光照失效比整帧丢弃好。
        void uploadLighting3D(const FrameUniforms& uniforms);

        // ---- 表面 ----
        SurfaceHandle createSurface(const SurfaceDesc& desc);
        void destroySurface(SurfaceHandle handle);
        RxResult resizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height);
        Surface* resolveSurface(SurfaceHandle handle);

    private:
        RHI::ShaderHandle shaderByName(const char* name);
        bool ensureDefaultPipelines();
        uint16_t createPipelineFromKey(const PipelineKey& key);

        /**
         * @brief 管线要预热/默认使用的颜色附件格式
         *
         * 内建管线在 Runtime::create 里就要建出来，那一刻还没有任何 Surface，
         * 因此只能取「窗口交换链」这个绝大多数情况下的目标格式；纯离屏的
         * 调用方会在首次绘制时按实际格式补建一条（缓存键含格式，两者并存）。
         */
        RHI::Format defaultColorFormat() const;
    };

    // ==================== 字体：句柄级入口 ====================
    //
    // 这几个只做「解句柄 + 转发」，实现在 rxFont.cpp。做成自由函数而不是
    // Runtime 的成员，是为了让 rxCApi.cpp 不必看到 Font 的定义——否则
    // stb_truetype.h 会被拖进 C API 层的编译单元。

    RxResult fontMetrics(Runtime& runtime, FontHandle font, FontMetrics* outMetrics);
    RxResult fontGlyph(Runtime& runtime, FontHandle font, uint32_t codepoint, GlyphInfo* outGlyph);
    RxResult fontFlushAtlas(Runtime& runtime, FontHandle font);
    TextureHandle fontAtlas(Runtime& runtime, FontHandle font);

    // ==================== Surface ====================

    struct Surface
    {
        Runtime* runtime = nullptr;
        RHI::ISurface* rhi = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        bool hasDepth = false;
        /// 是否已有 Session 绑定；多个 Session 画同一个表面会互相覆盖，
        /// 属于调用方错误，创建 Session 时会报错。
        Session* boundSession = nullptr;
    };

    // ==================== Session ====================

    /**
     * @brief 状态绑定的冗余消除缓存
     *
     * 一次提交里连续命令的状态大多相同，逐条重绑会把驱动压垮（每次绑定的
     * 校验开销与一次 draw 同量级）。DrawPacket 与 DrawList 两条路径共用它，
     * 保证「哪次绑定可以省」只有一处判断。
     */
    struct DrawStateCache
    {
        uint16_t boundPipeline = 0;
        /// 存的是**公共 ABI 句柄**而不是 RHI 句柄：命令里带的是前者，
        /// 冗余消除比较的是「和上一条命令是不是同一个」，不需要解析。
        BufferHandle boundVertexBuffer{};
        uint64_t boundVertexOffset = UINT64_MAX;
        TextureHandle boundTexture{};
        /// 光照绑定组本帧是否已绑到当前管线上。换管线会失效。
        bool boundLighting = false;
        PushConstants pushed{};
        bool pushedValid = false;
    };

    struct Session
    {
        Runtime* runtime = nullptr;
        Surface* surface = nullptr;
        float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        float viewMatrix[16]{};
        /**
         * 可选模型矩阵（列主序），与 viewMatrix 相乘后写入 push constant 的 uView。
         *
         * 存在的理由是拖拽预览：图元的顶点常驻显存，预览期间只变一个矩阵，
         * 不该为此每帧在 CPU 上重算并重传全部顶点。modelMatrixSet 为 false 时
         * 完全不参与计算（避免按单位矩阵白乘一遍）。
         */
        float modelMatrix[16]{};
        bool modelMatrixSet = false;
        FrameStats stats{};

        /**
         * 逐 pass uniform（当前只有 3D 光照）。Session 级持久状态，
         * 与 clearColor 同一语义：设一次对后续所有帧生效。
         *
         * lighting3DEnabled 为 false 时不上传本块，给 3D 管线绑定 Runtime
         * 的中性光照槽（白色环境光、曝光 1、无方向光），3D 网格以材质漫反射
         * 色平铺——「没设过光照」与「显式关闭光照」走同一条路径，
         * 也不会继承其他 Session 最后一次上传的参数。
         */
        FrameUniforms frameUniforms{};
        bool lighting3DEnabled = false;

        /// 离屏渲染目标。无效句柄表示使用交换链后备缓冲。
        RHI::TextureHandle offscreenColorTexture{};
        RHI::TextureHandle offscreenDepthTexture{};
        uint32_t offscreenWidth = 0;
        uint32_t offscreenHeight = 0;
        /// 离屏深度纹理由 Session 自动创建（调用方未显式给深度附件时为 true）
        bool ownsOffscreenDepthTexture = false;

        bool inFrame = false;
        RHI::ICommandList* cmd = nullptr;
        uint64_t frameId = 0;
        uint16_t drawSequence = 0;
        /// 本 Session 是否已就「瞬态环用量逼近容量」告警过（只报一次，不逐帧刷屏）
        bool transientBudgetWarned = false;

        /**
         * @brief 本帧颜色附件的像素格式
         *
         * 管线对象把附件格式烘在创建期，因此解析管线时必须与当前渲染目标
         * 一致。离屏目标是 RGBA8Unorm（见 Runtime::createRenderTargetTexture），
         * 交换链用后端的实际格式（Metal 的 CAMetalLayer 是 BGRA8Unorm）。
         */
        RHI::Format currentColorFormat() const
        {
            if (offscreenColorTexture.valid())
            {
                return RHI::Format::RGBA8Unorm;
            }
            return (surface != nullptr && surface->rhi != nullptr) ? surface->rhi->colorFormat()
                                                                   : RHI::Format::BGRA8Unorm;
        }

        /**
         * @brief 本帧深度附件的像素格式
         *
         * 与 currentColorFormat 同理用于管线解析：管线把深度格式烘在创建期，
         * 必须与当前 RenderPass 的深度纹理一致。无深度附件（纯 2D 表面、
         * 未挂深度纹理的离屏 RT）时返回 Unknown——对应管线不声明
         * depthAttachmentPixelFormat。
         * 离屏深度纹理由 Runtime::createRenderTargetTexture 固定建为
         * D32Float（那里是该格式的唯一出处，改两处必须同步）。
         */
        RHI::Format currentDepthFormat() const
        {
            if (offscreenDepthTexture.valid())
            {
                return RHI::Format::D32Float;
            }
            return (surface != nullptr && surface->rhi != nullptr) ? surface->rhi->depthFormat()
                                                                   : RHI::Format::Unknown;
        }

        /// 排序用的下标数组，复用以避免每帧分配
        std::vector<uint32_t> sortScratch;

        bool create(const SessionDesc& desc);
        void destroy();

        void setClearColor(float r, float g, float b, float a);
        void setViewMatrix(const float matrix[16]);
        /// matrix 为 nullptr 表示复位为「不施加模型变换」，见 rxSessionSetModelMatrix
        void setModelMatrix(const float matrix[16]);
        /// desc 为 nullptr 表示关闭 3D 光照，见 rxSessionSetLighting3D
        void setLighting3D(const Lighting3DDesc* desc);

        RxResult beginFrame();
        RxResult allocTransient(uint64_t sizeBytes, TransientAlloc* out);
        RxResult submit(const DrawPacket& packet);
        /**
         * @brief 提交一个保留式绘制列表
         *
         * 与 submit(DrawPacket) 的区别只在命令来源：命令由 DLL 持有，
         * 调用方不必每帧重建。剔除/排序/合批在 DrawList::resolve 内完成。
         *
         * @param viewBounds 世界空间 (minX,minY,maxX,maxY)；nullptr 表示不剔除
         */
        RxResult submitDrawList(DrawList* list, const float viewBounds[4]);
        /**
         * @brief 提交一个保留式绘制列表，按 3D 视锥剔除
         *
         * 与 2D 版的区别只有剔除判据，见 renderx.h 的 RxFrustum。
         *
         * @param frustum 世界空间视锥；nullptr 表示不剔除
         */
        RxResult submitDrawList3D(DrawList* list, const RxFrustum* frustum);
        /// 两个 submitDrawList* 的共用主体：只差一个剔除判据
        RxResult submitDrawListImpl(DrawList* list, const float* viewBounds,
                                    const RxFrustum* frustum);
        RxResult endFrame();
        /**
         * @brief 从当前后备缓冲读回像素
         *
         * 必须在 EndFrame **之前**调用：EndFrame 之后后备缓冲已交给呈现，
         * 内容不再保证有效。输出恒为 RGBA8、左上原点、rowPitch = width * 4。
         */
        RxResult readPixels(int32_t x, int32_t y, uint32_t width, uint32_t height, void* outBytes,
                            uint64_t outByteCapacity);
        /**
         * @brief 从指定纹理读回像素（离屏渲染导出）
         *
         * 不要求在 BeginFrame/EndFrame 之间调用。直接读取指定纹理。
         */
        RxResult readPixelsFromTexture(RHI::TextureHandle texture, int32_t x, int32_t y,
                                       uint32_t width, uint32_t height, void* outBytes,
                                       uint64_t outByteCapacity);
        RxResult queryVisibility(const float* aabbs, uint32_t aabbCount, const float viewBounds[4],
                                 VisibilityResult* out);

        /**
         * @brief 内部实现：从指定纹理读回像素
         */
        RxResult readPixelsImpl(RHI::TextureHandle texture, int32_t x, int32_t y,
                                uint32_t width, uint32_t height, void* outBytes,
                                uint64_t outByteCapacity, RHI::Format format, bool requireInFrame);

        /**
         * @brief 设置离屏渲染目标
         */
        RxResult setRenderTarget(RHI::TextureHandle colorTexture,
                                 RHI::TextureHandle depthTexture,
                                 uint32_t width, uint32_t height);

        /**
         * @brief 释放 Session 自动创建的离屏深度纹理
         *
         * 只销毁 ownsOffscreenDepthTexture 为 true 的那张；调用方显式传入的
         * 深度纹理所有权归调用方，这里不能碰。
         */
        void releaseAutoDepthTexture();

    private:
        /**
         * @brief 准备本次提交的 PushConstants 与视口
         *
         * @param packetViewMatrix 可为 nullptr / 全零，表示沿用 Session 的视图矩阵
         * @param packetViewport   可为 nullptr，表示整个表面
         * @param out              填好的 pushConstant
         * @return 是否改动了视口（改动过的需要在提交末尾恢复）
         */
        bool prepareSubmitState(const float* packetViewMatrix, const float* packetViewport,
                                PushConstants* out);
        /**
         * @brief 逐条绑定并绘制
         *
         * 两条提交路径（DrawPacket / DrawList 单命令）共用同一份冗余消除逻辑。
         * 分成两份实现过一次就必然随时间走偏，而「少消除一次绑定」
         * 不会报错，只是变慢——这类退化没人会注意到。
         *
         * @param order 命令下标数组；nullptr 表示按 0..count-1 顺序
         */
        void recordCommands(const DrawCommand* commands, const uint32_t* order, uint32_t count,
                            PushConstants& push);

        /**
         * @brief 按批次提交保留式绘制列表
         *
         * 与 recordCommands 共用同一份状态绑定与冗余消除（见 DrawStateCache），
         * 区别只在「一次批次如何发出绘制」：
         * - 索引绘制（rangeCount == 0）走 drawIndexed，与原路径完全一致；
         * - 单段批次走 draw，firstVertex 相对批次基准偏移；
         * - 多段批次走 drawMulti，一次提交 N 段不连续的顶点区间。
         *
         * 用指针 + 个数而不是 vector 引用：ResolvedBatch 定义在 rxIncremental.h，
         * 这里只需要前置声明，避免两个内部头互相包含。
         */
        void recordBatches(const ResolvedBatch* batches, uint32_t batchCount,
                           const RHI::DrawRange* ranges, uint32_t rangeCount, PushConstants& push);

        /**
         * @brief 绑定一条命令的全部状态，并消除与上一份状态的冗余
         *
         * @param index    命令下标，仅用于日志
         * @param cache    上一份状态（跨命令保留），函数内按需更新
         * @param push     pushConstant 暂存；调用方需在整段提交结束后复位
         * @return false 表示该命令不可绘制（缺缓冲/管线），调用方应跳过
         */
        bool bindCommandState(const DrawCommand& command, uint32_t index, DrawStateCache& cache,
                              PushConstants& push);

    };

    // ==================== 共享工具 ====================

    /// 顶点格式 → 属性布局。新增格式只需改这里与 rxVertexStride。
    VertexLayout vertexLayoutFor(VertexFormat format);
    /// 顶点格式 + 空间 + 拓扑 → 内建 shader 名
    ShaderPair defaultShadersFor(VertexFormat format, RenderSpace space, PrimitiveTopology topology);
    /// 顶点格式 → 默认深度/填充状态。P3N3（3D 网格）开深度测试与写入，
    /// 其余 2D 格式一律关深度：2D 的遮挡关系由排序键而非深度缓冲决定。
    PipelineStateHint defaultStateFor(VertexFormat format);
    RHI::PrimitiveTopology toRhiTopology(PrimitiveTopology topology);
    RHI::BlendFactor toRhiBlendFactor(BlendFactor factor);
    RHI::CompareOp toRhiCompareOp(DepthFunc func);
    RHI::IndexType toRhiIndexType(IndexType type);
    RHI::BackendKind toRhiBackend(Backend backend);

    /// 句柄 ↔ 指针。Runtime/Session 句柄本质是指针，但只在本文件内转换，
    /// 且每次使用前都做非空检查——旧实现在 C API 里到处裸转，非法句柄直接崩。
    inline Runtime* asRuntime(RuntimeHandle handle)
    {
        return reinterpret_cast<Runtime*>(static_cast<uintptr_t>(handle));
    }
    inline RuntimeHandle toHandle(Runtime* runtime)
    {
        return static_cast<RuntimeHandle>(reinterpret_cast<uintptr_t>(runtime));
    }
    inline Session* asSession(SessionHandle handle)
    {
        return reinterpret_cast<Session*>(static_cast<uintptr_t>(handle));
    }
    inline SessionHandle toHandle(Session* session)
    {
        return static_cast<SessionHandle>(reinterpret_cast<uintptr_t>(session));
    }

}  // namespace Render::RT::detail
