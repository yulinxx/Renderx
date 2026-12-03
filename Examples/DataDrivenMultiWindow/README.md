# DataDrivenMultiWindow

数据驱动 / 增量渲染 / 多窗口的最小可运行示例。

它只使用 `render/renderx.h` 和 Null 后端，不需要 GPU 或窗口系统，因此可以在 CI、无头环境和远程机器上直接运行。示例不模拟任何 CAD 业务语义：顶点是裸字节，命令是 `DrawCommand` 描述符。

## 演示内容

| 目标 | 示例中的做法 |
|------|--------------|
| 只接收数据 | 每个图元 = 2 个 `P3C3` 顶点 + 一条 `DrawCommand`，DLL 不知道“线段”是什么 |
| 增量渲染 | `GeometryStore` 保存常驻顶点，`DrawList` 保存常驻命令；第 1 帧只重写 1 个 48 字节的块，第 2 帧只新增 1 个块和 1 个槽位 |
| 多窗口 | 1 个 `Runtime` + 2 个 `Surface` + 2 个 `Session`；两个窗口共享设备、几何仓、绘制列表，但各自有视野、清屏色和剔除结果 |

示例还会打印：

- `visible`：本窗口视野内保留的条目数；
- `culled`：被剔除的条目数；
- `draws`：合批后实际发出的 draw 数；
- `upload`：本帧几何仓真正上传的字节数；
- `sort`：列表累计排序次数。

## 构建与运行

### 集成构建（在本仓库根目录）

```bash
cmake -S . -B build -DBUILD_RENDERX_EXAMPLES=ON
cmake --build build --config Release --target RenderxExampleDataDrivenMultiWindow
./build/bin_Qt6/Release/RenderxExampleDataDrivenMultiWindow
```

### 独立构建

```bash
cmake -S Renderx -B Renderx/build -DBUILD_RENDERX_EXAMPLES=ON
cmake --build Renderx/build --config Release --target RenderxExampleDataDrivenMultiWindow
./Renderx/build/bin_Qt6/Release/RenderxExampleDataDrivenMultiWindow
```

Windows 下如果直接运行 `cmake --build` 报找不到 `cstdint` / `windows.h`，说明当前 shell 没有 MSVC 环境变量；先在 “Developer Command Prompt for VS” 里执行，或先调用 `vcvars64.bat`。

## 预期输出（节选）

```text
[setup] backend=Null runtime=... surfaces=2 sessions=2
[setup] store: blocks=12 used=576 B capacity=65536 B
[setup] drawlist: entries=12

[frame 0]
  window-A  entries=12 visible=12 draws=1 culled=0 merged=11 upload=0 B sort=1 merge=91.7%
  window-B  entries=12 visible=7  draws=1 culled=5 merged=6  upload=0 B sort=1 merge=85.7%

[frame 1] edit segment #2 -> pending dirty=48 B (尚未上传)
  window-A  entries=12 visible=12 draws=1 culled=0 merged=11 upload=48 B sort=1
  window-B  entries=12 visible=7  draws=1 culled=5 merged=6  upload=0 B  sort=1

[frame 2] add segment #12 (new GeometryBlock + new DrawList slot)
  window-A  entries=13 visible=13 draws=1 culled=0 merged=12 upload=48 B sort=2
  window-B  entries=13 visible=7  draws=1 culled=6 merged=6  upload=0 B  sort=2

[summary] entries=13 ... failures=0
[summary] all checks passed
```

`window-B` 的 `upload=0` 不是没上传，而是共享几何仓的脏区在 `window-A` 提交时已经刷过一次；这正是“一个 Runtime 内多窗口共享资源”的体现。若把两个窗口放到两个独立 Runtime，就会各传一遍。

## 代码结构

| 位置 | 作用 |
|------|------|
| `Context` | 按契约顺序释放 Session → DrawList/GeometryStore → Surface → Runtime |
| `createWindow` | 创建 `Surface` 与绑定它的 `Session`，设置清屏色和单位视图矩阵 |
| `allocateSegment` | 分配 `GeometryBlock`、写入顶点、upsert 一个 `DrawList` 槽位 |
| `renderWindow` | `BeginFrame → SubmitDrawList → EndFrame → GetStats` |
| `main` | 建 1 个 Runtime、2 个窗口、12 条线段，跑 3 帧并断言增量行为 |

## 接到真实窗口

示例用 `NativeWindowKind::None` 是因为 Null 后端没有交换链。真实宿主按后端填写：

### OpenGL

```cpp
SurfaceDesc sd{};
sd.windowKind = NativeWindowKind::ForeignGlContext;
sd.handleA = nullptr;          // DLL 不创建上下文
sd.width = width;
sd.height = height;
sd.enableDepth = 1;            // 需要 3D 时打开
```

- 上下文由宿主创建和管理；`rxSessionBeginFrame` 前必须保证它 current。
- 一个 GL 上下文对应一套 `Runtime`（WGL/GLX 的函数指针与上下文绑定）。多窗口各自有上下文时，按视口各建 Runtime；不要把一个 Runtime 跨上下文复用。
- 窗口尺寸变化时调用 `rxSurfaceResize`；`rxSessionBeginFrame` 返回 `ErrorSurfaceOutOfDate` 时 resize 后重试本帧。
- `rxSessionEndFrame` 内部会 flush；交换缓冲由宿主在 `paintGL` 返回后完成。

### Metal（仅 Apple）

```cpp
sd.windowKind = NativeWindowKind::CocoaNsView;
sd.handleA = nsView;           // NSView*
```

Metal 的 `Runtime` 可以在进程内共享，适合“一个 Runtime + N 个 Surface”的多窗口形态。宿主侧可参考 `RenderBridge/Src/RenderSessionHost.cpp` 的 `SharedMetalRuntime`。

### Win32 / Xlib / Wayland

`SurfaceDesc` 已为 `Win32Hwnd` / `XlibWindow` / `WaylandSurface` 保留语义标签；当前 OpenGL 后端只接受宿主自管的 `ForeignGlContext`，其他 kind 会在 `createSurface` 时明确报错，不会静默回退。

## 关键约束

- **一个 Surface 只能绑定一个 Session。** 两个 Session 画同一个窗口会互相覆盖，`rxSessionCreate` 会拒绝。
- **一个窗口多视口（分屏）当前不支持。** 需要多个 Surface（每个视口一个）或等待后续多 Session/Surface 能力。
- **`GeometryStore` / `DrawList` 属于 Runtime。** 同一 Runtime 的多个 Session 可以共享；跨 Runtime 误用会被句柄校验拒绝。
- **`GeometryBlock::buffer` 可长期持有。** 仓扩容时公共句柄数值不变，不需要逐块刷新。
- **`granularity` 要能整除顶点步长。** 否则块间出现空隙，DrawList 合批会退化。
- **线程契约。** 一个设备/上下文只能在绑定的线程上使用；RHI 不加锁。

## 相关文档

- `../../ARCHITECTURE.md`：框架分层、对象模型、数据流与多窗口约束
- `../../README.md`：API 概要、最小使用流程、后端与测试
- `../../../Docs/03-渲染主链/新渲染架构.md`：目标设计与决策依据
