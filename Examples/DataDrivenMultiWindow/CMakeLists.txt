# ============================================================================
# Renderx 数据驱动 / 增量渲染 / 多窗口最小示例
# ============================================================================
# 开关 BUILD_RENDERX_EXAMPLES 由 Config.cmake 统一定义（默认 OFF）。
#
# 产物：RenderxExampleDataDrivenMultiWindow
# 运行：cmake -S Renderx -B Renderx/build -DBUILD_RENDERX_EXAMPLES=ON
#       cmake --build Renderx/build --config Release --target RenderxExampleDataDrivenMultiWindow
#       ./Renderx/build/bin_Qt6/Release/RenderxExampleDataDrivenMultiWindow
#
# 示例只链接 RenderX.dll：Null 后端自带完整语义，不依赖 GPU 或窗口系统。
# ============================================================================

add_executable(RenderxExampleDataDrivenMultiWindow main.cpp)

target_compile_features(RenderxExampleDataDrivenMultiWindow PRIVATE cxx_std_17)

target_include_directories(RenderxExampleDataDrivenMultiWindow PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
)

target_link_libraries(RenderxExampleDataDrivenMultiWindow PRIVATE
    RenderX
)

if(MSVC)
    target_compile_options(RenderxExampleDataDrivenMultiWindow PRIVATE /utf-8 /FS)
endif()

set_property(TARGET RenderxExampleDataDrivenMultiWindow PROPERTY FOLDER "Examples")
