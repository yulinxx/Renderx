/**
 * @file rxRuntime.cpp
 * @brief Runtime 实现：设备、共享资源、管线缓存、瞬态环形缓冲、表面管理
 */

#include "rt/rxInternal.h"

#include "shader/shaderLibrary.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace Render::RT::detail
{
    // ==================== 日志桥 ====================

    void LogBridge::forward(RHI::LogLevel level, const char* message, void* userData)
    {
        auto* bridge = static_cast<LogBridge*>(userData);
        if (!bridge || !bridge->callback)
        {
            return;
        }
        LogLevel publicLevel = LogLevel::Info;
        switch (level)
        {
        case RHI::LogLevel::Debug:
            publicLevel = LogLevel::Debug;
            break;
        case RHI::LogLevel::Info:
            publicLevel = LogLevel::Info;
            break;
        case RHI::LogLevel::Warn:
            publicLevel = LogLevel::Warn;
            break;
        case RHI::LogLevel::Error:
            publicLevel = LogLevel::Error;
            break;
        }
        bridge->callback(publicLevel, message, bridge->userData);
    }

    // ==================== 枚举与布局翻译 ====================

    RHI::BackendKind toRhiBackend(Backend backend)
    {
        switch (backend)
        {
        case Backend::Null:
            return RHI::BackendKind::Null;
        case Backend::OpenGL:
            return RHI::BackendKind::OpenGL;
        case Backend::Metal:
            return RHI::BackendKind::Metal;
        case Backend::Vulkan:
            return RHI::BackendKind::Vulkan;
        case Backend::Auto:
            return RHI::preferredBackend();
        }
        return RHI::BackendKind::OpenGL;
    }

    RHI::PrimitiveTopology toRhiTopology(PrimitiveTopology topology)
    {
        switch (topology)
        {
        case PrimitiveTopology::Points:
            return RHI::PrimitiveTopology::PointList;
        case PrimitiveTopology::Lines:
            return RHI::PrimitiveTopology::LineList;
        case PrimitiveTopology::LineStrip:
            return RHI::PrimitiveTopology::LineStrip;
        // LineLoop 在 Metal/Vulkan 都没有原生对应，RHI 因此不提供它。
        // 退化为 LineStrip：调用方若需要闭合，应自己把首点补到末尾。
        case PrimitiveTopology::LineLoop:
            return RHI::PrimitiveTopology::LineStrip;
        case PrimitiveTopology::Triangles:
            return RHI::PrimitiveTopology::TriangleList;
        case PrimitiveTopology::TriangleStrip:
            return RHI::PrimitiveTopology::TriangleStrip;
        }
        return RHI::PrimitiveTopology::TriangleList;
    }

    RHI::BlendFactor toRhiBlendFactor(BlendFactor factor)
    {
        switch (factor)
        {
        case BlendFactor::Zero:
            return RHI::BlendFactor::Zero;
        case BlendFactor::One:
            return RHI::BlendFactor::One;
        case BlendFactor::SrcAlpha:
            return RHI::BlendFactor::SrcAlpha;
        case BlendFactor::OneMinusSrcAlpha:
            return RHI::BlendFactor::OneMinusSrcAlpha;
        }
        return RHI::BlendFactor::One;
    }

    RHI::CompareOp toRhiCompareOp(DepthFunc func)
    {
        switch (func)
        {
        case DepthFunc::Always:
            return RHI::CompareOp::Always;
        case DepthFunc::Less:
            return RHI::CompareOp::Less;
        case DepthFunc::LessEqual:
            return RHI::CompareOp::LessEqual;
        case DepthFunc::Greater:
            return RHI::CompareOp::Greater;
        }
        return RHI::CompareOp::LessEqual;
    }

    VertexLayout vertexLayoutFor(VertexFormat format)
    {
        using AT = RHI::VertexAttribType;
        VertexLayout layout{};
        layout.stride = rxVertexStride(format);

        auto attr = [](uint32_t location, uint32_t offset, AT type) {
            RHI::VertexAttribute a{};
            a.location = location;
            a.bufferSlot = 0;
            a.offset = offset;
            a.type = type;
            return a;
        };

        switch (format)
        {
        case VertexFormat::P3C3:
            layout.attributes[0] = attr(0, 0, AT::Float3);
            layout.attributes[1] = attr(1, 12, AT::Float3);
            layout.attributeCount = 2;
            break;
        case VertexFormat::P3C4:
            layout.attributes[0] = attr(0, 0, AT::Float3);
            layout.attributes[1] = attr(1, 12, AT::Float4);
            layout.attributeCount = 2;
            break;
        case VertexFormat::P3N3:
            layout.attributes[0] = attr(0, 0, AT::Float3);
            layout.attributes[1] = attr(1, 12, AT::Float3);
            layout.attributeCount = 2;
            break;
        case VertexFormat::P2T2C4:
            layout.attributes[0] = attr(0, 0, AT::Float2);
            layout.attributes[1] = attr(1, 8, AT::Float2);
            layout.attributes[2] = attr(2, 16, AT::Float4);
            layout.attributeCount = 3;
            break;
        case VertexFormat::P3O2C4:
            // 世界锚点 + 像素偏移 + 颜色，见 renderx.h 的 RenderSpace::WorldPinned
            layout.attributes[0] = attr(0, 0, AT::Float3);
            layout.attributes[1] = attr(1, 12, AT::Float2);
            layout.attributes[2] = attr(2, 20, AT::Float4);
            layout.attributeCount = 3;
            break;
        case VertexFormat::P3T2C4:
            // 世界坐标 + UV + 颜色调制，用于世界空间贴图
            layout.attributes[0] = attr(0, 0, AT::Float3);
            layout.attributes[1] = attr(1, 12, AT::Float2);
            layout.attributes[2] = attr(2, 20, AT::Float4);
            layout.attributeCount = 3;
            break;
        }
        return layout;
    }

    ShaderPair defaultShadersFor(VertexFormat format, RenderSpace space, PrimitiveTopology topology)
    {
        const bool isScreen = space == RenderSpace::Screen;
        const bool isPinned = space == RenderSpace::WorldPinned;
        const bool isPoint = topology == PrimitiveTopology::Points;

        switch (format)
        {
        case VertexFormat::P3O2C4:
            // WorldPinned 只有这一种顶点格式；片段复用 P3C4 的
            return { "world_pinned_p3o2c4.vert", "world_p3c4.frag" };

        case VertexFormat::P2T2C4:
            if (!isScreen)
            {
                // P2T2C4 的顶点着色器把位置当像素坐标（screen_tex_p2t2c4.vert），
                // 世界空间请用 P3T2C4。此前这里无条件返回屏幕变体、忽略 space，
                // 于是 (P2T2C4, World) 会静默建出一条管线却画在错误位置——
                // 不是编译错误，是画错，排查代价远高于直接不给 shader。
                return {};
            }
            return { "screen_tex_p2t2c4.vert", "screen_tex_p2t2c4.frag" };

        case VertexFormat::P3T2C4:
            if (isScreen || isPinned)
            {
                // 世界空间专用：顶点已含世界坐标，屏幕/定尺寸语义无对应着色器
                return {};
            }
            // 片元与 P2T2C4 共用：只吃 vUV/vColor，与空间无关
            return { "world_tex_p3t2c4.vert", "screen_tex_p2t2c4.frag" };

        case VertexFormat::P3C4:
            if (isPinned)
            {
                // 顶点里没有像素偏移字段，无法做定尺寸，明确不给 shader
                return {};
            }
            if (isPoint)
            {
                // 点尺寸只能走 gl_PointSize（像素），因此点有独立的顶点着色器；
                // 片段着色器把方形 sprite 裁成圆形。
                return { isScreen ? "screen_point_p3c4.vert" : "world_point_p3c4.vert", "point_p3c4.frag" };
            }
            return isScreen ? ShaderPair{ "screen_p3c4.vert", "screen_p3c4.frag" }
                            : ShaderPair{ "world_p3c4.vert", "world_p3c4.frag" };

        case VertexFormat::P3C3:
            if (isPinned)
            {
                return {};
            }
            if (isPoint)
            {
                return { isScreen ? "screen_point_p3c3.vert" : "world_point_p3c3.vert", "point_p3c3.frag" };
            }
            return isScreen ? ShaderPair{ "screen_p3c3.vert", "world_p3c3.frag" }
                            : ShaderPair{ "world_p3c3.vert", "world_p3c3.frag" };

        case VertexFormat::P3N3:
            // 3D 网格：位置 + 法线，世界坐标已由调用方预变换（宿主的 mesh
            // 顶点本来就是世界空间的），因此没有 per-draw model 矩阵。
            // 屏幕/定尺寸空间对「法线光照」没有意义，明确不给 shader。
            if (isScreen || isPinned)
            {
                return {};
            }
            return { "mesh_3d_p3n3.vert", "mesh_3d_p3n3.frag" };
        }
        return {};
    }

    PipelineStateHint defaultStateFor(VertexFormat format)
    {
        PipelineStateHint hint{};
        if (format == VertexFormat::P3N3)
        {
            // 3D 网格是唯一需要深度缓冲的格式：三角面之间的遮挡关系无法
            // 靠排序键表达（互相穿插的面片没有正确的全局顺序）。
            hint.depthTest = 1;
            hint.depthWrite = 1;
            hint.depthFunc = DepthFunc::LessEqual;
        }
        return hint;
    }

    // ==================== PipelineKey ====================

    bool PipelineKey::operator==(const PipelineKey& other) const
    {
        return vertexFormat == other.vertexFormat && space == other.space && topology == other.topology &&
            colorFormat == other.colorFormat && depthFormat == other.depthFormat && depthTest == other.depthTest &&
            depthWrite == other.depthWrite && blendEnable == other.blendEnable && srcBlend == other.srcBlend &&
            dstBlend == other.dstBlend && depthFunc == other.depthFunc && lineWidth == other.lineWidth &&
            fillMode == other.fillMode && depthBiasConstant == other.depthBiasConstant &&
            depthBiasSlope == other.depthBiasSlope && shaderName == other.shaderName &&
            fragmentShaderName == other.fragmentShaderName;
    }

    size_t PipelineKeyHash::operator()(const PipelineKey& key) const
    {
        // 各枚举都是 uint8，塞进一个 64 位整数后与 shader 名的散列混合。
        uint64_t bits = 0;
        bits |= static_cast<uint64_t>(key.vertexFormat);
        bits |= static_cast<uint64_t>(key.space) << 8;
        bits |= static_cast<uint64_t>(key.topology) << 16;
        bits |= static_cast<uint64_t>(key.depthTest) << 24;
        bits |= static_cast<uint64_t>(key.depthWrite) << 32;
        bits |= static_cast<uint64_t>(key.blendEnable) << 40;
        bits |= static_cast<uint64_t>(key.srcBlend) << 48;
        bits |= static_cast<uint64_t>(key.dstBlend) << 56;
        // 颜色附件格式（2D 只有 BGRA8Unorm / RGBA8Unorm 两种取值）用异或叠加
        bits ^= static_cast<uint64_t>(key.colorFormat) * 0x9E3779B97F4A7C15ull;
        // 深度附件格式（Unknown / D32Float）换一个魔数，避免与颜色格式撞散列
        bits ^= static_cast<uint64_t>(key.depthFormat) * 0xBF58476D1CE4E5B9ull;
        // depthFunc 与线宽用异或叠加，避免超出 64 位。线宽已量化，
        // 因此按整数倍数散列即可，不必对浮点位模式做散列。
        bits ^= static_cast<uint64_t>(key.depthFunc) * 0x9E3779B97F4A7C15ull;
        bits ^= static_cast<uint64_t>(key.fillMode) * 0xD6E8FEB86659FD93ull;
        bits ^= static_cast<uint64_t>(key.lineWidth / Runtime::kLineWidthQuantum) * 0xC2B2AE3D27D4EB4Full;
        // 深度偏移的取值都是个位数小整数（GL 的 units/factor 惯例），
        // 按整数散列即可，不必对浮点位模式做散列。
        bits ^= static_cast<uint64_t>(key.depthBiasConstant * 16.0f) * 0xFF51AFD7ED558CCDull;
        bits ^= static_cast<uint64_t>(key.depthBiasSlope * 16.0f) * 0xC4CEB9FE1A85EC53ull;
        return std::hash<uint64_t>{}(bits) ^ (std::hash<std::string>{}(key.shaderName) << 1) ^
            (std::hash<std::string>{}(key.fragmentShaderName) << 2);
    }

    // ==================== TransientRing ====================

    bool TransientRing::initialize(Runtime* owner, uint64_t capacityBytes, uint32_t segmentCount)
    {
        m_owner = owner;
        m_device = owner ? owner->device : nullptr;
        m_log = owner ? owner->log : RHI::RhiLogger{};
        m_capacity = capacityBytes;

        if (!m_device)
        {
            return false;
        }

        // 段数必须覆盖后端允许的 frames-in-flight：CPU 最多领先 GPU
        // maxFramesInFlight 帧，段数不足时第 N 帧会覆写仍在被 GPU 读取的段
        // （症状是画面随机缺块，且无任何报错——与 §4.7 同一根因）。
        const uint32_t flight = (std::max)(kMinSegmentCount, m_device->capabilities().maxFramesInFlight);
        m_segmentCount = (std::max)(segmentCount, flight);

        RHI::BufferDesc desc{};
        // 多段轮转：总大小是单段容量 × 段数
        desc.size = m_capacity * m_segmentCount;
        desc.usage = RHI::BufferUsage::Vertex | RHI::BufferUsage::Index;
        desc.access = RHI::MemoryAccess::CpuToGpu;
        desc.debugName = "RxTransientRing";

        m_buffer = m_device->createBuffer(desc);
        if (!m_buffer.valid())
        {
            m_log.error("[rt] transient ring buffer creation failed (%llu bytes)",
                static_cast<unsigned long long>(desc.size));
            return false;
        }
        m_staging.assign(static_cast<size_t>(desc.size), 0);
        m_segment = 0;
        m_segmentBase = 0;
        m_cursor = 0;
        m_flushed = 0;
        return true;
    }

    void TransientRing::releaseOverflowBuffers()
    {
        for (Overflow& overflow : m_overflow)
        {
            // 先摘公共句柄再销毁 RHI 句柄：句柄表里若残留已销毁的缓冲，
            // Runtime::destroy() 末尾的统一清理会再销毁一次。
            if (m_owner && overflow.publicHandle != BufferHandle::Invalid)
            {
                m_owner->buffers.erase(static_cast<uint64_t>(overflow.publicHandle));
                overflow.publicHandle = BufferHandle::Invalid;
            }
            if (m_device && overflow.buffer.valid())
            {
                m_device->destroyBuffer(overflow.buffer);
            }
        }
        m_overflow.clear();
    }

    void TransientRing::shutdown()
    {
        releaseOverflowBuffers();

        // 环形缓冲本体的公共句柄同样登记在 owner 的 buffers 表里
        // （见 Runtime::initialize 里的 setPublicHandle），必须在这里摘除。
        // 几何仓的 shutdown 早就这么做了，瞬态环漏了这一步，结果同一个缓冲
        // 被销毁两次——日志里的 `destroyBuffer: 句柄已失效（重复销毁？）` 就是它。
        if (m_owner && m_publicHandle != BufferHandle::Invalid)
        {
            m_owner->buffers.erase(static_cast<uint64_t>(m_publicHandle));
            m_publicHandle = BufferHandle::Invalid;
        }

        if (m_device && m_buffer.valid())
        {
            m_device->destroyBuffer(m_buffer);
        }
        m_buffer = {};
        m_staging.clear();
        m_device = nullptr;
        m_owner = nullptr;
    }

    void TransientRing::beginFrame()
    {
        releaseOverflowBuffers();

        m_segment = (m_segment + 1) % m_segmentCount;
        // 绕回环首时，本段即将被覆写，而 GPU 可能仍在读取上一轮写进这一段的
        // 顶点流。段数是按「一次 beginFrame 对应一次呈现」估算的，但宿主一次
        // 绘制可以连开两帧（离屏缓存 + 合成），CPU 因此比预估更快地绕回同一
        // 段；此时不等 GPU 完成就写，会让画面局部出现随机颜色/错位的碎片
        // （顶点位置来自新帧、颜色来自旧帧的其他图层）。
        // 只在绕回处等待：一次完整等待已覆盖此前提交的全部读取，因此每轮
        // 只付一次同步代价，而不是每次 beginFrame 都等。
        if (m_segment == 0 && m_device)
        {
            m_device->waitIdle();
        }
        m_segmentBase = m_capacity * m_segment;
        m_cursor = m_segmentBase;
        m_flushed = m_cursor;
    }

    bool TransientRing::allocate(uint64_t sizeBytes, TransientAlloc* out)
    {
        if (!out || sizeBytes == 0 || !m_device)
        {
            return false;
        }
        *out = TransientAlloc{};

        // 16 字节对齐：足够任何 float4 顶点属性，也满足多数后端的
        // 顶点缓冲偏移要求
        const uint64_t aligned = (sizeBytes + 15ull) & ~15ull;
        const uint64_t segmentEnd = m_segmentBase + m_capacity;

        if (m_cursor + aligned <= segmentEnd)
        {
            out->buffer = m_publicHandle;
            out->cpuPtr = m_staging.data() + m_cursor;
            out->offset = static_cast<uint32_t>(m_cursor);
            out->sizeBytes = static_cast<uint32_t>(sizeBytes);
            m_cursor += aligned;
            if (m_cursor - m_segmentBase > m_highWater)
            {
                m_highWater = m_cursor - m_segmentBase;
            }
            return true;
        }

        // 超出单帧容量：单独开一个缓冲，本帧末释放。
        // 不做回绕覆盖——覆盖已提交命令引用的数据会让画面随机缺块。
        m_log.warn("[rt] transient buffer single-frame capacity insufficient (used %llu / %llu bytes), "
                   "allocating temporary buffer for %llu bytes this frame. Increase RuntimeDesc::transientBufferBytes",
            static_cast<unsigned long long>(m_cursor - m_segmentBase),
            static_cast<unsigned long long>(m_capacity),
            static_cast<unsigned long long>(sizeBytes));

        Overflow overflow{};
        RHI::BufferDesc desc{};
        desc.size = aligned;
        desc.usage = RHI::BufferUsage::Vertex | RHI::BufferUsage::Index;
        desc.access = RHI::MemoryAccess::CpuToGpu;
        desc.debugName = "RxTransientOverflow";
        overflow.buffer = m_device->createBuffer(desc);
        if (!overflow.buffer.valid())
        {
            m_log.error("[rt] transient overflow buffer creation failed");
            return false;
        }
        overflow.staging.assign(static_cast<size_t>(aligned), 0);

        if (!m_owner)
        {
            m_device->destroyBuffer(overflow.buffer);
            return false;
        }
        // 溢出缓冲也要有公共句柄，否则 DrawCommand 无法引用它
        overflow.publicHandle = static_cast<BufferHandle>(m_owner->buffers.insert(overflow.buffer));

        out->buffer = overflow.publicHandle;
        out->cpuPtr = overflow.staging.data();
        out->offset = 0;
        out->sizeBytes = static_cast<uint32_t>(sizeBytes);

        m_overflow.push_back(std::move(overflow));
        return true;
    }

    void TransientRing::flush()
    {
        if (!m_device)
        {
            return;
        }
        if (m_cursor > m_flushed)
        {
            m_device->writeBuffer(m_buffer, m_flushed, m_staging.data() + m_flushed, m_cursor - m_flushed);
            m_flushed = m_cursor;
        }
        for (Overflow& overflow : m_overflow)
        {
            if (!overflow.staging.empty())
            {
                m_device->writeBuffer(overflow.buffer, 0, overflow.staging.data(), overflow.staging.size());
            }
        }
    }

    // ==================== Runtime：创建与销毁 ====================

    bool Runtime::create(const RuntimeDesc& desc)
    {
        logBridge.callback = desc.logCallback;
        logBridge.userData = desc.logUserData;
        log = RHI::RhiLogger(desc.logCallback ? &LogBridge::forward : nullptr, &logBridge);

        RHI::DeviceDesc deviceDesc{};
        deviceDesc.backend = toRhiBackend(desc.backend);
        deviceDesc.enableValidation = desc.enableValidation != 0;
        deviceDesc.logCallback = desc.logCallback ? &LogBridge::forward : nullptr;
        deviceDesc.logUserData = &logBridge;
        deviceDesc.applicationName = desc.applicationName ? desc.applicationName : "RenderX";
        // GL 后端专用：宿主（Qt）注入的符号解析入口。nullptr 时后端用平台默认实现。
        deviceDesc.glGetProcAddress = desc.glGetProcAddress;

        device = RHI::createDevice(deviceDesc);
        if (!device)
        {
            // createDevice 已经通过同一个回调报告了具体原因
            return false;
        }

        // 公共 Capabilities 是内部 Capabilities 的子集投影：
        // 公共 ABI 只暴露调用方真正需要用来决策的项。
        const RHI::Capabilities& rhiCaps = device->capabilities();
        caps = Capabilities{};
        switch (rhiCaps.backend)
        {
        case RHI::BackendKind::Null:
            caps.backend = Backend::Null;
            break;
        case RHI::BackendKind::OpenGL:
            caps.backend = Backend::OpenGL;
            break;
        case RHI::BackendKind::Metal:
            caps.backend = Backend::Metal;
            break;
        case RHI::BackendKind::Vulkan:
            caps.backend = Backend::Vulkan;
            break;
        }
        std::snprintf(caps.deviceName, sizeof(caps.deviceName), "%s", rhiCaps.deviceName);
        std::snprintf(caps.driverInfo, sizeof(caps.driverInfo), "%s", rhiCaps.driverInfo);
        caps.computeShaders = rhiCaps.computeShaders ? 1 : 0;
        caps.indirectDraw = rhiCaps.indirectDraw ? 1 : 0;
        caps.storageBuffers = rhiCaps.storageBuffers ? 1 : 0;
        caps.wireframeFill = rhiCaps.wireframeFill ? 1 : 0;
        caps.persistentMapping = rhiCaps.persistentMapping ? 1 : 0;
        caps.timestampQueries = rhiCaps.timestampQueries ? 1 : 0;
        caps.maxLineWidth = rhiCaps.maxLineWidth;
        caps.maxSampleCount = static_cast<uint8_t>(rhiCaps.maxSampleCount > 255 ? 255 : rhiCaps.maxSampleCount);
        caps.maxTextureSize = rhiCaps.maxTextureSize;
        caps.maxColorAttachments = rhiCaps.maxColorAttachments;
        caps.uniformBufferOffsetAlignment = rhiCaps.uniformBufferOffsetAlignment;
        caps.maxFramesInFlight = rhiCaps.maxFramesInFlight;

        // MSAA 采样数：Runtime 级设置（管线对象共享，采样数必须与所有附件一致）。
        // 0（旧调用方零初始化）→ 关闭，与引入前行为完全一致；
        // 非法值或超出后端上限时降级并记录告警，绝不把不一致的值传给后端。
        sampleCount = normalizeSampleCount(desc.sampleCount, rhiCaps.maxSampleCount);
        if (sampleCount != (desc.sampleCount == 0 ? 1 : desc.sampleCount))
        {
            log.warn("[rt] sampleCount=%u requested, using %u (backend max=%u)",
                desc.sampleCount,
                sampleCount,
                rhiCaps.maxSampleCount);
        }

        // 采样器：文本图集与位图都用线性过滤 + 边缘钳制
        RHI::SamplerDesc samplerDesc{};
        samplerDesc.debugName = "RxDefaultSampler";
        defaultSampler = device->createSampler(samplerDesc);

        constexpr uint64_t kDefaultTransientBytes = 32ull * 1024ull * 1024ull;
        // TransientAlloc::offset 是 uint32，而环形缓冲总大小是单段容量 × 段数，
        // 因此单段上限为 2GB。超出会让偏移静默回绕，画面表现为随机错位。
        constexpr uint64_t kMaxTransientBytes = 0x80000000ull;
        uint64_t transientBytes = desc.transientBufferBytes != 0 ? desc.transientBufferBytes : kDefaultTransientBytes;
        if (transientBytes > kMaxTransientBytes)
        {
            log.warn("[rt] transientBufferBytes=%llu exceeds per-segment limit %llu, clamped",
                static_cast<unsigned long long>(transientBytes),
                static_cast<unsigned long long>(kMaxTransientBytes));
            transientBytes = kMaxTransientBytes;
        }
        if (!transient.initialize(this, transientBytes))
        {
            destroy();
            return false;
        }  // 环形缓冲本体也要有公共句柄，DrawCommand 才能引用
        transient.setPublicHandle(static_cast<BufferHandle>(buffers.insert(transient.rhiBuffer())));

        // materials[0] 保留：DrawCommand::materialIndex == 0 表示「无材质」
        materials.resize(1);
        // pipelines[0] 保留：pipelineIndex == 0 表示「让 Runtime 自己解析」
        pipelines.resize(1);
        pipelineNeedsLighting.resize(1);
        pipelineKeys.resize(1);

        if (!ensureDefaultPipelines())
        {
            log.warn(
                "[rt] some built-in pipelines failed to create, related draws will be skipped");
        }

        log.debug("[rt] Runtime ready: backend=%s device=%s transient=%llu bytes",
            rxBackendName(caps.backend),
            caps.deviceName,
            static_cast<unsigned long long>(transientBytes));
        return true;
    }

    void Runtime::destroy()
    {
        // 销毁契约：必须先销毁所有 Session，再销毁所有 Surface，最后销毁
        // Runtime。顺序很重要：Session 引用 Surface，Surface 引用设备。
        //
        // 仍有子对象存活时拒绝销毁，保持 Runtime 可用：直接 delete 会绕过
        // Session::destroy（漏掉自动深度纹理、破坏进行中的帧配对），并留下
        // 宿主手里的野句柄。拒绝而不是强拆，让宿主能补上缺失的销毁再重试。
        // （C API 入口 rxRuntimeDestroy 会在调用这里之前做同样的检查；
        // 这里是内部防御，防止直接调 destroy()。）
        if (!sessions.empty() || !surfaces.empty())
        {
            log.error(
                "[rt] Runtime::destroy: refused, %zu session(s) and %zu surface(s) still alive; "
                "destroy Sessions first, then Surfaces, then the Runtime",
                sessions.size(),
                surfaces.size());
            return;
        }

        // 绘制列表先拆：它引用几何仓里的块，反过来则不引用。
        for (DrawList* list : drawLists)
        {
            if (list)
            {
                list->shutdown();
                delete list;
            }
        }
        drawLists.clear();

        // 几何仓的 shutdown 会 device->destroyBuffer 并从 buffers 表摘除自己，
        // 因此必须早于下面的 buffers 统一清理，否则同一个缓冲被销毁两次。
        for (GeometryStore* store : geometryStores)
        {
            if (store)
            {
                store->shutdown();
                delete store;
            }
        }
        geometryStores.clear();

        // 字体的 CPU 侧对象。图集纹理在下面的 textures 循环里统一销毁。
        destroyAllFonts();

        transient.shutdown();

        if (device)
        {
            for (auto& entry : textureBindGroups)
            {
                device->destroyBindGroup(entry.second);
            }
            textureBindGroups.clear();

            // 光照 UBO 不登记进 buffers 句柄表：它没有公共 BufferHandle，
            // 登记反而会在下面的 buffers 遍历里被第二次销毁。
            if (lightingBindGroup.valid())
            {
                device->destroyBindGroup(lightingBindGroup);
                lightingBindGroup = {};
            }
            if (neutralLightingBindGroup.valid())
            {
                device->destroyBindGroup(neutralLightingBindGroup);
                neutralLightingBindGroup = {};
            }
            if (lightingUbo.valid())
            {
                device->destroyBuffer(lightingUbo);
                lightingUbo = {};
            }

            // 注意：管线句柄只在 pipelines 里各出现一次。
            // 旧实现同时持有 m_pipelines 与 PipelineStateManager 的缓存，
            // 销毁时两处都释放同一批句柄，构成双重释放。
            for (RHI::PipelineHandle pipeline : pipelines)
            {
                if (pipeline.valid())
                {
                    device->destroyPipeline(pipeline);
                }
            }
            pipelines.clear();
            pipelineNeedsLighting.clear();
            pipelineCache.clear();

            for (auto& entry : shaders)
            {
                device->destroyShader(entry.second);
            }
            shaders.clear();

            for (RHI::TextureHandle texture : textures)
            {
                device->destroyTexture(texture);
            }
            textures.clear();

            for (RHI::BufferHandle buffer : buffers)
            {
                device->destroyBuffer(buffer);
            }
            buffers.clear();

            if (defaultSampler.valid())
            {
                device->destroySampler(defaultSampler);
                defaultSampler = {};
            }

            RHI::destroyDevice(device);
            device = nullptr;
        }

        materials.clear();
        log.info("[rt] Runtime destroyed");
    }

    // ==================== Runtime：缓冲 ====================

    BufferHandle Runtime::createBuffer(const BufferDesc& desc)
    {
        if (!device || desc.sizeBytes == 0)
        {
            log.error("[rt] rxBufferCreate: sizeBytes is 0");
            return BufferHandle::Invalid;
        }
        RHI::BufferDesc rhiDesc{};
        rhiDesc.size = desc.sizeBytes;
        // 公共 ABI 只区分「CPU 是否频繁写」，用途在 RT 侧统一按
        // 顶点+索引开放：2D 路径的同一段瞬态内存会同时用作两者。
        rhiDesc.usage = RHI::BufferUsage::Vertex | RHI::BufferUsage::Index;
        rhiDesc.access = desc.cpuWritable ? RHI::MemoryAccess::CpuToGpu : RHI::MemoryAccess::GpuOnly;
        rhiDesc.debugName = "RxBuffer";

        const RHI::BufferHandle rhi = device->createBuffer(rhiDesc);
        if (!rhi.valid())
        {
            return BufferHandle::Invalid;
        }
        return static_cast<BufferHandle>(buffers.insert(rhi));
    }

    RHI::BufferHandle Runtime::resolveBuffer(BufferHandle handle)
    {
        if (handle == BufferHandle::Invalid)
        {
            return {};
        }
        const RHI::BufferHandle* found = buffers.find(static_cast<uint64_t>(handle));
        return found ? *found : RHI::BufferHandle{};
    }

    void Runtime::destroyBuffer(BufferHandle handle)
    {
        const RHI::BufferHandle rhi = resolveBuffer(handle);
        if (!rhi.valid())
        {
            log.warn("[rt] rxBufferDestroy: handle invalid or already destroyed");
            return;
        }
        if (handle == transient.publicHandle())
        {
            log.error(
                "[rt] rxBufferDestroy: cannot destroy transient ring buffer, it is owned by Runtime");
            return;
        }
        device->destroyBuffer(rhi);
        buffers.erase(static_cast<uint64_t>(handle));
    }

    RxResult Runtime::uploadBuffer(BufferHandle handle, uint64_t offset, uint64_t sizeBytes, const void* data)
    {
        const RHI::BufferHandle rhi = resolveBuffer(handle);
        if (!rhi.valid() || !data || sizeBytes == 0)
        {
            return RxResult::ErrorInvalidArgument;
        }
        const RHI::RhiResult result = device->writeBuffer(rhi, offset, data, sizeBytes);
        return result == RHI::RhiResult::Ok ? RxResult::Ok : RxResult::ErrorInvalidArgument;
    }

    // ==================== Runtime：纹理与材质 ====================

    TextureHandle Runtime::createTexture(const TextureDesc& desc)
    {
        if (!device || desc.width == 0 || desc.height == 0)
        {
            log.error("[rt] rxTextureCreate: dimensions are 0");
            return TextureHandle::Invalid;
        }
        RHI::TextureDesc rhiDesc{};
        rhiDesc.width = desc.width;
        rhiDesc.height = desc.height;
        rhiDesc.format = RHI::Format::RGBA8Unorm;
        rhiDesc.usage = RHI::TextureUsage::Sampled;
        rhiDesc.debugName = "RxTexture";

        const RHI::TextureHandle rhi = device->createTexture(rhiDesc);
        if (!rhi.valid())
        {
            return TextureHandle::Invalid;
        }
        const auto handle = static_cast<TextureHandle>(textures.insert(rhi));

        if (desc.rgba && desc.rgbaBytes > 0)
        {
            RHI::Rect2D region{ 0, 0, desc.width, desc.height };
            device->writeTexture(rhi, 0, region, desc.rgba, desc.rgbaBytes);
        }
        return handle;
    }

    void Runtime::destroyTexture(TextureHandle handle)
    {
        const RHI::TextureHandle* found = textures.find(static_cast<uint64_t>(handle));
        if (!found)
        {
            log.warn("[rt] rxTextureDestroy: handle invalid or already destroyed");
            return;
        }
        // 该纹理的绑定组随之失效，必须一并销毁，否则下次同句柄值
        // 复用时会拿到指向旧纹理的绑定组
        auto cached = textureBindGroups.find(static_cast<uint64_t>(handle));
        if (cached != textureBindGroups.end())
        {
            device->destroyBindGroup(cached->second);
            textureBindGroups.erase(cached);
        }
        device->destroyTexture(*found);
        textures.erase(static_cast<uint64_t>(handle));
    }

    RxResult Runtime::updateTexture(TextureHandle handle, const TextureDesc& desc)
    {
        const RHI::TextureHandle* found = textures.find(static_cast<uint64_t>(handle));
        if (!found || !desc.rgba || desc.rgbaBytes == 0)
        {
            return RxResult::ErrorInvalidArgument;
        }
        RHI::Rect2D region{ 0, 0, desc.width, desc.height };
        const RHI::RhiResult result = device->writeTexture(*found, 0, region, desc.rgba, desc.rgbaBytes);
        return result == RHI::RhiResult::Ok ? RxResult::Ok : RxResult::ErrorInvalidArgument;
    }

    TextureHandle Runtime::createRenderTargetTexture(const RenderTargetDesc& desc)
    {
        if (!device || desc.width == 0 || desc.height == 0)
        {
            log.error("[rt] rxTextureCreateRenderTarget: dimensions are 0");
            return TextureHandle::Invalid;
        }
        // Must include ColorAttachment or DepthStencilAttachment
        const bool hasColor =
            (static_cast<uint32_t>(desc.usage) & static_cast<uint32_t>(TextureUsageFlag::ColorAttachment)) != 0;
        const bool hasDepth =
            (static_cast<uint32_t>(desc.usage) & static_cast<uint32_t>(TextureUsageFlag::DepthStencilAttachment)) != 0;
        if (!hasColor && !hasDepth)
        {
            log.error(
                "[rt] rxTextureCreateRenderTarget: must include ColorAttachment or DepthStencilAttachment usage");
            return TextureHandle::Invalid;
        }

        RHI::TextureDesc rhiDesc{};
        rhiDesc.width = desc.width;
        rhiDesc.height = desc.height;
        rhiDesc.format = hasColor ? RHI::Format::RGBA8Unorm : RHI::Format::D32Float;
        rhiDesc.usage = RHI::TextureUsage::Sampled;

        if (hasColor)
        {
            rhiDesc.usage = rhiDesc.usage | RHI::TextureUsage::ColorAttachment;
        }
        if (static_cast<uint32_t>(desc.usage) & static_cast<uint32_t>(TextureUsageFlag::TransferSrc))
        {
            rhiDesc.usage = rhiDesc.usage | RHI::TextureUsage::TransferSrc;
        }
        if (hasDepth)
        {
            rhiDesc.usage = rhiDesc.usage | RHI::TextureUsage::DepthStencilAttachment;
            // 深度纹理不需要 Sampled 用途
            rhiDesc.usage = RHI::TextureUsage::DepthStencilAttachment;
        }

        rhiDesc.debugName = "RxRenderTarget";

        const RHI::TextureHandle rhi = device->createTexture(rhiDesc);
        if (!rhi.valid())
        {
            return TextureHandle::Invalid;
        }
        return static_cast<TextureHandle>(textures.insert(rhi));
    }

    RHI::BindGroupHandle Runtime::bindGroupForTexture(TextureHandle handle)
    {
        const auto key = static_cast<uint64_t>(handle);
        auto cached = textureBindGroups.find(key);
        if (cached != textureBindGroups.end())
        {
            return cached->second;
        }
        const RHI::TextureHandle* found = textures.find(key);
        if (!found)
        {
            return {};
        }

        RHI::TextureBinding binding{};
        binding.set = 0;
        binding.binding = 0;
        binding.texture = *found;
        binding.sampler = defaultSampler;

        RHI::BindGroupDesc desc{};
        desc.textures = &binding;
        desc.textureCount = 1;
        desc.debugName = "RxTextureBindGroup";

        const RHI::BindGroupHandle group = device->createBindGroup(desc);
        if (group.valid())
        {
            textureBindGroups.emplace(key, group);
        }
        return group;
    }

    uint16_t Runtime::addMaterial(const MaterialDesc& desc)
    {
        // 优先复用 removeMaterial 释放的槽位：否则「建 10 万个材质 → 删掉 →
        // 再建」会让 materials 无限增长，而空闲槽位的内容本就已经清零。
        if (!m_freeMaterials.empty())
        {
            const uint16_t index = m_freeMaterials.back();
            m_freeMaterials.pop_back();
            materials[index] = desc;
            return index;
        }
        if (materials.size() >= 0xFFFF)
        {
            // 0xFFFF 是索引宽度硬顶（0 保留给「无材质」，可用下标 1..0xFFFE）。
            // 调用方拿到 0 会把图元回落到默认材质，因此这里必须把在用/空闲
            // 情况写进日志，便于判断是「真的建了这么多」还是「引用没释放」。
            log.error("[rt] rxMaterialAdd: material table full (%llu slots, %llu free), index width is uint16",
                static_cast<unsigned long long>(materials.size()),
                static_cast<unsigned long long>(m_freeMaterials.size()));
            return 0;
        }
        materials.push_back(desc);
        return static_cast<uint16_t>(materials.size() - 1);
    }

    RxResult Runtime::updateMaterial(uint16_t index, const MaterialDesc& desc)
    {
        if (index == 0 || index >= materials.size())
        {
            return RxResult::ErrorInvalidArgument;
        }
        materials[index] = desc;
        return RxResult::Ok;
    }

    RxResult Runtime::removeMaterial(uint16_t index)
    {
        if (index == 0 || index >= materials.size())
        {
            return RxResult::ErrorInvalidArgument;
        }
        // 内容清零（不是从 vector 里抹掉）：materialIndex 是绘制命令里的
        // 下标，抹掉会让后面所有材质整体前移，已提交命令的引用全部错位。
        // 空闲槽位由 addMaterial 复用，见那里的空闲链表。
        materials[index] = MaterialDesc{};
        m_freeMaterials.push_back(index);
        return RxResult::Ok;
    }

    // ==================== Runtime：增量渲染 ====================

    GeometryStoreHandle Runtime::createGeometryStore(const GeometryStoreDesc& desc)
    {
        if (!device)
        {
            return GeometryStoreHandle::Invalid;
        }
        auto* store = new GeometryStore();
        if (!store->initialize(this, desc))
        {
            // initialize 内部已记录具体原因
            delete store;
            return GeometryStoreHandle::Invalid;
        }
        return static_cast<GeometryStoreHandle>(geometryStores.insert(store));
    }

    GeometryStore* Runtime::resolveGeometryStore(GeometryStoreHandle handle)
    {
        if (handle == GeometryStoreHandle::Invalid)
        {
            return nullptr;
        }
        GeometryStore** found = geometryStores.find(static_cast<uint64_t>(handle));
        return found ? *found : nullptr;
    }

    void Runtime::destroyGeometryStore(GeometryStoreHandle handle)
    {
        GeometryStore* store = resolveGeometryStore(handle);
        if (!store)
        {
            log.warn("[rt] rxGeometryStoreDestroy: handle invalid or already destroyed");
            return;
        }
        // 仓销毁后，任何仍引用它的 DrawCommand 都会在 resolveBuffer 时拿到
        // 无效句柄并被跳过（带 warn），不会崩——但调用方应当先清理 DrawList。
        store->shutdown();
        delete store;
        geometryStores.erase(static_cast<uint64_t>(handle));
    }

    uint64_t Runtime::flushGeometryStores()
    {
        uint64_t uploaded = 0;
        for (GeometryStore* store : geometryStores)
        {
            if (!store)
            {
                continue;
            }
            // 先清零再 flush，于是 uploadBytesThisFrame 恰好是本次的增量。
            // 跨帧累加会让统计随运行时长单调增长，失去意义。
            store->resetFrameCounters();
            store->flush();
            uploaded += store->uploadBytesThisFrame();
        }
        return uploaded;
    }

    DrawListHandle Runtime::createDrawList(const DrawListDesc& desc)
    {
        auto* list = new DrawList();
        if (!list->initialize(this, desc))
        {
            delete list;
            return DrawListHandle::Invalid;
        }
        return static_cast<DrawListHandle>(drawLists.insert(list));
    }

    DrawList* Runtime::resolveDrawList(DrawListHandle handle)
    {
        if (handle == DrawListHandle::Invalid)
        {
            return nullptr;
        }
        DrawList** found = drawLists.find(static_cast<uint64_t>(handle));
        return found ? *found : nullptr;
    }

    void Runtime::destroyDrawList(DrawListHandle handle)
    {
        DrawList* list = resolveDrawList(handle);
        if (!list)
        {
            log.warn("[rt] rxDrawListDestroy: handle invalid or already destroyed");
            return;
        }
        list->shutdown();
        delete list;
        drawLists.erase(static_cast<uint64_t>(handle));
    }

    // ==================== Runtime：管线 ====================

    namespace
    {
        /**
         * @brief GLSL 名 -> Metal metallib 的嵌入名
         *
         * 约定（与 CMake 的 .metal 编译规则一致）：
         *   world_p3c3.vert -> world_p3c3_vert.metallib
         *   world_p3c3.frag -> world_p3c3_frag.metallib
         *
         * 每个 metallib 只含一个入口函数：片段是共享的（world_p3c3.frag 同时
         * 服务 world_p3c3 与 screen_p3c3 两条管线），把顶点与片段打包进同一份库
         * 会让「共享片段」无法被独立引用。
         */
        bool makeMetalShaderName(const char* glslName, char* out, size_t outSize)
        {
            if (glslName == nullptr || out == nullptr || outSize == 0)
            {
                return false;
            }
            const char* dot = std::strrchr(glslName, '.');
            if (dot == nullptr || dot == glslName || dot[1] == '\0')
            {
                return false;
            }
            const int written =
                std::snprintf(out, outSize, "%.*s_%s.metallib", static_cast<int>(dot - glslName), glslName, dot + 1);
            return written > 0 && static_cast<size_t>(written) < outSize;
        }

        /// MSL 的顶点/片段函数不能都叫 main，故按 stage 约定入口名
        const char* metalEntryPointFor(const char* glslName)
        {
            if (glslName == nullptr)
            {
                return "main";
            }
            const char* dot = std::strrchr(glslName, '.');
            if (dot != nullptr && std::strcmp(dot, ".vert") == 0)
            {
                return "vs_main";
            }
            if (dot != nullptr && std::strcmp(dot, ".frag") == 0)
            {
                return "fs_main";
            }
            return "main";
        }
    }  // namespace

    RHI::ShaderHandle Runtime::shaderByName(const char* name)
    {
        if (!name || !device)
        {
            return {};
        }
        auto cached = shaders.find(name);
        if (cached != shaders.end())
        {
            return cached->second;
        }

        // 名字刻意不叫 caps：Runtime 已有同名成员，局部变量会遮蔽它（/W4 的 C4458）
        const RHI::Capabilities& backendCaps = device->capabilities();
        RHI::ShaderDesc desc{};
        desc.debugName = name;

        if (backendCaps.acceptedShaderLanguage == RHI::ShaderLanguage::MetalLib)
        {
            // Metal：GLSL 名映射为 metallib 的嵌入名，入口名按 stage 区分。
            char metalName[128] = {};
            if (!makeMetalShaderName(name, metalName, sizeof(metalName)))
            {
                log.error("[rt] cannot derive a Metal shader name from \"%s\"", name);
                return {};
            }
            shader::ShaderBlob blob{};
            if (!shader::find(metalName, shader::Language::MetalLib, &blob) || blob.data == nullptr ||
                blob.sizeBytes == 0)
            {
                // shaderLibrary 本身不打印日志（保持零业务耦合），
                // 因此这里把可用条目数一并报出来，便于区分「名字写错」
                // 与「shader 根本没被嵌进来」。
                log.error(
                    "[rt] built-in Metal shader \"%s\" not found (%u entries embedded)", metalName, shader::count());
                return {};
            }
            desc.language = RHI::ShaderLanguage::MetalLib;
            desc.data = blob.data;
            desc.sizeBytes = blob.sizeBytes;
            desc.entryPoint = metalEntryPointFor(name);
        }
        else
        {
            const char* source = shader::glslSource(name);
            if (!source)
            {
                log.error("[rt] built-in shader \"%s\" not found (%u entries embedded)", name, shader::count());
                return {};
            }
            desc.language = RHI::ShaderLanguage::GlslSource;
            desc.data = source;
            desc.sizeBytes = std::strlen(source);
        }

        const RHI::ShaderHandle handle = device->createShader(desc);
        if (handle.valid())
        {
            shaders.emplace(name, handle);
        }
        return handle;
    }

    uint16_t Runtime::createPipelineFromKey(const PipelineKey& key)
    {
        auto cached = pipelineCache.find(key);
        if (cached != pipelineCache.end())
        {
            return cached->second;
        }

        ShaderPair pair = defaultShadersFor(key.vertexFormat, key.space, key.topology);
        if (!key.shaderName.empty())
        {
            pair.vertex = key.shaderName.c_str();
        }
        if (!key.fragmentShaderName.empty())
        {
            pair.fragment = key.fragmentShaderName.c_str();
        }
        if (!pair.vertex || !pair.fragment)
        {
            log.error("[rt] cannot find built-in shader for vertexFormat=%d space=%d "
                      "(no semantically correct shader for this combination, see defaultShadersFor)",
                static_cast<int>(key.vertexFormat),
                static_cast<int>(key.space));
            return 0;
        }

        const RHI::ShaderHandle vs = shaderByName(pair.vertex);
        const RHI::ShaderHandle fs = shaderByName(pair.fragment);
        if (!vs.valid() || !fs.valid())
        {
            return 0;
        }

        const VertexLayout layout = vertexLayoutFor(key.vertexFormat);
        RHI::VertexBufferLayout bufferLayout{};
        bufferLayout.slot = 0;
        bufferLayout.stride = layout.stride;
        bufferLayout.perInstance = false;

        // 绑定槽位按需声明：
        // - 带纹理的格式声明一个采样纹理（binding 0）
        // - 3D 网格格式声明 FrameUniforms（binding 1，光照参数）
        // 二者互不重叠，因此用同一个数组按顺序填。
        RHI::BindingSlot bindingSlots[2]{};
        uint32_t bindingCount = 0;
        const bool needsTexture = key.vertexFormat == VertexFormat::P2T2C4 || key.vertexFormat == VertexFormat::P3T2C4;
        const bool needsLighting = key.vertexFormat == VertexFormat::P3N3;
        if (needsTexture)
        {
            bindingSlots[bindingCount].set = 0;
            bindingSlots[bindingCount].binding = 0;
            bindingSlots[bindingCount].type = RHI::BindingType::SampledTexture;
            bindingSlots[bindingCount].glName = "uTex";
            bindingCount += 1;
        }
        if (needsLighting)
        {
            bindingSlots[bindingCount].set = 0;
            bindingSlots[bindingCount].binding = kFrameUniformBinding;
            bindingSlots[bindingCount].type = RHI::BindingType::UniformBuffer;
            bindingSlots[bindingCount].glName = kFrameUniformBlockName;
            bindingCount += 1;
        }

        RHI::GraphicsPipelineDesc desc{};
        desc.vertexShader = vs;
        desc.fragmentShader = fs;
        desc.topology = toRhiTopology(key.topology);
        desc.attributes = layout.attributes;
        desc.attributeCount = layout.attributeCount;
        desc.bufferLayouts = &bufferLayout;
        desc.bufferLayoutCount = 1;
        desc.bindings = bindingCount > 0 ? bindingSlots : nullptr;
        desc.bindingCount = bindingCount;
        desc.pushConstantBytes = kPushConstantBytes;
        desc.raster.lineWidth = key.lineWidth;
        // 线框：Metal 无原生等价，后端在 Capabilities 里声明支持性，
        // 不支持时退化为实心——比整条管线建不出来要好。
        desc.raster.fillMode = key.fillMode == FillMode::Wireframe ? RHI::FillMode::Wireframe : RHI::FillMode::Solid;
        desc.raster.depthBiasConstant = key.depthBiasConstant;
        desc.raster.depthBiasSlope = key.depthBiasSlope;
        desc.depthStencil.depthTestEnable = key.depthTest != 0;
        desc.depthStencil.depthWriteEnable = key.depthWrite != 0;
        desc.depthStencil.depthCompare = toRhiCompareOp(key.depthFunc);
        // 深度附件格式同样烘在管线对象里（Metal 的 depthAttachmentPixelFormat）：
        // Unknown 表示无深度附件，Metal 侧据此不设置像素格式。
        desc.depthStencil.format = key.depthFormat;
        desc.blend[0].enable = key.blendEnable != 0;
        desc.blend[0].srcColor = toRhiBlendFactor(key.srcBlend);
        desc.blend[0].dstColor = toRhiBlendFactor(key.dstBlend);
        desc.blend[0].srcAlpha = toRhiBlendFactor(key.srcBlend);
        desc.blend[0].dstAlpha = toRhiBlendFactor(key.dstBlend);
        desc.colorAttachmentCount = 1;
        // 必须显式声明：Metal/Vulkan 在创建管线时就把附件格式烘进对象
        // （见 rhiCore.h 的 GraphicsPipelineDesc 说明）。留 Unknown 会让
        // Metal 建出一条 MTLPixelFormatInvalid 的管线——setRenderPipelineState
        // 被拒，而录制期不报错，表现为「管线建出来了、绘制也提交了，画面全空」。
        desc.colorFormats[0] = key.colorFormat;
        // MSAA 采样数必须与附件一致，Metal 把它烘进 MTLRenderPipelineState；
        // GL 忽略该字段（由 FBO 决定）。
        desc.sampleCount = sampleCount;
        desc.debugName = pair.vertex;

        const RHI::PipelineHandle handle = device->createGraphicsPipeline(desc);
        if (!handle.valid())
        {
            return 0;
        }
        if (pipelines.size() >= 0xFFFF)
        {
            log.error("[rt] pipeline count reached uint16 limit");
            device->destroyPipeline(handle);
            return 0;
        }

        pipelines.push_back(handle);
        pipelineNeedsLighting.push_back(needsLighting ? 1u : 0u);
        pipelineKeys.push_back(key);
        const auto index = static_cast<uint16_t>(pipelines.size() - 1);
        pipelineCache.emplace(key, index);
        // 深度格式进缓存键的取证日志（Test/RenderxMetalTests.mm 的
        // Mesh3DPipelineVariantIsKeyedByDepthFormat 依赖这行）。
        //
        // 这里**不能按时间节流**：本函数只在 pipelineCache 未命中时执行，
        // 每个键本来就只建一次，日志量已经被缓存天然限死（上限 0xFFFF 条）；
        // 反而曾经加过一段「200ms 内只打一条」的进程级 static 节流，把
        // 「一条管线 = 一行取证日志」的契约破坏了：
        //   - 同一进程里其它 Runtime（每个 GTest fixture 都会新建一个）刚打过日志，
        //     本用例的两帧就可能被静默吞掉，断言随机拿到 0 条；
        //   - 同一帧里连续补建两条不同键的管线也会被吞掉一条。
        // 结果就是测试按运行顺序随机失败，而这行日志本身就是为了给
        // 「深度格式是否进了缓存键」留证据的，丢一条等于证据链断了。
        // log.debug("[rt] pipeline created idx=%u colorFmt=%d depthFmt=%d",
        //     index,
        //     static_cast<int>(key.colorFormat),
        //     static_cast<int>(key.depthFormat));
        return index;
    }

    uint16_t Runtime::createPipeline(const PipelineDesc& desc)
    {
        PipelineKey key{};
        key.vertexFormat = desc.vertexFormat;
        // 公共 PipelineDesc 没有 space 字段：空间由 shaderName 或
        // 绘制命令的 space 决定。这里按 World 建，屏幕空间管线请走
        // rxPipelineGetDefault 或让 Runtime 按 DrawCommand::space 解析。
        key.space = RenderSpace::World;
        key.topology = desc.topology;
        key.depthTest = desc.depthTest;
        key.depthWrite = desc.depthWrite;
        key.blendEnable = desc.blendEnable;
        key.srcBlend = desc.srcBlend;
        key.dstBlend = desc.dstBlend;
        key.depthFunc = desc.depthFunc;
        key.fillMode = desc.fillMode;
        // 深度偏移与 fillMode 同属管线固定状态，必须进缓存键，
        // 否则同格式同拓扑的「有偏移」与「无偏移」两条管线会塌缩成一条。
        key.depthBiasConstant = desc.depthBiasConstant;
        key.depthBiasSlope = desc.depthBiasSlope;
        key.lineWidth = 1.0f;
        key.shaderName = desc.shaderName ? desc.shaderName : "";
        // 公共 PipelineDesc 没有附件格式字段，取「窗口交换链」这个默认目标；
        // 离屏渲染的调用方由 Runtime 按 DrawCommand 解析管线时补建对应变体。
        key.colorFormat = defaultColorFormat();
        return createPipelineFromKey(key);
    }

    RHI::Format Runtime::defaultColorFormat() const
    {
        for (const Surface* candidate : surfaces)
        {
            if (candidate != nullptr && candidate->rhi != nullptr)
            {
                return candidate->rhi->colorFormat();
            }
        }
        // 还没有 Surface（内建管线在 Runtime::create 里就建出来了）：
        // 用 RHI 各后端的默认交换链格式。GL 后端不使用该字段。
        return RHI::Format::BGRA8Unorm;
    }

    uint16_t Runtime::resolvePipeline(VertexFormat format,
        RenderSpace space,
        PrimitiveTopology topology,
        RHI::Format colorFormat,
        RHI::Format depthFormat,
        float lineWidth,
        const char* fragmentShaderOverride,
        const PipelineStateHint* stateOverride)
    {
        // 深度/填充默认由顶点格式决定（2D 关深度、P3N3 开深度），
        // 调用方需要别的组合时给 stateOverride——内建管线表就是这么区分
        // Mesh3D / Mesh3DWire / Highlight3D 的。
        const PipelineStateHint state = stateOverride ? *stateOverride : defaultStateFor(format);

        PipelineKey key{};
        key.vertexFormat = format;
        key.space = space;
        key.topology = topology;
        key.colorFormat = colorFormat;
        // 附件格式由调用方按当前渲染目标传入（Session::currentDepthFormat），
        // 与本格式是否开深度测试无关：格式描述「有没有深度附件」，
        // state.depthTest 描述「开不开深度测试」。
        key.depthFormat = depthFormat;
        key.depthTest = state.depthTest;
        key.depthWrite = state.depthWrite;
        // 混合状态必须来自 state：不透明网格要关混合，否则 alpha=1 时虽然
        // 结果相同，但半透明网格需要的是「后画覆盖先画」以外的真实混色。
        key.blendEnable = state.blendEnable;
        key.srcBlend = BlendFactor::SrcAlpha;
        key.dstBlend = BlendFactor::OneMinusSrcAlpha;
        key.depthFunc = state.depthFunc;
        key.fillMode = state.fillMode;
        key.depthBiasConstant = state.depthBiasConstant;
        key.depthBiasSlope = state.depthBiasSlope;
        if (fragmentShaderOverride)
        {
            key.fragmentShaderName = fragmentShaderOverride;
        }

        // 先按后端上限钳制，再量化。macOS 的 GL 与 Metal 上 maxLineWidth 是 1.0，
        // 于是所有线宽塌缩成一条管线——这正是期望行为：真正需要粗线的调用方
        // 必须自己三角化（Capabilities::maxLineWidth 就是为此暴露的）。
        const float maxWidth = caps.maxLineWidth > 0.0f ? caps.maxLineWidth : 1.0f;
        float clamped = lineWidth > 0.0f ? lineWidth : 1.0f;
        clamped = (std::min)(clamped, maxWidth);
        const float quantized =
            (std::max)(kLineWidthQuantum, std::round(clamped / kLineWidthQuantum) * kLineWidthQuantum);
        key.lineWidth = (std::min)(quantized, maxWidth);

        return createPipelineFromKey(key);
    }

    RHI::PipelineHandle Runtime::rhiPipeline(uint16_t index)
    {
        if (index == 0 || index >= pipelines.size())
        {
            return {};
        }
        return pipelines[index];
    }

    uint16_t Runtime::pipelineWithFormats(uint16_t index, RHI::Format colorFormat, RHI::Format depthFormat)
    {
        if (index == 0 || index >= pipelineKeys.size())
        {
            return index;
        }
        const PipelineKey& key = pipelineKeys[index];
        if (key.colorFormat == colorFormat && key.depthFormat == depthFormat)
        {
            return index;
        }
        // 只改附件格式，其余状态逐个沿用：这正是「同一条管线换目标」的语义。
        PipelineKey variant = key;
        variant.colorFormat = colorFormat;
        variant.depthFormat = depthFormat;
        return createPipelineFromKey(variant);
    }

    bool Runtime::pipelineNeedsLighting3D(uint16_t index) const
    {
        if (index == 0 || index >= pipelineNeedsLighting.size())
        {
            return false;
        }
        return pipelineNeedsLighting[index] != 0;
    }

    bool Runtime::ensureLighting3DResources()
    {
        if (lightingUbo.valid() && neutralLightingBindGroup.valid())
        {
            return true;
        }
        if (!device)
        {
            return false;
        }

        if (!lightingUbo.valid())
        {
            RHI::BufferDesc bufferDesc{};
            // 槽 0 保留给中性光照；槽 1..kFrameUniformMaxFrames 帧轮转。
            // 轮转的理由：本帧写第 N 槽时 GPU 可能还在读之前的槽——
            // 单缓冲直写在 Metal 的 3 帧 in flight 下会踩到 GPU 正在读的
            // 内存（§4.10）。
            bufferDesc.size = static_cast<uint64_t>(kFrameUniformStride) * (kFrameUniformMaxFrames + 1);
            bufferDesc.usage = RHI::BufferUsage::Uniform | RHI::BufferUsage::TransferDst;
            // 每帧最多写一次 160 字节，用 writeBuffer 即可，不需要持久映射
            bufferDesc.access = RHI::MemoryAccess::GpuOnly;
            bufferDesc.debugName = "RxLighting3DUbo";
            lightingUbo = device->createBuffer(bufferDesc);
            if (!lightingUbo.valid())
            {
                log.error("[rt] 3D lighting UBO creation failed (%u bytes)",
                    kFrameUniformStride * (kFrameUniformMaxFrames + 1));
                return false;
            }

            // 中性光照：白色环境光、强度 1、曝光 1、无方向光、无高光。
            // 配合着色器里「环境项 × 材质 ambient」，3D 网格以材质漫反射色
            // 平铺（bindCommandState 在关闭光照时把 ambient 设为漫反射色）。
            FrameUniforms neutral{};
            neutral.lighting.ambientColor[0] = 1.0f;
            neutral.lighting.ambientColor[1] = 1.0f;
            neutral.lighting.ambientColor[2] = 1.0f;
            neutral.lighting.ambientEnabled = 1;
            neutral.lighting.ambientIntensity = 1.0f;
            neutral.lighting.specularEnabled = 0;
            neutral.lighting.specularIntensity = 1.0f;
            neutral.lighting.minBrightness = 0.0f;
            neutral.lighting.exposure = 1.0f;
            neutral.lighting.shininess = 32.0f;  // 与网格材质默认值一致：倍率 1
            if (device->writeBuffer(lightingUbo, 0, &neutral, kFrameUniformBytes) != RHI::RhiResult::Ok)
            {
                log.warn("[rt] 3D neutral lighting upload failed; disabled-lighting output may be undefined");
            }
        }

        if (!neutralLightingBindGroup.valid())
        {
            RHI::BufferBinding neutralBinding{};
            neutralBinding.set = 0;
            neutralBinding.binding = kFrameUniformBinding;
            neutralBinding.buffer = lightingUbo;
            neutralBinding.offset = 0;  // 槽 0：中性光照，永不覆写
            neutralBinding.size = kFrameUniformBytes;

            RHI::BindGroupDesc neutralGroupDesc{};
            neutralGroupDesc.buffers = &neutralBinding;
            neutralGroupDesc.bufferCount = 1;
            neutralGroupDesc.debugName = "RxLighting3DNeutral";
            neutralLightingBindGroup = device->createBindGroup(neutralGroupDesc);
            if (!neutralLightingBindGroup.valid())
            {
                log.error("[rt] 3D neutral lighting bind group creation failed");
                return false;
            }
        }

        log.info("[rt] 3D lighting uniforms ready: %u bytes at (set=0, binding=%u)",
            kFrameUniformBytes,
            kFrameUniformBinding);
        return true;
    }

    void Runtime::uploadLighting3D(const FrameUniforms& uniforms)
    {
        if (!ensureLighting3DResources())
        {
            return;
        }
        // 帧槽轮转：本帧写第 N 槽，GPU 可能还在读之前的槽——这正是
        // 轮转的目的（§4.10 单缓冲直写会踩 GPU 正在读的内存）。
        // 槽 0 保留给中性光照；轮转槽为 1..kFrameUniformMaxFrames。
        // 槽推进以 Runtime 的帧为粒度（同一 Runtime 同时只有一个活动帧，
        // 见 frameSession）。
        const uint32_t slot = lightingFrameSlot % kFrameUniformMaxFrames;
        lightingFrameSlot = (slot + 1) % kFrameUniformMaxFrames;
        const uint64_t slotOffset = static_cast<uint64_t>(slot + 1) * kFrameUniformStride;
        // 失败只记日志：丢一帧光照参数导致的是「画面偏暗」，
        // 而中断整帧提交会让窗口闪黑，后者更糟。
        if (device->writeBuffer(lightingUbo, slotOffset, &uniforms, kFrameUniformBytes) != RHI::RhiResult::Ok)
        {
            log.warn("[rt] 3D lighting upload failed, keeping previous frame values");
            return;
        }
        // 绑定组带动态偏移重建：ICommandList::bindBindGroup 不收 offset 参数，
        // 而 bind group 只是绑定的轻量记录（后端在 bindBindGroup 编码期同步
        // 解析成 buffer+offset），本帧编码结束后旧组不再被引用，逐帧重建是安全的。
        RHI::BufferBinding binding{};
        binding.set = 0;
        binding.binding = kFrameUniformBinding;
        binding.buffer = lightingUbo;
        binding.offset = slotOffset;
        binding.size = kFrameUniformBytes;

        RHI::BindGroupDesc groupDesc{};
        groupDesc.buffers = &binding;
        groupDesc.bufferCount = 1;
        groupDesc.debugName = "RxLighting3DBindGroup";
        RHI::BindGroupHandle rotated = device->createBindGroup(groupDesc);
        if (!rotated.valid())
        {
            log.warn("[rt] 3D lighting bind group rotation failed, keeping previous slot");
            return;
        }
        if (lightingBindGroup.valid())
        {
            device->destroyBindGroup(lightingBindGroup);
        }
        lightingBindGroup = rotated;
    }

    uint16_t Runtime::defaultPipeline(DefaultPipeline kind) const
    {
        const auto index = static_cast<size_t>(kind);
        if (index >= static_cast<size_t>(DefaultPipeline::Count))
        {
            return 0;
        }
        return defaults[index];
    }

    bool Runtime::ensureDefaultPipelines()
    {
        using DP = DefaultPipeline;
        using VF = VertexFormat;
        using RS = RenderSpace;
        using PT = PrimitiveTopology;

        struct Entry
        {
            DP kind;
            VF format;
            RS space;
            PT topology;
            const char* label;
            /// 非空则替换按格式选出的默认片段着色器
            const char* fragmentShader;
            /// 非空则覆盖按顶点格式取的深度/填充默认值（见 defaultStateFor）。
            /// 给了默认值，2D 那 18 行就不必各写一个 nullptr。
            const PipelineStateHint* state = nullptr;
        };

        // 3D 的深度/填充/混合组合。提成具名常量而不是内联在表里，
        // 是因为它们表达的是渲染意图，值本身看不出来。
        //
        // 网格：开深度测试 + 写深度，不透明网格不开混合。
        // 面片间的遮挡靠深度缓冲，排序键无解；alpha=1 时关混合不影响颜色。
        static const PipelineStateHint kMesh3DState{
            1, 1, DepthFunc::LessEqual, FillMode::Solid, 0.0f, 0.0f, 0
        };
        // 线框：同上，只是填充模式不同。线框必须是独立管线，见 FillMode。
        // 混合保持开启（与改动前一致）：线框视图下场景不透明度下调时的幽灵观感
        // 由 alpha 混合表达；alpha=1 时开/关混合像素完全一致，故不构成回归。
        static const PipelineStateHint kMesh3DWireState{
            1, 1, DepthFunc::LessEqual, FillMode::Wireframe, 0.0f, 0.0f, 1
        };
        // 网格半透明：开深度测试、不写深度、开混合。
        // - 不写深度：后画的半透明面不能把先画的物体从深度缓冲里剔除
        // - 开混合：同一像素需要按 alpha 叠加，顺序由调用方排序键保证
        static const PipelineStateHint kMesh3DTransparentState{
            1, 0, DepthFunc::LessEqual, FillMode::Solid, 0.0f, 0.0f, 1
        };
        // 选中高亮：LessEqual、不写深度、线框填充。
        // - LessEqual：高亮线就贴在面上，Less 会被自己遮掉
        // - 不写深度：否则后画的网格会被高亮线挡住
        // - Wireframe：顶点是三角形，靠填充模式画出每个面的三条边
        static const PipelineStateHint kHighlight3DState{
            1, 0, DepthFunc::LessEqual, FillMode::Wireframe, 0.0f, 0.0f, 1
        };
        // 变换手柄（gizmo）：开深度测试、不写深度、实心 + 深度偏移 1/1。
        // - 不写深度：手柄之间不该互相遮挡，前后关系由提交顺序决定
        // - 深度偏移：手柄常常与网格表面共面，LessEqual 也压不住 z-fighting，
        //   靠 polygon offset 把手柄整体往观察者方向推一格（宿主原来就是
        //   glEnable(GL_POLYGON_OFFSET_FILL) + glPolygonOffset(1, 1)）
        static const PipelineStateHint kGizmo3DState{
            1, 0, DepthFunc::LessEqual, FillMode::Solid, 1.0f, 1.0f, 1
        };

        // 与 renderx.h 的 DefaultPipeline 枚举一一对应。
        // 覆盖层统一走 P3C4：缩放时与图元几何一致变换，且支持半透明。
        // 注意：渲染侧（RenderSceneBuilder / buildSceneEnvCommands）把所有线段展开为
        // GL_LINES 对（而非 GL_LINE_STRIP），这里预热管线必须用 PT::Lines 才会命中缓存。
        static const Entry kEntries[] = {
            { DP::WorldLine, VF::P3C3, RS::World, PT::Lines, "WorldLine", nullptr },
            { DP::WorldTri, VF::P3C3, RS::World, PT::Triangles, "WorldTri", nullptr },
            { DP::WorldPoint, VF::P3C3, RS::World, PT::Points, "WorldPoint", nullptr },
            { DP::ScreenLine, VF::P3C3, RS::Screen, PT::Lines, "ScreenLine", nullptr },
            { DP::ScreenTri, VF::P3C3, RS::Screen, PT::Triangles, "ScreenTri", nullptr },
            { DP::ScreenPoint, VF::P3C3, RS::Screen, PT::Points, "ScreenPoint", nullptr },
            { DP::ScreenTextured, VF::P2T2C4, RS::Screen, PT::Triangles, "ScreenTextured", nullptr },
            { DP::WorldLine4, VF::P3C4, RS::World, PT::Lines, "WorldLine4", nullptr },
            { DP::WorldTri4, VF::P3C4, RS::World, PT::Triangles, "WorldTri4", nullptr },
            { DP::WorldPoint4, VF::P3C4, RS::World, PT::Points, "WorldPoint4", nullptr },
            { DP::ScreenLine4, VF::P3C4, RS::Screen, PT::Lines, "ScreenLine4", nullptr },
            { DP::ScreenTri4, VF::P3C4, RS::Screen, PT::Triangles, "ScreenTri4", nullptr },
            { DP::ScreenPoint4, VF::P3C4, RS::Screen, PT::Points, "ScreenPoint4", nullptr },
            // 世界锚定 + 屏幕定尺寸（见 renderx.h RenderSpace::WorldPinned）
            { DP::WorldPinnedLine, VF::P3O2C4, RS::WorldPinned, PT::Lines, "WorldPinnedLine", nullptr },
            { DP::WorldPinnedTri, VF::P3O2C4, RS::WorldPinned, PT::Triangles, "WorldPinnedTri", nullptr },
            // 字形：与 ScreenTextured 同格式同空间同拓扑，只有片元不同，
            // 因此必须显式指定片段着色器，否则两者会命中同一条缓存管线。
            { DP::ScreenGlyph, VF::P2T2C4, RS::Screen, PT::Triangles, "ScreenGlyph", "screen_glyph_p2t2c4.frag" },
            // 世界空间贴图（位图图元）：顶点是世界坐标，随视图平移/缩放变换。
            // 片元与 ScreenTextured 相同，但空间不同，因此是独立的一条。
            { DP::WorldTextured, VF::P3T2C4, RS::World, PT::Triangles, "WorldTextured", nullptr },
            // 世界空间字形（文字图元）：与 WorldTextured 同格式同空间同拓扑，
            // 只有片元不同（距离场而非 RGBA），因此同样必须显式指定片段着色器。
            { DP::WorldGlyphSdf, VF::P3T2C4, RS::World, PT::Triangles, "WorldGlyphSdf", "world_glyph_sdf_p3t2c4.frag" },
            // 选中虚线：与 WorldTextured 同格式同空间同拓扑，只有片元不同，
            // 因此同样必须显式指定片段着色器，否则会命中同一条缓存管线。
            { DP::WorldDash, VF::P3T2C4, RS::World, PT::Triangles, "WorldDash", "world_dash_p3t2c4.frag" },
            // ---- 3D ----
            // 网格图元：位置 + 法线，顶点已是世界坐标，光照在 DLL 内算
            // （mesh_3d_p3n3.frag 读 FrameUniforms 的三光源 + 材质段）。
            { DP::Mesh3D, VF::P3N3, RS::World, PT::Triangles, "Mesh3D", nullptr, &kMesh3DState },
            { DP::Mesh3DWire, VF::P3N3, RS::World, PT::Triangles, "Mesh3DWire", nullptr, &kMesh3DWireState },
            // 选中高亮：复用 2D 的 P3C4 世界着色器，几何是三角形而非线段——
            // 靠 Wireframe 填充画出每个面的三条边。改用 LineStrip 会在相邻三角形
            // 之间连出多余斜线，这是宿主原 glPolygonMode(GL_LINE) 的等价迁移。
            { DP::Highlight3D, VF::P3C4, RS::World, PT::Triangles, "Highlight3D", nullptr, &kHighlight3DState },
            // 变换手柄：同样复用 P3C4 世界着色器，全部三角形（线段也billboard成
            // 四边形，因为 macOS 的 maxLineWidth 是 1.0）。与 Highlight3D 同格式
            // 同拓扑，靠 fillMode + 深度偏移区分成两条管线。
            { DP::Gizmo3D, VF::P3C4, RS::World, PT::Triangles, "Gizmo3D", nullptr, &kGizmo3DState },
            // 半透明网格：与 Mesh3D 同格式同空间同拓扑，只有混合与深度写入不同，
            // 靠状态差异区分成两条管线。
            { DP::Mesh3DTransparent, VF::P3N3, RS::World, PT::Triangles, "Mesh3DTransparent",
                nullptr, &kMesh3DTransparentState },
        };
        static_assert(sizeof(kEntries) / sizeof(kEntries[0]) == static_cast<size_t>(DP::Count),
            "The built-in pipeline table must cover every DefaultPipeline value");

        const auto batchStart = std::chrono::steady_clock::now();
        uint32_t ready = 0;
        for (const Entry& entry : kEntries)
        {
            // 预热此刻还没有 Surface，深度格式按 Unknown 建：3D 管线首次画到
            // enableDepth 的表面时，Session 会经 pipelineWithFormats 补建
            // D32Float 深度变体（与离屏颜色格式变体同一条按需路径）。
            const uint16_t index = resolvePipeline(entry.format,
                entry.space,
                entry.topology,
                defaultColorFormat(),
                RHI::Format::Unknown,
                1.0f,
                entry.fragmentShader,
                entry.state);
            defaults[static_cast<size_t>(entry.kind)] = index;
            if (index != 0)
            {
                ready += 1;
            }
            else
            {
                log.error("[rt] built-in pipeline %s creation failed", entry.label);
            }
        }

        // 启动只留一行汇总：单条 "pipeline created" 已降到 Debug，
        // 这里按「相同 color/depth 格式合并计数」报告本批次的真实结果。
        // 失败仍由循环里的 log.error 单独输出，不并入汇总。
        struct FormatBucket
        {
            RHI::Format color;
            RHI::Format depth;
            uint32_t count;
        };
        FormatBucket buckets[static_cast<size_t>(DP::Count)]{};
        size_t bucketCount = 0;
        for (size_t i = 0; i < static_cast<size_t>(DP::Count); ++i)
        {
            const uint16_t index = defaults[i];
            if (index == 0 || index >= pipelineKeys.size())
            {
                continue;
            }
            const PipelineKey& key = pipelineKeys[index];
            size_t slot = 0;
            while (slot < bucketCount &&
                !(buckets[slot].color == key.colorFormat && buckets[slot].depth == key.depthFormat))
            {
                ++slot;
            }
            if (slot == bucketCount)
            {
                buckets[bucketCount++] = { key.colorFormat, key.depthFormat, 0 };
            }
            buckets[slot].count += 1;
        }
        std::string formats;
        char line[96];
        for (size_t i = 0; i < bucketCount; ++i)
        {
            std::snprintf(line,
                sizeof(line),
                "%scolorFmt=%d depthFmt=%d: %u",
                i == 0 ? "" : ", ",
                static_cast<int>(buckets[i].color),
                static_cast<int>(buckets[i].depth),
                buckets[i].count);
            formats += line;
        }
        const double elapsedMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - batchStart).count();
        log.info("[rt] built-in pipelines ready: %u/%u in %.1f ms (%s; embedded shaders: %u)",
            ready,
            static_cast<uint32_t>(DP::Count),
            elapsedMs,
            formats.empty() ? "none" : formats.c_str(),
            shader::count());
        return ready == static_cast<uint32_t>(DP::Count);
    }

    // ==================== Runtime：表面 ====================

    SurfaceHandle Runtime::createSurface(const SurfaceDesc& desc)
    {
        if (!device)
        {
            return SurfaceHandle::Invalid;
        }
        if (desc.width == 0 || desc.height == 0)
        {
            log.error("[rt] rxSurfaceCreate: dimensions are 0");
            return SurfaceHandle::Invalid;
        }

        RHI::SurfaceDesc rhiDesc{};
        switch (desc.windowKind)
        {
        case NativeWindowKind::None:
            // 无原生窗口：只有 Null 后端能接受（单测/无头）。
            // GL/Metal/Vulkan 的 createSurface 会自行拒绝并报错。
            rhiDesc.window.kind = RHI::NativeWindow::Kind::None;
            break;
        case NativeWindowKind::Win32Hwnd:
            rhiDesc.window.kind = RHI::NativeWindow::Kind::Win32Hwnd;
            break;
        case NativeWindowKind::CocoaNsView:
            rhiDesc.window.kind = RHI::NativeWindow::Kind::CocoaNsView;
            break;
        case NativeWindowKind::XlibWindow:
            rhiDesc.window.kind = RHI::NativeWindow::Kind::XlibWindow;
            break;
        case NativeWindowKind::WaylandSurface:
            rhiDesc.window.kind = RHI::NativeWindow::Kind::WaylandSurface;
            break;
        case NativeWindowKind::ForeignGlContext:
            rhiDesc.window.kind = RHI::NativeWindow::Kind::ForeignGlContext;
            break;
        }
        rhiDesc.window.handleA = desc.handleA;
        rhiDesc.window.handleB = desc.handleB;
        rhiDesc.initialExtent = { desc.width, desc.height };
        rhiDesc.presentMode = desc.presentMode == PresentMode::Immediate
            ? RHI::PresentMode::Immediate
            : (desc.presentMode == PresentMode::Mailbox ? RHI::PresentMode::Mailbox : RHI::PresentMode::Fifo);
        rhiDesc.depthFormat = desc.enableDepth ? RHI::Format::D32Float : RHI::Format::Unknown;
        // 采样数以 Runtime 为准：Metal 的管线对象共享，同 Runtime 内的附件
        // 采样数必须与管线一致，否则校验层拒绝整帧绘制。
        if (desc.sampleCount > 1 && desc.sampleCount != sampleCount)
        {
            log.warn("[rt] rxSurfaceCreate: requested sampleCount=%u but runtime uses %u; using %u",
                desc.sampleCount,
                sampleCount,
                sampleCount);
        }
        rhiDesc.sampleCount = sampleCount;
        rhiDesc.debugName = "RxSurface";

        RHI::ISurface* rhi = device->createSurface(rhiDesc);
        if (!rhi)
        {
            return SurfaceHandle::Invalid;
        }

        auto* surface = new Surface{};
        surface->runtime = this;
        surface->rhi = rhi;
        surface->width = desc.width;
        surface->height = desc.height;
        surface->hasDepth = desc.enableDepth != 0;
        surfaces.push_back(surface);

        return static_cast<SurfaceHandle>(reinterpret_cast<uintptr_t>(surface));
    }

    Surface* Runtime::resolveSurface(SurfaceHandle handle)
    {
        if (handle == SurfaceHandle::Invalid)
        {
            return nullptr;
        }
        auto* candidate = reinterpret_cast<Surface*>(static_cast<uintptr_t>(handle));
        // 必须在自己的列表里找到才认：句柄是裸指针，来自其他 Runtime
        // 或已销毁的表面都必须被拦下，而不是直接解引用。
        for (Surface* surface : surfaces)
        {
            if (surface == candidate)
            {
                return surface;
            }
        }
        log.error(
            "[rt] Surface handle does not belong to this Runtime (destroyed or from another Runtime)");  // Surface
                                                                                                         // 句柄不属于本
                                                                                                         // Runtime
        return nullptr;
    }

    void Runtime::destroySurface(SurfaceHandle handle)
    {
        Surface* surface = resolveSurface(handle);
        if (!surface)
        {
            return;
        }
        if (surface->boundSession)
        {
            log.error(
                "[rt] rxSurfaceDestroy: surface still has bound sessions, destroy sessions first");  // 该表面上仍有 Session
            return;
        }
        device->destroySurface(surface->rhi);
        surfaces.erase(std::remove(surfaces.begin(), surfaces.end(), surface), surfaces.end());
        delete surface;
    }

    RxResult Runtime::resizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height)
    {
        Surface* surface = resolveSurface(handle);
        if (!surface)
        {
            return RxResult::ErrorInvalidArgument;
        }
        surface->width = width;
        surface->height = height;
        const RHI::RhiResult result = surface->rhi->resize({ width, height });
        return result == RHI::RhiResult::Ok ? RxResult::Ok : RxResult::ErrorInvalidArgument;
    }
}  // namespace Render::RT::detail