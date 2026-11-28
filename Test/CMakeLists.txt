# Renderx 渲染引擎单元测试配置
#
# 测试分为三个目标：
# 1. RenderxTests — 纯数据结构测试（Arena/SlotMap/Mat4），不链接任何后端
# 2. RenderxGLTests — 完整 RHI（Null + GL 后端）与 RT 层
# 3. RenderxMetalTests（Apple only）— 真实 Metal 离屏渲染像素结果断言

find_package(GTest CONFIG REQUIRED)

# ============================================================
# Target 1: RenderxTests — 纯头文件数据结构，无后端依赖
# ============================================================
apr_add_test(NAME RenderxTests
    SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/ArenaTests.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/SlotMapTests.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/Mat4Tests.cpp"
    LIBS ${RENDERX_SHADER_TARGET}
    LABELS core render
    TIMEOUT 120
    EXTRA_COMPILE_DEFS RENDER_EXPORTS)

target_include_directories(RenderxTests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
    "${CMAKE_CURRENT_SOURCE_DIR}/../include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# ============================================================
# Target 2: RenderxGLTests — 完整 RHI + RT，测试本身跑 Null 后端
# ============================================================
set(RENDERX_GL_TEST_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/RhiCoreTests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/RxRuntimeTests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GlFboCacheTests.cpp"
)

set(RENDERX_GL_INTERNAL_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/platform/glLoader.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/rhi/rhiFactory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/rhi/null/nullBackend.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/rhi/gl/glDevice.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/rhi/gl/glCommandList.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/rt/rxRuntime.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/rt/rxSession.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/rt/rxIncremental.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/rt/rxFont.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/c_api/rxCApi.cpp"
)

# Metal 后端只在 Apple 平台编译
if(APPLE)
    list(APPEND RENDERX_GL_INTERNAL_SOURCES ${RENDER_OBJC_SOURCES})
    set_source_files_properties(${RENDER_OBJC_SOURCES} PROPERTIES
        COMPILE_OPTIONS "-fobjc-arc"
        SKIP_UNITY_BUILD_INCLUSION ON)
endif()

apr_add_test(NAME RenderxGLTests
    SOURCES ${RENDERX_GL_TEST_SOURCES} ${RENDERX_GL_INTERNAL_SOURCES}
    LIBS ${RENDERX_SHADER_TARGET}
    LABELS core render gl
    TIMEOUT 120
    EXTRA_COMPILE_DEFS RENDER_EXPORTS)

# 字体用例需要真实 TTF 路径
target_compile_definitions(RenderxGLTests PRIVATE
    RENDERX_TEST_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../src/res/default_screen_font.ttf")

target_include_directories(RenderxGLTests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
    "${CMAKE_CURRENT_SOURCE_DIR}/../include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src")

if(STB_TRUETYPE_INCLUDE_DIR)
    target_include_directories(RenderxGLTests PRIVATE ${STB_TRUETYPE_INCLUDE_DIR})
elseif(DEFINED VCPKG_DIR)
    file(GLOB _vcpkg_stb_incs CONFIGURE_DEPENDS "${VCPKG_DIR}/installed/*/include")
    list(REMOVE_DUPLICATES _vcpkg_stb_incs)
    target_include_directories(RenderxGLTests PRIVATE ${_vcpkg_stb_incs})
endif()

if(NOT APPLE)
    target_link_libraries(RenderxGLTests PRIVATE ${OPENGL_LIBRARIES})
endif()

if(APPLE)
    find_library(METAL_FRAMEWORK Metal REQUIRED)
    find_library(QUARTZCORE_FRAMEWORK QuartzCore REQUIRED)
    find_library(FOUNDATION_FRAMEWORK Foundation REQUIRED)
    find_library(APPKIT_FRAMEWORK AppKit REQUIRED)
    target_link_libraries(RenderxGLTests PRIVATE
        ${METAL_FRAMEWORK} ${QUARTZCORE_FRAMEWORK}
        ${FOUNDATION_FRAMEWORK} ${APPKIT_FRAMEWORK})
endif()

# ============================================================
# Target 3: RenderxMetalTests（仅 Apple）
# ============================================================
if(APPLE)
    apr_add_test(NAME RenderxMetalTests
        SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/RenderxMetalTests.mm"
        LIBS RenderX
        LABELS core render metal
        TIMEOUT 120
        EXTRA_COMPILE_DEFS RENDER_EXPORTS)

    target_compile_definitions(RenderxMetalTests PRIVATE
        RENDERX_TEST_FONT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../src/res/default_screen_font.ttf")

    target_include_directories(RenderxMetalTests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/.."
        "${CMAKE_CURRENT_SOURCE_DIR}/../include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../src")

    if(STB_TRUETYPE_INCLUDE_DIR)
        target_include_directories(RenderxMetalTests PRIVATE ${STB_TRUETYPE_INCLUDE_DIR})
    elseif(DEFINED VCPKG_DIR)
        file(GLOB _vcpkg_stb_incs_metal CONFIGURE_DEPENDS "${VCPKG_DIR}/installed/*/include")
        list(REMOVE_DUPLICATES _vcpkg_stb_incs_metal)
        target_include_directories(RenderxMetalTests PRIVATE ${_vcpkg_stb_incs_metal})
    endif()

    find_library(RENDERX_METAL_FRAMEWORK Metal REQUIRED)
    find_library(RENDERX_QUARTZCORE_FRAMEWORK QuartzCore REQUIRED)
    find_library(RENDERX_FOUNDATION_FRAMEWORK Foundation REQUIRED)
    find_library(RENDERX_APPKIT_FRAMEWORK AppKit REQUIRED)
    target_link_libraries(RenderxMetalTests PRIVATE
        ${RENDERX_METAL_FRAMEWORK} ${RENDERX_QUARTZCORE_FRAMEWORK}
        ${RENDERX_FOUNDATION_FRAMEWORK} ${RENDERX_APPKIT_FRAMEWORK})

    set_target_properties(RenderxMetalTests PROPERTIES UNITY_BUILD OFF)
endif()

# ============================================================
# 通用设置
# ============================================================
set_property(TARGET RenderxTests RenderxGLTests PROPERTY FOLDER "Tests")
if(APPLE)
    set_property(TARGET RenderxMetalTests PROPERTY FOLDER "Tests")
endif()
