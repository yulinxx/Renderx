cmake_minimum_required(VERSION 4.3)

# ============================================================================
# Renderx —— 单层结构（库本体 + 独立构建入口同一文件）
# ============================================================================
# 与 Log / FileIO 等双层模块不同，Renderx 保持单文件兼两角：
#   集成构建：根 CMakeLists.txt → add_subdirectory(Renderx)（本文件）。
#   独立构建：cmake -S Renderx -B Renderx/build（本文件提供 project()）。
# 本文件内部自带 project()，两种构建方式走同一份逻辑；状态输出格式与其它
# 模块的独立入口保持一致（见文件末尾摘要方框）。
#
# 用法：
#   cmake -S Renderx -B Renderx/build
#   cmake --build Renderx/build --config Release
#   ctest --test-dir Renderx/build -C Release
# ============================================================================

# 包含上级目录的配置文件（路径、测试开关等全部由 Config.cmake 定义）
include(${CMAKE_CURRENT_SOURCE_DIR}/../Config.cmake)

# 项目配置
project(RenderX
    VERSION 2.0.0
    DESCRIPTION "April CAD Render Library (Industrial-Grade 2D/3D Rendering)"
    LANGUAGES CXX
)

# 模块路径（引入统一入口 apr_add_shared_library）
if(NOT APR_ROOT)
    get_filename_component(APR_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
endif()
include("${APR_ROOT}/CMake/AprPaths.cmake")
include("${APR_ROOT}/CMake/Utils.cmake")

# 编译器设置（由 Config.cmake 统一管理，此处不再重复）
# 注意: C++ 标准、警告级别、构建类型等已在 Config.cmake 中配置

# ==================== 源文件配置 ====================

# 公开头文件列表（对外暴露的API头文件）
#
# renderx.h 是**唯一**公共头（零 STL、全 POD、全 static_assert）。
#
# 已删除：render.h（62 个 C API，其中 4 个函数早已无定义）、
# TessParams.h（通过公共头共享 inline 离散化实现，是耦合而非封装）、
# RenderTypes.h 与 runtime_session.h（旧 RT C API；其能力已由 renderx.h
# 的 rx* 接口完整覆盖，且二者与 renderx.h 在 namespace Render::RT 中
# 有 11 个同名但不兼容的类型，无法共存）。
set(RENDER_PUBLIC_HEADERS
    include/render/renderx.h
)

# 源文件列表
# 源文件自动收集（新增 .cpp 文件无需修改此处）
file(GLOB_RECURSE RENDER_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
)

# Metal 后端是 Objective-C++（.mm），只在 Apple 平台纳入构建：
# 其他平台收进来会因为缺少 Metal / QuartzCore 框架直接编译失败。
# 因此 .mm 不进上面的 GLOB，而在 APPLE 分支里单独收集。
if(APPLE)
    file(GLOB_RECURSE RENDER_OBJC_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.mm"
    )
    if(RENDER_OBJC_SOURCES)
        list(APPEND RENDER_SOURCES ${RENDER_OBJC_SOURCES})
        # .mm 由 clang++ 按扩展名自动识别为 Objective-C++（与 Main/UICommon
        # 目标的做法一致）。切勿设置 LANGUAGE CXX——那会让 CMake 追加
        # -x c++，强制按纯 C++ 解析，Foundation/Metal 的 ObjC 语法全部报错。
        # Metal 对象由 ARC 管理：资源记录里的 id<MTL*> 成员随记录析构自动释放，
        # 手写 release 与 ARC 混用是崩溃与泄漏的常见来源，因此统一开启 ARC。
        # 只能按源文件设置——把 -fobjc-arc 加到 target 上会让同目标的 C++ 源报错。
        # SKIP_UNITY_BUILD_INCLUSION：.mm 不能与 .cpp 混进同一个 .cxx unity batch。
        set_source_files_properties(${RENDER_OBJC_SOURCES} PROPERTIES
            COMPILE_OPTIONS "-fobjc-arc"
            SKIP_UNITY_BUILD_INCLUSION ON
        )
        message(STATUS "[Renderx] Metal backend: ${RENDER_OBJC_SOURCES}")
    endif()
endif()

# Vulkan 后端将在新 RHI（rhiGpuDevice.h）之上重建，
# 届时按平台条件加入 src/rhi/vulkan/ 目录。
# 旧的 rhiVulkan.cpp / rhiMetal.mm 已删除：前者 vkCreateShaderModule
# 从未调用（管线永远 0 个 shader stage），后者 include 了不存在的头文件、
# 类型错乱且从未进入编译。
# Metal 后端已按上面 APPLE 分支重新落地（src/rhi/metal/）。

# rxCApi.cpp 的匿名命名空间里有 `using namespace Render::RT::detail;`。
# 匿名命名空间在外部命名空间有一份隐式 using-directive，而 using-directive
# 按标准是传递的——它会连同 detail 里的所有名字一起进入全局名字查找。
# 一旦与后续源文件同处一个 unity batch（如 glLoader.cpp），Xlib.h 的
# `typedef XID Font` 就会与 detail::Font 歧义，报 "reference to 'Font' is
# ambiguous"。单独成 TU 可把泄漏限制在本文件内部，与 .mm 的做法一致
# （见 Config.cmake 对 unity build 的说明）。
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/c_api/rxCApi.cpp"
    PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
)

# glLoader.cpp 在 Linux 下 #include <GL/glx.h>，进而拉进 <X11/Xlib.h>。
# Xlib.h 会 #define 一批与 RHI 枚举同名的宏（None/Success/... ），还会 typedef Font，
# 一旦与 rhiCore.h（含 BufferUsage::None 等枚举）或 rt/rxFont.cpp（struct Font）
# 同处一个 unity batch，就报 "expected identifier before numeric constant" /
# "reference to 'Font' is ambiguous"。单独成 TU 把 X11 宏限制在本文件内。
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/platform/glLoader.cpp"
    PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
)

# 统一入口要求源文件使用绝对路径（内部 source_group 用 RELATIVE_PATH 拆分），
# 将上面的相对路径统一归一化
set(RENDER_SOURCES_NORM)
foreach(_src IN LISTS RENDER_SOURCES)
    if(NOT IS_ABSOLUTE "${_src}")
        get_filename_component(_src "${CMAKE_CURRENT_SOURCE_DIR}/${_src}" ABSOLUTE)
    endif()
    list(APPEND RENDER_SOURCES_NORM "${_src}")
endforeach()
set(RENDER_SOURCES ${RENDER_SOURCES_NORM})
set(RENDER_HEADERS_NORM)
foreach(_hdr IN LISTS RENDER_PUBLIC_HEADERS)
    if(NOT IS_ABSOLUTE "${_hdr}")
        get_filename_component(_hdr "${CMAKE_CURRENT_SOURCE_DIR}/${_hdr}" ABSOLUTE)
    endif()
    list(APPEND RENDER_HEADERS_NORM "${_hdr}")
endforeach()
set(RENDER_PUBLIC_HEADERS ${RENDER_HEADERS_NORM})

# ==================== Shader 嵌入 ====================
#
# shader 不再在运行时从磁盘加载，而是在构建期转成字节数组编入 DLL。
# 详细动机见 CMake/EmbedShaders.cmake 的文件头（macOS bundle 下路径推导
# 失败导致视口全黑、shader 非构建依赖导致调试时跑旧 shader）。
#
# 新增 shader 只需把文件加进本列表，无需改任何 C++ 代码。
# 语言按扩展名自动推断：.vert/.frag/.comp -> GLSL，.spv -> SPIR-V，
# .metallib -> Metal 库，.metal -> MSL。
set(RENDERX_SHADER_SOURCES
    # ---- RT 默认管线（DefaultPipeline 枚举对应）----
    # 这些此前是 rendererRuntime.cpp 里的 raw string 字面量。内联在 .cpp 中
    # 的 GLSL 无法被语法高亮、无法被构建工具交叉编译成 SPIR-V / MSL，
    # 也绕过了 src/shader/ 目录的存在意义，因此提取为独立文件。
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/world_p3c3.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/world_p3c3.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/world_p3c4.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/world_p3c4.frag
    # 世界锚定 + 屏幕定尺寸（RenderSpace::WorldPinned，见新渲染架构 §15）。
    # 片段复用 world_p3c4.frag。
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/world_pinned_p3o2c4.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/screen_p3c3.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/screen_p3c4.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/screen_p3c4.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/screen_tex_p2t2c4.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/screen_tex_p2t2c4.frag
    # 世界空间贴图（位图图元）：顶点是世界坐标，随视图变换。
    # 片元复用 screen_tex_p2t2c4.frag —— 它只用 vUV/vColor，与空间无关。
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/world_tex_p3t2c4.vert
    # 字形四边形：顶点复用 screen_tex（同为 P2T2C4 + 屏幕空间），
    # 片元不同——图集是 R8 覆盖率，alpha 取 .r、rgb 取顶点色。
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/screen_glyph_p2t2c4.frag
    # 世界空间字形：顶点复用 world_tex_p3t2c4.vert（同为 P3T2C4 + 世界空间），
    # 片元不同——图集是 R8 **距离场**而非覆盖率，靠 fwidth 求导做缩放无关的
    # 抗锯齿，一张图集因此能服务所有缩放（见 FontDesc::sdfPadding）。
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/world_glyph_sdf_p3t2c4.frag
    # 选中虚线：顶点复用 world_tex_p3t2c4.vert（同为 P3T2C4 + 世界空间），
    # 片元不采样贴图，而是把 UV.x 当全局弧长、用 discard 表达 dash/gap。
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/world_dash_p3t2c4.frag

    # ---- 点图元 ----
    # 点必须有独立的顶点着色器：尺寸是像素量、只能写 gl_PointSize，
    # 无法用顶点几何表达（否则缩放时点会跟着变大）。
    # 片段着色器与空间无关，世界/屏幕共用。
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/world_point_p3c3.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/world_point_p3c4.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/screen_point_p3c3.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/screen_point_p3c4.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/point_p3c3.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/point_p3c4.frag

    # ---- 3D ----
    # 网格：位置 + 法线，顶点已是世界坐标。光照在片元内算（Blinn-Phong，
    # 三方向光 + 环境项），参数来自 FrameUniforms 块（rx_lighting_3d.glsl）。
    # 线框只是 fillMode 不同的另一条管线，复用同一对着色器。
    # 选中高亮复用 world_p3c4.*：颜色是宿主给的常量色，不需要光照。
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/mesh_3d_p3n3.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/mesh_3d_p3n3.frag

    # ---- GPU 剔除 ----
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/culling.comp
)
# 已删除：scene_2d.* / overlay.* / overlay_screen.* / bitmap.*
# 它们只服务于已删除的 legacy 路径，且仅被 rhiGl.cpp 中一段约 125 行的
# 字符串比较链引用——那段链在 legacy 删除后已成死代码。
# world_point_p3c3.frag 已更名为 point_p3c3.frag：点的圆形裁剪只发生在屏幕上，
# 与渲染空间无关，原名有误导性。

# 被 #include 进上面这些 shader 的片段。它们本身不作为独立 shader 嵌入，
# 但必须声明为构建依赖，否则修改后不会触发重新生成——这正是旧方案的老问题。
set(RENDERX_SHADER_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/rx_push_constants.glsl
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/rx_lighting_3d.glsl
)

# ==================== Metal shader 编译（仅 Apple 平台） ====================
#
# 手写 MSL 在**构建期**用 xcrun metal 编译成 .metallib 再嵌入 DLL，与 GL 侧
# 「构建期嵌入、运行期零 IO」同一条契约。运行时用 newLibraryWithSource 编译
# 会把风险从构建期挪回运行期，且首帧要编译十几个 shader。
#
# 命名约定必须与 src/rt/rxRuntime.cpp 的 makeMetalShaderName 一致：
#   src/shader/metal/world_p3c3_vert.metal -> <build>/metallib/world_p3c3_vert.metallib
# 每个 .metal 只含一个入口函数（vs_main 或 fs_main）。片段是共享的
# （world_p3c3.frag 同时服务 world_p3c3 与 screen_p3c3），因此不能把顶点与
# 片段打包进同一份库——那样共享片段无法被独立引用。
if(APPLE)
    file(GLOB_RECURSE RENDERX_METAL_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/metal/*.metal"
    )
    set(RENDERX_METAL_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/metal")
    set(RENDERX_METALLIB_DIR "${CMAKE_CURRENT_BINARY_DIR}/metallib")
    set(RENDERX_METALLIB_OUTPUTS)
    foreach(_metal IN LISTS RENDERX_METAL_SOURCES)
        get_filename_component(_stem "${_metal}" NAME_WE)
        # 共享声明文件本身不单独产出 metallib，它只被其它 .metal 包含
        if(_stem STREQUAL "rx_push_constants")
            continue()
        endif()
        set(_lib "${RENDERX_METALLIB_DIR}/${_stem}.metallib")
        add_custom_command(
            OUTPUT "${_lib}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${RENDERX_METALLIB_DIR}"
            # -I 让 MSL 的包含指令找到同目录的共享块声明（rx_push_constants.metal）。
            #
            # 不能加 -c：-c 只编译不链接，产物是 LLVM bitcode(.air)，即使改名
            # .metallib，运行时 newLibraryWithData 也会报 "Invalid library file"。
            # 症状是**所有内建管线创建失败**（日志刷屏 + 画面全黑），而文件本身
            # 看着"生成成功"。这里必须单步编译+链接直出真正的 MetalLib
            # （每个 .metal 自包含单入口）。用 `file <x>.metallib` 复核：
            # 正确产物报告 "data"（魔数 MTLB），带 -c 的产物报告 "LLVM bitcode"。
            COMMAND xcrun -sdk macosx metal -std=macos-metal2.0
                    "-I${RENDERX_METAL_INCLUDE_DIR}"
                    "${_metal}" -o "${_lib}"
            DEPENDS "${_metal}" "${RENDERX_METAL_INCLUDE_DIR}/rx_push_constants.metal"
            COMMENT "[Renderx] Compiling Metal shader ${_stem}.metal"
            VERBATIM
        )
        list(APPEND RENDERX_METALLIB_OUTPUTS "${_lib}")
    endforeach()
    list(APPEND RENDERX_SHADER_SOURCES ${RENDERX_METALLIB_OUTPUTS})
    # metallib 也视为普通嵌入条目（.metallib 扩展名已被 EmbedShaders 识别）
    list(APPEND RENDERX_SHADER_INCLUDES "${RENDERX_METAL_INCLUDE_DIR}/rx_push_constants.metal")
    message(STATUS "[Renderx] Metal shaders: ${RENDERX_METALLIB_OUTPUTS}")
endif()

set(RENDERX_EMBED_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/CMake/EmbedShaders.cmake")
set(RENDERX_GENERATED_SHADER_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/shaderBlobs.cpp")

# 列表要作为单个 -D 参数传给脚本。
# 不能直接用分号：add_custom_command 会把 COMMAND 参数里的 ';' 当作参数分隔符，
# 从而把一个 -D 拆成 22 个参数；而转义成 '\;' 后，脚本侧收到的是字面量
# 反斜杠分号，foreach(IN LISTS) 只会迭代一次（整串被当成一个路径）。
# 因此改用 '|' 作为分隔符，由脚本还原成 CMake 列表——路径中不会出现 '|'。
string(REPLACE ";" "|" RENDERX_SHADER_SOURCES_ARG "${RENDERX_SHADER_SOURCES}")

add_custom_command(
    OUTPUT "${RENDERX_GENERATED_SHADER_CPP}"
    COMMAND ${CMAKE_COMMAND}
        "-DEMBED_INPUT_LIST=${RENDERX_SHADER_SOURCES_ARG}"
        "-DEMBED_OUTPUT=${RENDERX_GENERATED_SHADER_CPP}"
        -P "${RENDERX_EMBED_SCRIPT}"
    # 把 shader 文件本身声明为依赖——这正是旧方案缺失的一环：
    # 此前 .vert/.frag 改动不触发任何重新构建
    DEPENDS ${RENDERX_SHADER_SOURCES} ${RENDERX_SHADER_INCLUDES} "${RENDERX_EMBED_SCRIPT}"
    COMMENT "[Renderx] Embedding ${CMAKE_CURRENT_SOURCE_DIR}/src/shader/* into shaderBlobs.cpp"
    VERBATIM
)

# 生成的 shaderBlobs.cpp 与 shaderLibrary.cpp 不直接编进 RenderX，而是单独做成
# 一个 OBJECT 库（目标名见下方「Shader 对象库」段的 RENDERX_SHADER_TARGET）。
#
# 原因：add_custom_command 的 OUTPUT 只能被声明它的同一目录中的目标消费。
# Test/ 是子目录，若在那里直接引用 ${RENDERX_GENERATED_SHADER_CPP}，
# Makefile 生成器会报 "no rule to make target"。抽成 OBJECT 库后，
# RenderX 与两个测试目标都通过 target_link_libraries 复用同一份对象文件，
# 既不重复编译，也不会重复定义符号。
list(REMOVE_ITEM RENDER_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/shaderLibrary.cpp")

# 让 shader 源文件出现在 IDE 工程树中（不参与编译）
set_source_files_properties(${RENDERX_SHADER_SOURCES} ${RENDERX_SHADER_INCLUDES}
    PROPERTIES HEADER_FILE_ONLY TRUE)


# ==================== 依赖库配置 ====================

# OpenGL库配置（跨平台）
if(WIN32)
    # Windows平台：直接使用系统opengl32.lib
    set(OPENGL_LIBRARIES opengl32)
elseif(UNIX AND NOT APPLE)
    # Linux平台：通过find_package查找OpenGL
    find_package(OpenGL REQUIRED)
    set(OPENGL_LIBRARIES OpenGL::GL)
else()
    # macOS平台：通过find_package查找OpenGL
    find_package(OpenGL REQUIRED)
    set(OPENGL_LIBRARIES OpenGL::GL)
endif()

# Log库配置（作为子目录构建，自动导出 target）
# 注意：顶层 CMakeLists 已 add_subdirectory(Log/Log) 提供全局 Log 目标；
# 这里仅在顶层尚未提供时才作为子目录纳入，避免重复定义 "Log" 目标。
if(NOT TARGET Log AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../Log/Log/CMakeLists.txt")
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../Log" "${CMAKE_CURRENT_BINARY_DIR}/Log" EXCLUDE_FROM_ALL)
    message(STATUS "[Renderx] Log library added as subdirectory")
endif()

# ==================== Shader 对象库 ====================
#
# 目标名集中在这里定义：改名只需改这一处，避免散落多处漏改。
set(RENDERX_SHADER_TARGET RenderxShaders)

# 该 OBJECT 库承载两个文件：
#   - 构建期生成的 shaderBlobs.cpp（shader 字节数组）
#   - shaderLibrary.cpp（按名字+语言查表）
# 由 RenderX 与 Test/ 下的两个测试目标共同链接，见上方 REMOVE_ITEM 处的说明。
add_library(${RENDERX_SHADER_TARGET} OBJECT
    "${RENDERX_GENERATED_SHADER_CPP}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/shader/shaderLibrary.cpp"
)

target_compile_features(${RENDERX_SHADER_TARGET} PRIVATE cxx_std_17)

# shaderBlobs.cpp 由构建脚本嵌入 .glsl 源文件生成，含 UTF-8 中文注释且无 BOM；
# MSVC 默认按代码页 936 解码，会报 C4819。显式 /utf-8 让 MSVC 按 UTF-8 读取。
target_compile_options(${RENDERX_SHADER_TARGET} PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/utf-8>
)

# shader 表是 DLL 内部实现，绝不导出；与 RenderX 目标保持同样的 hidden 可见性。
# POSITION_INDEPENDENT_CODE 是必须的：这些对象文件会被链进 SHARED 库。
set_target_properties(${RENDERX_SHADER_TARGET} PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    FOLDER "Render"
)

# shaderLibrary.cpp 只需要 src/ 下的头文件。
# 刻意不链接 Log：shader 查表是纯数据逻辑，引入业务日志库会让
# 「RenderX 可脱离本仓库独立复用」重新失效——这是最后一处业务耦合。
target_include_directories(${RENDERX_SHADER_TARGET} PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

# ==================== 库目标配置 ====================

# 创建渲染库目标（统一入口，显式 SHARED，不依赖 BUILD_SHARED_LIBS 全局选项）
apr_add_shared_library(${PROJECT_NAME}
    FOLDER "Render"
    DESCRIPTION "April CAD Render Library (Industrial-Grade 2D/3D Rendering)"
    EXPORT_MACRO "RENDER_EXPORTS"
    SOURCES ${RENDER_SOURCES}
    HEADERS ${RENDER_PUBLIC_HEADERS}
    PUBLIC_INCLUDE_DIRS
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE_INCLUDE_DIRS
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${RENDER_INCLUDE_DIRS}
    COMPILE_DEFINITIONS
        ${RENDER_COMPILE_DEFS}
    COMPILE_OPTIONS
        $<$<CXX_COMPILER_ID:MSVC>:/W4>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wno-conversion;-Wno-float-conversion>
    PRIVATE_LINK_LIBRARIES
        ${OPENGL_LIBRARIES}
        ${RENDERX_SHADER_TARGET}
        ${RENDER_LINK_LIBS}
)

# ==================== 符号可见性 ====================
#
# 关键修复：此前全仓库未设置任何 visibility 属性，导致平台行为严重不对称——
# Windows/MSVC 只导出标注了 __declspec(dllexport) 的 C 函数（约 74 个），
# 而 Linux/macOS 默认 -fvisibility=default，把 RenderWorld、GLDevice、
# shader::*、以及编入 DLL 的 stb_truetype 全部内部符号一并导出。
# 后果：(1) 出现「Mac 能编、Windows 链接失败」的偶然依赖；
#       (2) stb 符号 default 可见，可能与宿主/Qt 携带的另一份 stb 串用；
#       (3) 动态符号表膨胀。
# 设为 hidden 后，三平台的导出面统一由 RENDER_API 宏决定。
set_target_properties(${PROJECT_NAME} PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

# stb_truetype 是**必需**依赖：字形光栅化（src/rt/rxFont.cpp）没有它就编不过。
# 此前这里是静默可选的，配不到就少个 include 目录，报错时呈现为
# 「找不到 stb_truetype.h」而不是「依赖没装」。
find_path(STB_TRUETYPE_INCLUDE_DIR stb_truetype.h QUIET)
if(STB_TRUETYPE_INCLUDE_DIR)
    target_include_directories(${PROJECT_NAME} PRIVATE ${STB_TRUETYPE_INCLUDE_DIR})
elseif(Stb_FOUND)
    # 如果通过find_package找到Stb，使用其路径
    target_include_directories(${PROJECT_NAME} PRIVATE ${Stb_INCLUDE_DIR})
elseif(DEFINED VCPKG_DIR)
    # vcpkg: 头文件位于 <triplet>/include 下（兼容不同平台 triplet）
    file(GLOB _vcpkg_stb_incs CONFIGURE_DEPENDS "${VCPKG_DIR}/installed/*/include")
    list(REMOVE_DUPLICATES _vcpkg_stb_incs)
    if(_vcpkg_stb_incs)
        target_include_directories(${PROJECT_NAME} PRIVATE ${_vcpkg_stb_incs})
    else()
        message(FATAL_ERROR "stb_truetype.h not found (required for glyph rasterization). Run: vcpkg install stb")
    endif()
else()
    message(FATAL_ERROR "stb_truetype.h not found (required for glyph rasterization). Run: vcpkg install stb")
endif()

# Linux平台下GCC编译器需要链接stdc++fs（用于std::filesystem）
if(NOT WIN32 AND ${CMAKE_CXX_COMPILER_ID} STREQUAL "GNU")
    target_link_libraries(${PROJECT_NAME}
        PRIVATE
            stdc++fs
    )
endif()

# Metal 后端依赖的系统框架。只在 Apple 平台存在，其他平台连源文件都不参与编译。
if(APPLE)
    find_library(METAL_FRAMEWORK Metal REQUIRED)
    find_library(QUARTZCORE_FRAMEWORK QuartzCore REQUIRED)
    find_library(FOUNDATION_FRAMEWORK Foundation REQUIRED)
    find_library(APPKIT_FRAMEWORK AppKit REQUIRED)
    target_link_libraries(${PROJECT_NAME}
        PRIVATE
            ${METAL_FRAMEWORK}
            ${QUARTZCORE_FRAMEWORK}
            ${FOUNDATION_FRAMEWORK}
            ${APPKIT_FRAMEWORK}
    )
endif()

# ==================== 资源文件说明 ====================
#
# shader：已在构建期编入 DLL（见上方 Shader 嵌入段），不再有运行时拷贝与安装。
#
# 字体：DLL 不再从磁盘读取字体。原先 renderCreateDevice 用 std::filesystem
# 从可执行文件路径推导目录、再读 default_screen_font.ttf——这让 DLL 依赖运行
# 目录布局，在 macOS .app bundle 下极易失效。现改为由宿主通过
# rxFontLoad(runtime, fontData, dataSize, pixelHeight) 以内存数据注入
# （见 include/render/renderx.h）。src/res/default_screen_font.ttf 保留在
# 仓库中供宿主取用，但不再由本目标复制或安装。

# ==================== 宿主打包入口 ====================
#
# 载入器/宿主仍需要把「运行期资源」（shader 源与默认字体）放到可执行文件
# 旁边，供外部工具与调试场景直接取用。具体目录布局是 Renderx 自己的知识：
# 宿主不应拼 `Renderx/src/...` 这类路径，否则本仓库调整目录就会把宿主的
# 构建一起弄坏。
#
# 用法：宿主直接使用下面导出的两个目录做复制，不再拼 `Renderx/src/...`。
# 追加式导出：后续只新增变量，不改已有变量的含义。
#
# 用 CACHE INTERNAL 导出：普通变量只在当前目录及其子目录可见，宿主是
# 兄弟目录，必须用 cache 变量才能读到。
set(RENDERX_RUNTIME_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/shader"
    CACHE INTERNAL "Renderx runtime shader directory")
set(RENDERX_RUNTIME_FONT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/res"
    CACHE INTERNAL "Renderx runtime font directory")

# ==================== 安装配置 ====================

# 安装库文件
install(TARGETS ${PROJECT_NAME}
    RUNTIME DESTINATION bin    # 动态库安装到bin目录
    LIBRARY DESTINATION lib    # 共享库安装到lib目录
)

# 安装头文件目录
install(DIRECTORY include/render
    DESTINATION include
    COMPONENT Development
)

# ==================== 示例 ====================
# 示例不进入默认构建：它依赖 Null 后端做无头演示，但不应影响宿主产物。
# 打开方式：cmake -S Renderx -B Renderx/build -DBUILD_RENDERX_EXAMPLES=ON
if(BUILD_RENDERX_EXAMPLES)
    add_subdirectory(Examples/DataDrivenMultiWindow)
endif()

# ==================== 测试配置 ====================
# 测试是否构建统一由 BUILD_TESTS 与 RENDERX 模块键决定，独立构建不再局部强制开启。
#
# 用 CONFIG 模式：vcpkg 的 GTest 是 config 包，无 CONFIG 时 find_package 会走
# CMake 内置 FindGTest.cmake，找不到 vcpkg 里的库。
find_package(GTest CONFIG QUIET)
if(BUILD_TESTS AND NOT GTest_FOUND AND PROJECT_IS_TOP_LEVEL)
    # 独立构建入口没有 apr_find_gtest()，这里补同等的降级行为
    apr_force_tests_off("GTest not found")
endif()
apr_module_tests_enabled(RENDERX _renderx_tests)
if(_renderx_tests AND GTest_FOUND)
    add_subdirectory(Test)
endif()

# ==================== 状态输出 ====================

message(STATUS "")
message(STATUS "========================================")
message(STATUS "  [Single-layer: ${PROJECT_NAME}]")
message(STATUS "========================================")
message(STATUS "  Version:     ${PROJECT_VERSION}")
apr_print_test_status()
message(STATUS "  Output:      ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
message(STATUS "========================================")
message(STATUS "")

apr_export_imported_target(${PROJECT_NAME}
    LIB_NAME "${PROJECT_NAME}"
    PUBLIC_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    INTERFACE_LINK_LIBRARIES
        Log::Log
)