/**
 * @file main.cpp
 * @brief Renderx 数据驱动 / 增量渲染 / 多窗口最小示例
 *
 * 运行：RenderxExampleDataDrivenMultiWindow
 *
 * 本示例使用 Null 后端，不需要 GPU 与窗口系统，因此在 CI / 无头环境也能跑。
 * 它演示宿主接入 Renderx 的三条主线：
 *   1. 数据驱动：只提交顶点字节 + DrawCommand 描述符，DLL 不解释业务语义；
 *   2. 增量渲染：GeometryStore 保存常驻顶点，DrawList 保存常驻命令，
 *      每帧只 upsert 变化的块 / 槽位；
 *   3. 多窗口：一个 Runtime 创建两个 Surface / Session，各自独立相机与视野，
 *      共享同一个设备、几何仓与绘制列表。
 *
 * 真实窗口接入见同目录 README.md：
 *   - OpenGL 宿主把 SurfaceDesc::windowKind 设为 ForeignGlContext，
 *     并在 rxSessionBeginFrame 前保证自己的 GL 上下文 current；
 *   - Metal 宿主把 windowKind 设为 CocoaNsView，handleA 传 NSView*。
 */

#include "render/renderx.h"

#include <cstdio>
#include <cstring>
#include <iterator>

using namespace Render::RT;

namespace
{
    constexpr uint32_t kSegmentCount = 12;
    constexpr uint32_t kVerticesPerSegment = 2;
    constexpr uint32_t kFloatsPerVertex = 6;  // P3C3: x, y, z, r, g, b
    constexpr uint32_t kFloatsPerSegment = kVerticesPerSegment * kFloatsPerVertex;
    constexpr uint32_t kSegmentBytes = kFloatsPerSegment * sizeof(float);
    constexpr uint32_t kMaxSegments = kSegmentCount + 1;  // 预留一个增量添加的槽位
    constexpr uint32_t kFrames = 3;

    static_assert(kSegmentBytes == 48, "P3C3 两顶点线段应为 48 字节");

    struct Window
    {
        const char* name = "";
        SurfaceHandle surface = SurfaceHandle::Invalid;
        SessionHandle session = SessionHandle::Invalid;
        uint32_t width = 0;
        uint32_t height = 0;
        float viewBounds[4] = {};
        float clearColor[4] = {};
    };

    /// 句柄按「先会话、再列表/仓、再表面、最后 Runtime」的顺序释放。
    /// 这是 renderx.h 的销毁契约；违反时 DLL 会拒绝销毁并记录错误。
    struct Context
    {
        RuntimeHandle runtime = RuntimeHandle::Invalid;
        GeometryStoreHandle store = GeometryStoreHandle::Invalid;
        DrawListHandle list = DrawListHandle::Invalid;
        Window windows[2];

        ~Context()
        {
            for (Window& window : windows)
            {
                if (rxValid(window.session))
                {
                    rxSessionDestroy(window.session);
                    window.session = SessionHandle::Invalid;
                }
            }
            if (rxValid(list))
            {
                rxDrawListDestroy(runtime, list);
                list = DrawListHandle::Invalid;
            }
            if (rxValid(store))
            {
                rxGeometryStoreDestroy(runtime, store);
                store = GeometryStoreHandle::Invalid;
            }
            for (Window& window : windows)
            {
                if (rxValid(window.surface))
                {
                    rxSurfaceDestroy(runtime, window.surface);
                    window.surface = SurfaceHandle::Invalid;
                }
            }
            if (rxValid(runtime))
            {
                rxRuntimeDestroy(runtime);
                runtime = RuntimeHandle::Invalid;
            }
        }
    };

    void logCallback(LogLevel level, const char* message, void* /*userData*/)
    {
        const char* tag = "info";
        switch (level)
        {
        case LogLevel::Debug:
            tag = "debug";
            break;
        case LogLevel::Info:
            tag = "info";
            break;
        case LogLevel::Warn:
            tag = "warn";
            break;
        case LogLevel::Error:
            tag = "error";
            break;
        }
        std::printf("[renderx][%s] %s\n", tag, message);
    }

    void makeIdentity(float out[16])
    {
        std::memset(out, 0, sizeof(float) * 16);
        out[0] = 1.0f;
        out[5] = 1.0f;
        out[10] = 1.0f;
        out[15] = 1.0f;
    }

    void makeSegmentVertices(float x, float y0, float y1, const float color[3], float out[kFloatsPerSegment])
    {
        // 顶点 0：线段起点
        out[0] = x;
        out[1] = y0;
        out[2] = 0.0f;
        out[3] = color[0];
        out[4] = color[1];
        out[5] = color[2];

        // 顶点 1：线段终点
        out[6] = x;
        out[7] = y1;
        out[8] = 0.0f;
        out[9] = color[0];
        out[10] = color[1];
        out[11] = color[2];
    }

    void setSegmentAabb(float aabb[4], float x, float y0, float y1)
    {
        // 线段没有面积，包围盒需要给一点厚度，否则剔除会把贴边图元判掉。
        constexpr float kPadding = 0.05f;
        aabb[0] = x - kPadding;
        aabb[1] = y0 - kPadding;
        aabb[2] = x + kPadding;
        aabb[3] = y1 + kPadding;
    }

    DrawCommand makeCommand(const GeometryBlock& block, uint16_t depth, uint16_t sequence)
    {
        DrawCommand command{};
        command.vertexBuffer = block.buffer;
        command.vertexOffset = block.offset;
        command.vertexCount = kVerticesPerSegment;
        command.topology = PrimitiveTopology::Lines;
        command.space = RenderSpace::World;
        command.vertexFormat = VertexFormat::P3C3;
        command.indexType = IndexType::None;
        command.sortKey = rxMakeSortKey(0, 0, depth, sequence);
        return command;
    }

    bool writeSegment(RuntimeHandle runtime,
        GeometryStoreHandle store,
        const GeometryBlock& block,
        float x,
        float y0,
        float y1,
        const float color[3])
    {
        float vertices[kFloatsPerSegment] = {};
        makeSegmentVertices(x, y0, y1, color, vertices);
        const RxResult result = rxGeometryWrite(runtime, store, block.id, 0, kSegmentBytes, vertices);
        if (result != RxResult::Ok)
        {
            std::printf("[fatal] rxGeometryWrite failed (%s)\n", rxResultName(result));
            return false;
        }
        return true;
    }

    bool createWindow(RuntimeHandle runtime, Window& window)
    {
        SurfaceDesc surfaceDesc{};
        // Null 后端没有真实窗口；GL/Metal 宿主在这里填 ForeignGlContext /
        // CocoaNsView，并把 handleA 指向自己的窗口/视图。
        surfaceDesc.windowKind = NativeWindowKind::None;
        surfaceDesc.presentMode = PresentMode::Fifo;
        surfaceDesc.width = window.width;
        surfaceDesc.height = window.height;
        surfaceDesc.enableDepth = 0;
        surfaceDesc.sampleCount = 0;

        window.surface = rxSurfaceCreate(runtime, &surfaceDesc);
        if (!rxValid(window.surface))
        {
            std::printf("[fatal] rxSurfaceCreate failed for %s\n", window.name);
            return false;
        }

        SessionDesc sessionDesc{};
        sessionDesc.runtime = runtime;
        sessionDesc.surface = window.surface;
        std::memcpy(sessionDesc.clearColor, window.clearColor, sizeof(sessionDesc.clearColor));

        window.session = rxSessionCreate(&sessionDesc);
        if (!rxValid(window.session))
        {
            std::printf("[fatal] rxSessionCreate failed for %s\n", window.name);
            return false;
        }

        float identity[16] = {};
        makeIdentity(identity);
        rxSessionSetViewMatrix(window.session, identity);
        return true;
    }

    bool renderWindow(RuntimeHandle runtime,
        const Window& window,
        DrawListHandle list,
        FrameStats& frameStats,
        DrawListStats& listStats)
    {
        RxResult result = rxSessionBeginFrame(window.session);
        if (result != RxResult::Ok)
        {
            std::printf("[fatal] rxSessionBeginFrame(%s) failed (%s)\n", window.name, rxResultName(result));
            return false;
        }

        result = rxSessionSubmitDrawList(window.session, list, window.viewBounds);
        const RxResult endResult = rxSessionEndFrame(window.session);
        if (result != RxResult::Ok)
        {
            std::printf("[fatal] rxSessionSubmitDrawList(%s) failed (%s)\n", window.name, rxResultName(result));
            return false;
        }
        if (endResult != RxResult::Ok)
        {
            std::printf("[fatal] rxSessionEndFrame(%s) failed (%s)\n", window.name, rxResultName(endResult));
            return false;
        }

        frameStats = FrameStats{};
        listStats = DrawListStats{};
        if (rxSessionGetStats(window.session, &frameStats) != RxResult::Ok ||
            rxDrawListGetStats(runtime, list, &listStats) != RxResult::Ok)
        {
            std::printf("[fatal] stats query failed for %s\n", window.name);
            return false;
        }
        return true;
    }

    void printWindowStats(const Window& window, const FrameStats& frameStats, const DrawListStats& listStats)
    {
        const double mergeRate = listStats.visibleCount > 0
            ? 100.0 * (1.0 - static_cast<double>(listStats.drawCallCount) / static_cast<double>(listStats.visibleCount))
            : 0.0;
        std::printf("  %-9s entries=%u visible=%u draws=%u culled=%u merged=%u upload=%llu B sort=%u merge=%.1f%%\n",
            window.name,
            listStats.entryCount,
            listStats.visibleCount,
            listStats.drawCallCount,
            frameStats.culledCommandCount,
            frameStats.mergedDrawCount,
            static_cast<unsigned long long>(frameStats.geometryUploadBytes),
            listStats.sortCount,
            mergeRate);
    }

    bool allocateSegment(RuntimeHandle runtime,
        GeometryStoreHandle store,
        DrawListHandle list,
        uint32_t slot,
        float x,
        float y0,
        float y1,
        const float color[3],
        GeometryBlock& block,
        DrawCommand& command,
        float aabb[4])
    {
        block = GeometryBlock{};
        const RxResult allocResult = rxGeometryAlloc(runtime, store, kSegmentBytes, &block);
        // 正数结果不是失败：分配成功，只是底层缓冲扩容了。公共句柄数值不变，
        // 已发出的 GeometryBlock::buffer 无需逐个刷新。
        if (allocResult != RxResult::Ok && allocResult != RxResult::ErrorGeometryStoreGrown)
        {
            std::printf("[fatal] rxGeometryAlloc failed (%s)\n", rxResultName(allocResult));
            return false;
        }

        if (!writeSegment(runtime, store, block, x, y0, y1, color))
        {
            return false;
        }

        command = makeCommand(block, static_cast<uint16_t>(slot), static_cast<uint16_t>(slot));
        setSegmentAabb(aabb, x, y0, y1);
        const RxResult upsertResult = rxDrawListUpsert(runtime, list, slot, &command, aabb);
        if (upsertResult != RxResult::Ok)
        {
            std::printf("[fatal] rxDrawListUpsert failed (%s)\n", rxResultName(upsertResult));
            return false;
        }
        return true;
    }
}  // namespace

int main()
{
    Context context;

    // ---------- Runtime：一个设备 + 全部共享资源 ----------
    RuntimeDesc runtimeDesc{};
    runtimeDesc.abiVersion = RENDERX_ABI_VERSION;  // 必填，版本不匹配直接失败
    runtimeDesc.backend = Backend::Null;           // 无头演示；真实宿主用 OpenGL / Metal
    runtimeDesc.transientBufferBytes = 4ull * 1024 * 1024;
    runtimeDesc.applicationName = "RenderxDataDrivenMultiWindow";
    runtimeDesc.logCallback = &logCallback;

    context.runtime = rxRuntimeCreate(&runtimeDesc);
    if (!rxValid(context.runtime))
    {
        std::printf("[fatal] rxRuntimeCreate failed\n");
        return 1;
    }

    // ---------- 两个窗口：同一 Runtime，两个 Surface / Session ----------
    context.windows[0].name = "window-A";
    context.windows[0].width = 960;
    context.windows[0].height = 540;
    context.windows[0].viewBounds[0] = -1.0f;
    context.windows[0].viewBounds[1] = -1.0f;
    context.windows[0].viewBounds[2] = static_cast<float>(kSegmentCount) + 1.5f;
    context.windows[0].viewBounds[3] = 2.0f;
    context.windows[0].clearColor[0] = 0.08f;
    context.windows[0].clearColor[1] = 0.09f;
    context.windows[0].clearColor[2] = 0.11f;
    context.windows[0].clearColor[3] = 1.0f;

    context.windows[1].name = "window-B";
    context.windows[1].width = 640;
    context.windows[1].height = 360;
    context.windows[1].viewBounds[0] = -1.0f;
    context.windows[1].viewBounds[1] = -1.0f;
    context.windows[1].viewBounds[2] = 6.5f;  // 只看前 7 条，演示按视口剔除
    context.windows[1].viewBounds[3] = 2.0f;
    context.windows[1].clearColor[0] = 0.11f;
    context.windows[1].clearColor[1] = 0.08f;
    context.windows[1].clearColor[2] = 0.08f;
    context.windows[1].clearColor[3] = 1.0f;

    for (Window& window : context.windows)
    {
        if (!createWindow(context.runtime, window))
        {
            return 1;
        }
    }

    // ---------- 几何仓：顶点常驻显存，按块增量写入 ----------
    GeometryStoreDesc storeDesc{};
    storeDesc.initialBytes = 64 * 1024;
    storeDesc.maxBytes = 1024 * 1024;
    // 必须能整除顶点步长，否则块之间会出现空隙，DrawList 的合批会失效。
    storeDesc.granularity = 8;
    storeDesc.forIndices = 0;
    context.store = rxGeometryStoreCreate(context.runtime, &storeDesc);
    if (!rxValid(context.store))
    {
        std::printf("[fatal] rxGeometryStoreCreate failed\n");
        return 1;
    }

    // ---------- 绘制列表：命令常驻 DLL，只 upsert 变化的槽位 ----------
    DrawListDesc listDesc{};
    listDesc.initialCapacity = kMaxSegments;
    listDesc.enableMerging = 1;
    listDesc.enableCulling = 1;
    context.list = rxDrawListCreate(context.runtime, &listDesc);
    if (!rxValid(context.list))
    {
        std::printf("[fatal] rxDrawListCreate failed\n");
        return 1;
    }

    GeometryBlock blocks[kMaxSegments] = {};
    DrawCommand commands[kMaxSegments] = {};
    float aabbs[kMaxSegments * 4] = {};
    const float color[3] = { 0.95f, 0.55f, 0.20f };

    for (uint32_t i = 0; i < kSegmentCount; ++i)
    {
        if (!allocateSegment(context.runtime, context.store, context.list, i, static_cast<float>(i), 0.0f, 1.0f,
                color, blocks[i], commands[i], &aabbs[i * 4]))
        {
            return 1;
        }
    }

    // 建场景阶段批量写完后主动刷一次；之后每帧的脏区由 SubmitDrawList 自动刷。
    if (rxGeometryFlush(context.runtime, context.store) != RxResult::Ok)
    {
        std::printf("[fatal] rxGeometryFlush failed\n");
        return 1;
    }

    GeometryStoreStats storeStats{};
    DrawListStats listStats{};
    rxGeometryStoreGetStats(context.runtime, context.store, &storeStats);
    rxDrawListGetStats(context.runtime, context.list, &listStats);
    std::printf("[setup] backend=%s runtime=%llu surfaces=%u sessions=%u\n",
        rxBackendName(Backend::Null),
        static_cast<unsigned long long>(context.runtime),
        static_cast<unsigned>(std::size(context.windows)),
        static_cast<unsigned>(std::size(context.windows)));
    std::printf("[setup] store: blocks=%u used=%llu B capacity=%llu B\n",
        storeStats.blockCount,
        static_cast<unsigned long long>(storeStats.usedBytes),
        static_cast<unsigned long long>(storeStats.capacityBytes));
    std::printf("[setup] drawlist: entries=%u (GeometryStore + DrawList 建好后，每帧只改变化部分)\n\n",
        listStats.entryCount);

    uint32_t failures = 0;
    const auto expect = [&failures](bool condition, const char* what) {
        std::printf("  [check] %-58s %s\n", what, condition ? "ok" : "FAILED");
        if (!condition)
        {
            failures += 1;
        }
    };

    for (uint32_t frame = 0; frame < kFrames; ++frame)
    {
        if (frame == 1)
        {
            // 增量修改：只重写第 2 条线段的顶点，并更新它的 AABB。
            // 其余 11 条命令与顶点都不动。
            constexpr uint32_t slot = 2;
            const float newX = 2.25f;
            if (!writeSegment(context.runtime, context.store, blocks[slot], newX, 0.0f, 1.0f, color))
            {
                return 1;
            }
            setSegmentAabb(&aabbs[slot * 4], newX, 0.0f, 1.0f);
            if (rxDrawListUpsert(context.runtime, context.list, slot, &commands[slot], &aabbs[slot * 4]) !=
                RxResult::Ok)
            {
                std::printf("[fatal] rxDrawListUpsert (update) failed\n");
                return 1;
            }

            GeometryStoreStats pending{};
            rxGeometryStoreGetStats(context.runtime, context.store, &pending);
            std::printf("[frame %u] edit segment #%u -> pending dirty=%llu B (尚未上传)\n",
                frame, slot, static_cast<unsigned long long>(pending.dirtyBytesThisFrame));
        }
        else if (frame == 2)
        {
            // 增量添加：新分配一块几何 + 新占一个绘制槽位。
            // 列表容量不足时会自动增长，调用方不必重建整个列表。
            constexpr uint32_t slot = kSegmentCount;
            if (!allocateSegment(context.runtime, context.store, context.list, slot,
                    static_cast<float>(slot), 0.0f, 1.0f, color, blocks[slot], commands[slot], &aabbs[slot * 4]))
            {
                return 1;
            }
            std::printf("[frame %u] add segment #%u (new GeometryBlock + new DrawList slot)\n", frame, slot);
        }

        std::printf("[frame %u]\n", frame);
        FrameStats frameStatsA{};
        FrameStats frameStatsB{};
        DrawListStats listStatsA{};
        DrawListStats listStatsB{};

        if (!renderWindow(context.runtime, context.windows[0], context.list, frameStatsA, listStatsA) ||
            !renderWindow(context.runtime, context.windows[1], context.list, frameStatsB, listStatsB))
        {
            return 1;
        }

        printWindowStats(context.windows[0], frameStatsA, listStatsA);
        printWindowStats(context.windows[1], frameStatsB, listStatsB);

        const uint32_t expectedEntries = frame == 2 ? kSegmentCount + 1 : kSegmentCount;
        const uint32_t expectedVisibleA = expectedEntries;
        const uint32_t expectedVisibleB = 7;

        expect(listStatsA.entryCount == expectedEntries, "window-A entry count follows the incremental add");
        expect(listStatsB.entryCount == expectedEntries, "window-B sees the same DrawList contents");
        expect(listStatsA.visibleCount == expectedVisibleA, "window-A view covers every segment");
        expect(listStatsB.visibleCount == expectedVisibleB, "window-B culls segments outside its view");
        expect(listStatsA.drawCallCount <= listStatsA.visibleCount, "window-A merged draws <= visible entries");
        expect(listStatsB.drawCallCount <= listStatsB.visibleCount, "window-B merged draws <= visible entries");

        if (frame == 0)
        {
            expect(frameStatsA.geometryUploadBytes == 0, "frame 0: initial upload already flushed");
            expect(listStatsA.sortCount == 1, "frame 0: first resolve sorts once");
        }
        else if (frame == 1)
        {
            expect(frameStatsA.geometryUploadBytes == kSegmentBytes,
                "frame 1: only the edited block is uploaded");
            expect(frameStatsB.geometryUploadBytes == 0,
                "frame 1: shared store is already flushed by window-A");
            expect(listStatsA.sortCount == 1, "frame 1: AABB-only update does not re-sort");
        }
        else
        {
            expect(frameStatsA.geometryUploadBytes == kSegmentBytes,
                "frame 2: only the added block is uploaded");
            expect(frameStatsB.geometryUploadBytes == 0,
                "frame 2: shared store is already flushed by window-A");
            expect(listStatsA.sortCount == 2, "frame 2: new entry triggers exactly one re-sort");
        }
        std::printf("\n");
    }

    // ---------- 汇总 ----------
    rxDrawListGetStats(context.runtime, context.list, &listStats);
    rxGeometryStoreGetStats(context.runtime, context.store, &storeStats);
    std::printf("[summary] entries=%u storeUsed=%llu B storeCapacity=%llu B failures=%u\n",
        listStats.entryCount,
        static_cast<unsigned long long>(storeStats.usedBytes),
        static_cast<unsigned long long>(storeStats.capacityBytes),
        failures);
    std::printf("[summary] %s\n", failures == 0 ? "all checks passed" : "some checks failed");
    return failures == 0 ? 0 : 1;
}
