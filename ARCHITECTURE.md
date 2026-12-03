# Renderx 框架说明

> 本文描述 Renderx 的**分层、对象模型、数据流与约束**，面向宿主集成与后续维护。
> 公共 ABI 以 `include/render/renderx.h` 为准；逐函数说明见 `README.md`。
> 当前 ABI：5.6。

---

## 1. 定位与职责边界

Renderx 是一个**数据驱动**的 2D/3D 渲染 DLL：

- 输入：顶点字节流 + `DrawCommand` 描述符（缓冲、顶点数、拓扑、排序键、材质、纹理、渲染空间）。
- 输出：按 `sortKey` 排序、剔除、合批后的 GPU 绘制命令。
- 不承担业务语义：几何离散化、场景图、图元类型、图层、选择集、捕捉、单位制、拾取、文本排版、文件 IO 全部在宿主侧。

这条边界决定了公共头里没有 `Entity`、`Primitive`、`Layer` 之类的类型；宿主提交什么，DLL 就画什么。

三档 `RenderSpace` 是渲染策略的一部分，不是业务语义：

| 空间 | 跟随平移 | 跟随缩放 | 典型用途 |
|------|----------|----------|----------|
| `World` | 是 | 是 | 常规图元、3D 网格、世界空间贴图 |
| `Screen` | 否 | 否 | HUD、标尺、屏幕角标 |
| `WorldPinned` | 是 | 否 | 场景内定尺寸标记：箭头、符号、标注框 |

---

## 2. 分层与目录

### 2.1 分层图

```text
┌──────────────────────────────────────────────────────────────┐
│ 宿主：CAD / CAM / UI（业务语义、场景图、拾取、文本排版）        │
├──────────────────────────────────────────────────────────────┤
│ 可选适配层：RenderBridge / RenderAbstraction                  │
│   - 隔离 rx* C ABI 与 UI 编译单元                             │
│   - 生命周期、共享 Metal Runtime、视口创建/销毁               │
├──────────────────────────────────────────────────────────────┤
│ 公共 ABI：include/render/renderx.h（唯一公共头）              │
│   - 全 POD、零 STL、句柄 enum class : uint64_t                │
├──────────────────────────────────────────────────────────────┤
│ RT 层：src/rt                                                │
│   Runtime（设备 + 共享资源）                                  │
│   Surface（窗口）× N                                        │
│   Session（视口/相机/提交）× N                              │
│   GeometryStore / DrawList（增量） / Font（图集）             │
├──────────────────────────────────────────────────────────────┤
│ RHI 层：src/rhi                                              │
│   IGpuDevice / ISurface / ICommandList / 资源池               │
│   后端：Null / OpenGL / Metal（Apple）                        │
├──────────────────────────────────────────────────────────────┤
│ 平台胶水：src/platform（GL 函数加载）                         │
└──────────────────────────────────────────────────────────────┘
```

### 2.2 目录职责

| 目录 | 职责 | 说明 |
|------|------|------|
| `include/render/` | 公共 ABI | 只有 `renderx.h`；修改即改 ABI，必须同步 `RENDERX_ABI_VERSION` |
| `src/c_api/` | ABI 导出 | `rxCApi.cpp`：参数校验、句柄解析、错误码翻译；不含渲染逻辑 |
| `src/rt/` | 运行时 | `rxRuntime.cpp`、`rxSession.cpp`、`rxIncremental.cpp`、`rxFont.cpp` |
| `src/rhi/` | 后端中立接口 | `rhiGpuDevice.h` / `rhiSurface.h` / `rhiCommandList.h` / `rhiCore.h` |
| `src/rhi/null/` | 无操作后端 | 完整语义实现，用于单测、基准、无头环境 |
| `src/rhi/gl/` | OpenGL 后端 | 只接受宿主自管上下文（`ForeignGlContext`） |
| `src/rhi/metal/` | Metal 后端 | 仅 Apple 平台编译 |
| `src/platform/` | 平台胶水 | `glLoader`：WGL/GLX/EGL 函数解析 |
| `src/core/` | 纯数据结构 | `Arena` / `SlotMap` / `Mat4`，无后端依赖 |
| `src/shader/` | Shader 源与内嵌 | 构建期编入二进制，运行期零文件 IO |
| `src/res/` | 运行期资源 | 默认字体 TTF（不参与构建复制/安装） |
| `Examples/` | 示例 | `DataDrivenMultiWindow`：数据驱动 + 增量 + 多窗口 |
| `Test/` | 测试 | `RenderxTests` / `RenderxGLTests` / `RenderxMetalTests` |

### 2.3 依赖方向

```text
c_api → rt → rhi → platform
             ↘ core（纯数据结构，叶子）
```

- `rt` 不直接调用某个后端；只通过 `rhi` 接口。
- `rhi` 不依赖 `rt`；后端之间不互相依赖。
- `core` 不依赖任何渲染层。
- `Examples` / `Test` 只通过公共头或内部源文件参与构建，不反向被库依赖。

---

## 3. 对象模型与生命周期

### 3.1 三个核心对象

| 对象 | 粒度 | 拥有什么 | 数量关系 |
|------|------|----------|----------|
| `Runtime` | 进程/设备 | GPU 设备、管线缓存、缓冲/纹理/材质、字体、几何仓、绘制列表、瞬态环、光照 UBO | 1 个设备 |
| `Surface` | 窗口 | 交换链/默认帧缓冲、尺寸、深度附件、MSAA 设置 | 1 个 Runtime 下 N 个 |
| `Session` | 视口 | 相机矩阵、模型矩阵、清屏色、光照参数、离屏目标、帧统计 | 1 个 Surface 绑定 1 个 |

多窗口的正确形态：

```text
Runtime（1 设备 + 共享资源）
  ├─ Surface A ── Session A（窗口 A 的视口）
  ├─ Surface B ── Session B（窗口 B 的视口）
  └─ Surface C ── Session C（窗口 C 的视口）
```

### 3.2 销毁顺序

```text
Session → Surface → Runtime
```

- `rxSurfaceDestroy` 在 Surface 仍绑定 Session 时会拒绝销毁并记录错误。
- `rxRuntimeDestroy` 在仍有 Session/Surface 时会**拒绝销毁并保持 Runtime 存活**：记录错误后返回，宿主可补上缺失的销毁再重试。不会绕过 `Session::destroy` 强拆、不会作废宿主手里的句柄。销毁顺序固定为 `Session → Surface → Runtime`。
- `GeometryStore` / `DrawList` / `Font` 属于 Runtime，销毁 Runtime 前应显式销毁；示例中的 `Context` 展示了推荐顺序。

### 3.3 共享与隔离

| 资源 | 归属 | 多窗口行为 |
|------|------|------------|
| 设备、管线、材质 | Runtime | 共享 |
| 缓冲、纹理、字体图集 | Runtime | 共享 |
| `GeometryStore`、`DrawList` | Runtime | 共享；同一列表可被多个 Session 提交 |
| 瞬态环 | Runtime | 共享；每个 Session 开帧推进一段（同一 Runtime 同时只有一个活动帧） |
| 光照 UBO | Runtime | 共享 GPU 资源；每个 Session 有自己的 CPU 参数，开帧时上传；关闭光照的 Session 绑定中性槽（白色环境光、曝光 1、无方向光），不会读到其他 Session 留下的参数 |
| 相机、清屏色、离屏目标 | Session | 隔离 |
| 交换链、尺寸、深度附件 | Surface | 隔离 |

---

## 4. 数据驱动提交

### 4.1 三条提交路径

| 路径 | 入口 | 适用数据 | 生命周期 |
|------|------|----------|----------|
| 瞬态 | `rxSessionAllocTransient` + `rxSessionSubmit` | 每帧都变：预览线、橡皮筋、覆盖层 | 仅本帧 |
| 常驻 + 增量 | `GeometryStore` + `DrawList` + `rxSessionSubmitDrawList` | 帧间基本不变：文档几何、场景主体 | 跨帧，只更新变化块/槽位 |
| 离屏 | `rxTextureCreateRenderTarget` + `rxSessionSetRenderTarget` + `rxSessionReadPixelsFromTexture` | 截图、导出、高分辨率 3D | 离屏颜色纹理由调用方创建/销毁；Session 只在未提供深度时自动创建离屏深度纹理（自动深度归 Session，销毁时释放） |

同一帧可以混用：先提交常驻 `DrawList`，再用 `rxSessionSubmit` 提交瞬态覆盖层。两条路径各自排序。

### 4.2 `DrawCommand` 是纯描述符

关键字段：

| 字段 | 含义 | 注意 |
|------|------|------|
| `vertexBuffer` / `vertexOffset` | 顶点缓冲与**字节**偏移 | 可直接填 `GeometryBlock::buffer/offset` 或 `TransientAlloc::buffer/offset` |
| `vertexCount` | 顶点数 | 不是字节数 |
| `indexBuffer` / `indexOffset` / `indexCount` | 索引缓冲与字节偏移 | `indexCount == 0` 表示非索引绘制 |
| `topology` | 点/线/三角形等 | 与管线状态一起决定合批 |
| `space` | `World` / `Screen` / `WorldPinned` | 顶点着色器据此选择变换 |
| `vertexFormat` | `P3C3` / `P3C4` / `P3T2C4` / `P3N3` 等 | 决定步长与可用管线 |
| `sortKey` | 列表/包内全局排序键 | 用 `rxMakeSortKey(layer, transparent, depth, seq)` 构造；排序只在单个 `DrawPacket` / `DrawList` 内，跨提交/跨列表按调用顺序，跨 Session 按 `rxSession*` 调用顺序 |
| `pipelineIndex` | 显式管线；0 表示按默认规则选 | 自定义管线才需要 |
| `materialIndex` | 材质槽；0 表示无材质 | 线宽/颜色等可来自材质 |
| `userData` | 透传字段 | DLL 不解释 |

### 4.3 排序与合批

- `rxSessionSubmit`：对本次 `DrawPacket` 内的命令按 `sortKey` 稳定排序，再逐条提交。
- `rxSessionSubmitDrawList`：`DrawList` 内部维护排序缓存；只有 `sortKey` 变化或新增条目才重排。
- 合批条件：拓扑、管线/材质、顶点格式等状态相同，且顶点区间连续。
- 透明标志在 `sortKey` 里；半透明图元的绘制顺序由调用方通过 `sortKey` 表达。

---

## 5. 增量渲染

### 5.1 `GeometryStore`：顶点常驻显存

```text
rxGeometryAlloc(size)        → GeometryBlock { buffer, id, offset, sizeBytes }
rxGeometryWrite(id, ...)     → 只标记脏区间，不立即上传
rxGeometryFlush / Submit     → 合并脏区间，一次性 writeBuffer
```

- 块内写入按字节偏移；`rxGeometryWrite` 不要求整块重写。
- 脏区间在帧末或 `rxSessionSubmitDrawList` 前合并上传；改 1 万个小块不会变成 1 万次传输。
- 仓扩容时底层 RHI 缓冲会替换，但**公共 `BufferHandle` 数值保持不变**；已发出的 `GeometryBlock::buffer` 不需要刷新。
- `granularity` 必须能整除顶点步长，否则块间出现空隙，合批退化。
- `GeometryStore` 属于 Runtime；跨 Runtime 使用会被句柄校验拒绝。

### 5.2 `DrawList`：命令常驻 DLL

```text
rxDrawListUpsert(slot, command, aabb)  → 新增/更新一个槽位
rxDrawListRemove(slot)                 → 删除
rxDrawListClear()                      → 清空但保留容量
rxSessionSubmitDrawList(list, bounds)  → 刷几何脏区 → 剔除 → 按需排序 → 合批 → 绘制
```

- `slot` 由调用方分配，通常与业务图元 ID 一一对应；槽号应尽量紧凑（0..N-1）。内部按稠密 `std::vector` 存储，**内存是 O(最大槽号)**，上限 `1 << 24`；稀疏高位槽会按最大槽号线性分配。
- `aabb` 是世界空间 `(minX, minY, maxX, maxY)`；传 `nullptr` 表示永不剔除。
- 3D 用 `rxDrawListUpsert3D` + `rxSessionSubmitDrawList3D(frustum)`，包围盒契约是 `RxAabb3` + 六平面视锥。
- 只改 AABB 或顶点范围不会触发重排；只有 `sortKey` 变化或新增条目才重排。
- 同一个 `DrawList` 可以被多个 Session 提交；每次提交的剔除结果独立计算，但 `DrawListStats` 只保留最后一次提交的快照——多 Session 共享列表时读取时机会覆盖。

### 5.3 一帧内的顺序

```text
rxSessionBeginFrame
  ├─ acquireNextImage（GL 在此 makeCurrent）
  ├─ device->beginFrame
  ├─ transient.beginFrame（每个 Session 开帧推进一段；同一 Runtime 同时只有一个活动帧）
  └─ beginRenderPass（clear）
rxSessionSubmitDrawList
  ├─ transient.flush
  ├─ flushGeometryStores（本帧第一次提交时真正上传）
  ├─ resolve：剔除 → 按需排序 → 合批
  └─ recordCommands
rxSessionSubmit
  ├─ transient.flush
  ├─ 按 sortKey 稳定排序
  └─ recordCommands
rxSessionEndFrame
  ├─ endRenderPass
  ├─ device->submitFrame
  └─ surface->present（离屏模式跳过）
```

`rxSessionEndFrame` 是公共 API 的帧收尾；RHI 内部仍区分 `submitFrame` 与 `present`，但当前没有单独的公共 present 函数。

### 5.4 统计口径

| 字段 | 位置 | 含义 |
|------|------|------|
| `geometryUploadBytes` | `FrameStats` | 本帧几何仓实际写 GPU 的字节数；增量是否生效看它 |
| `dirtyBytesThisFrame` | `GeometryStoreStats` | 当前尚未刷写的脏字节数 |
| `visibleCount` | `DrawListStats` | 上次提交通过剔除的条目数 |
| `drawCallCount` | `DrawListStats` | 上次提交合批后实际 draw 数 |
| `sortCount` | `DrawListStats` | 累计排序次数；每帧都涨说明每帧都在改 `sortKey` |
| `culledCommandCount` | `FrameStats` | 本帧被剔除的命令数 |
| `mergedDrawCount` | `FrameStats` | 合批省下的 draw 数 |

多窗口共享几何仓时，脏区在**第一个提交的 Session** 上刷写，因此 `geometryUploadBytes` 会记在它头上；后续窗口为 0。这不是丢数据，而是共享资源的正常表现。

### 5.5 使用约束

- 不要每帧对所有槽位重新 `upsert`；只更新变化的条目。
- 不要每帧改 `sortKey`；排序键是“绘制顺序”的表达，不是动画字段。
- `GeometryStore` 的块不要跨仓混用；`block.id` 只在所属仓内有意义。
- 常驻几何 + 瞬态覆盖层可以同帧混用；两者在各自提交内排序。

---

## 6. 多窗口

### 6.1 形态

- 一个 `Runtime` 对应一个 GPU 设备与全部共享资源。
- 一个 `Surface` 对应一个窗口/交换链。
- 一个 `Session` 对应一个视口，必须绑定一个 `Surface`。
- **一个 Surface 只能绑定一个 Session**；两个 Session 画同一个窗口会互相覆盖，`rxSessionCreate` 会拒绝。
- 单窗口多视口（分屏）当前不支持；需要多个 Surface，或后续扩展多 Session/Surface 能力。

### 6.2 帧循环

```text
for each window:
    rxSessionBeginFrame(session)
    rxSessionSubmitDrawList(session, sharedList, window.viewBounds)
    // 可选：rxSessionSubmit(session, &overlayPacket)
    rxSessionEndFrame(session)
```

瞬态环由 Runtime 共享，但**同一 Runtime 同时只允许一个活动帧**：`rxSessionBeginFrame` 在已有 Session 处于 Begin/End 之间时返回错误，交错开两个窗口会被 RT 层在任何 `acquireNextImage` 之前拦下。多窗口的正确形态是顺序循环（上面 for each window），而不是并行录制。在这个约束下，每个 Session 开帧都会推进一段瞬态环；环深度需要覆盖多窗口顺序提交时的在途帧数。要支持真正的并行多窗口需引入 Runtime 级 Frame 对象（当前未实现）。

### 6.3 后端差异

| 后端 | 多窗口形态 | 说明 |
|------|------------|------|
| Null | 任意 N 个 Surface | 无窗口/无 GPU，完整语义，适合测试与示例 |
| OpenGL | 每个 GL 上下文一套 Runtime | 只接受宿主自管上下文（`ForeignGlContext`）；WGL/GLX 函数指针与上下文绑定，不能跨上下文复用 |
| Metal | 进程级共享 1 个 Runtime + N 个 Surface | 宿主可用引用计数/应用级生命周期管理共享 Runtime |
| Vulkan | 未实现 | `createDevice` 返回 `nullptr` 并报错，不静默回退 |

`RenderBridge/Src/RenderSessionHost.cpp` 展示了宿主的实际选择：Metal 进程级共享，GL 每视口一套。

### 6.4 窗口事件

- **Resize**：调用 `rxSurfaceResize(runtime, surface, width, height)`；`rxSessionBeginFrame` 返回 `ErrorSurfaceOutOfDate` 时 resize 后重试本帧。
- **最小化**：尺寸为 0 时 `acquireNextImage` 返回 `ErrorSwapchainOutOfDate`；跳过本帧，不要当作错误刷日志。
- **DPI**：`width/height` 用像素尺寸；`DrawCommand` 的线宽/点大小是设备像素。
- **销毁**：先销毁 Session，再销毁 Surface；窗口销毁前不要留下绑定关系。

---

## 7. 宿主接入清单

### 7.1 创建

```c
RuntimeDesc rd = {0};
rd.abiVersion = RENDERX_ABI_VERSION;   // 必填
rd.backend = Backend::OpenGL;          // 或 Metal / Null / Auto
rd.transientBufferBytes = 64ull << 20; // 0 = 默认 32MB
rd.logCallback = &onLog;               // 可选；DLL 不依赖日志库
RuntimeHandle runtime = rxRuntimeCreate(&rd);

SurfaceDesc sd = {0};
sd.windowKind = NativeWindowKind::ForeignGlContext;
sd.width = 1280;
sd.height = 720;
sd.enableDepth = 1;
SurfaceHandle surface = rxSurfaceCreate(runtime, &sd);

SessionDesc ses = {0};
ses.runtime = runtime;
ses.surface = surface;
ses.clearColor[0] = 0.1f; /* ... */
SessionHandle session = rxSessionCreate(&ses);
```

### 7.2 每帧

1. 宿主处理输入/相机，更新视图矩阵。
2. `rxSessionBeginFrame`。
3. 提交常驻列表（`rxSessionSubmitDrawList`）和/或瞬态数据（`rxSessionAllocTransient` + `rxSessionSubmit`）。
4. `rxSessionEndFrame`。
5. 读取 `rxSessionGetStats` 做诊断（可选）。

### 7.3 错误处理

- 所有可失败调用返回 `RxResult`；用 `rxResultName` 打印。
- `ErrorSurfaceOutOfDate` 是正常窗口事件，resize 后重试。
- `ErrorOutOfMemory` 表示瞬态环/几何仓达到上限；不要继续画半截数据。
- ABI 不匹配时 `rxRuntimeCreate` 直接失败；不要忽略 `abiVersion`。

### 7.4 线程

- 一个设备/上下文只能在绑定的线程上使用；RHI 内部不加锁。
- 多窗口若在不同线程渲染，每个线程需要自己的 Runtime/上下文（GL）；Metal 的共享 Runtime 需要宿主自己串行化提交。
- `GeometryStore` / `DrawList` 的 upsert 与提交应在同一渲染线程，或由宿主加锁。

---

## 8. 构建与示例

### 8.1 独立构建

```bash
cmake -S Renderx -B Renderx/build
cmake --build Renderx/build --config Release
ctest --test-dir Renderx/build -C Release
```

### 8.2 集成构建

根 `CMakeLists.txt` 通过 `add_subdirectory(Renderx)` 引入；Renderx 不重复定义全局选项，测试开关统一由 `BUILD_TESTS` 控制。

### 8.3 示例

```bash
cmake -S . -B build -DBUILD_RENDERX_EXAMPLES=ON
cmake --build build --config Release --target RenderxExampleDataDrivenMultiWindow
./build/bin_Qt6/Release/RenderxExampleDataDrivenMultiWindow
```

示例说明见 `Examples/DataDrivenMultiWindow/README.md`。

---

## 9. 扩展点

| 需求 | 入口 | 注意 |
|------|------|------|
| 新后端 | 实现 `RHI::IGpuDevice` / `ISurface` / `ICommandList`，在 `rhiFactory.cpp` 注册 | 失败时返回 `nullptr` 并报错，不静默回退 |
| 新管线 | `PipelineDesc` + `rxPipelineCreate` | 相同状态命中缓存；线宽会量化 |
| 新着色器 | `src/shader/` + `shaderLibrary` | 构建期编入，运行期零文件 IO |
| 新顶点格式 | `VertexFormat` + `rxVertexStride` + 管线 | 修改公共头即改 ABI，必须升版本 |
| 新渲染空间 | `RenderSpace` + 顶点着色器 | 拾取必须复用同一换算公式 |
| 新统计 | `FrameStats` / `DrawListStats` / `GeometryStoreStats` | 追加字段会改结构体大小，需升 ABI |

---

## 10. 相关文档

- `README.md`：当前状态、API 概要、最小使用流程、后端与测试。
- `Examples/DataDrivenMultiWindow/README.md`：可运行示例与真实窗口接入。
- `../Docs/03-渲染主链/新渲染架构.md`：目标设计与决策依据。
- `../Docs/03-渲染主链/RenderX解耦方案.md`：与宿主/RenderBridge 的解耦背景。
- `include/render/renderx.h`：唯一公共 ABI 契约。
