/**
 * @file rxSession.cpp
 * @brief Session 实现：一个视口的相机、每帧流程与绘制提交
 *
 * 帧流程（与旧 rendererSession 的差异见各函数注释）：
 *
 *   beginFrame  → Surface::acquireNextImage（GL 后端在此 makeCurrent）
 *                 → device->beginFrame 取命令记录器
 *                 → 瞬态环切段（同一 Runtime 同时只允许一个活动帧）
 *                 → beginRenderPass（clear 在此一次性给定）
 *   submit      → 瞬态刷写 → 按 sortKey 稳定排序 → 逐条绑定并绘制
 *   endFrame    → endRenderPass → device->submitFrame → Surface::present
 *
 * 「提交」与「呈现」分离是多窗口共享资源的前提：N 个 Session 可以先各自
 * 录制并提交，再统一呈现，而不必让设备与某一个窗口绑死。
 */

#include "rt/rxInternal.h"
#include "core/mat4.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace Render::RT::detail
{
    namespace
    {
        /// RHI 结果码 → 公共结果码。两套枚举独立演进，这里是唯一的翻译点。
        RxResult toRxResult(RHI::RhiResult result)
        {
            switch (result)
            {
            case RHI::RhiResult::Ok:
                return RxResult::Ok;
            case RHI::RhiResult::ErrorInvalidArgument:
                return RxResult::ErrorInvalidArgument;
            case RHI::RhiResult::ErrorOutOfMemory:
                return RxResult::ErrorOutOfMemory;
            case RHI::RhiResult::ErrorDeviceLost:
                return RxResult::ErrorDeviceLost;
            case RHI::RhiResult::ErrorUnsupported:
                return RxResult::ErrorUnsupportedBackend;
            case RHI::RhiResult::ErrorNotInitialized:
                return RxResult::ErrorInvalidHandle;
            case RHI::RhiResult::ErrorSurfaceLost:
                return RxResult::ErrorSurfaceLost;
            case RHI::RhiResult::ErrorSwapchainOutOfDate:
                return RxResult::ErrorSurfaceOutOfDate;
            case RHI::RhiResult::ErrorShaderCompilation:
                return RxResult::ErrorShaderCompilation;
            case RHI::RhiResult::ErrorResourceCreation:
                return RxResult::ErrorOutOfMemory;
            case RHI::RhiResult::ErrorUnknown:
                return RxResult::ErrorUnknown;
            }
            return RxResult::ErrorUnknown;
        }

        bool isAllZero(const float m[16])
        {
            for (uint32_t i = 0; i < 16; ++i)
            {
                if (m[i] != 0.0f)
                {
                    return false;
                }
            }
            return true;
        }

        /// 每条命令要绘制的图元数量，仅用于统计
        void accumulateTopologyStats(
            PrimitiveTopology topology, uint32_t elementCount, uint32_t instanceCount, FrameStats& stats)
        {
            const uint32_t instances = instanceCount == 0 ? 1u : instanceCount;
            switch (topology)
            {
            case PrimitiveTopology::Points:
                stats.pointCount += elementCount * instances;
                break;
            case PrimitiveTopology::Lines:
                stats.lineCount += (elementCount / 2) * instances;
                break;
            case PrimitiveTopology::LineStrip:
            case PrimitiveTopology::LineLoop:
                stats.lineCount += (elementCount > 1 ? elementCount - 1 : 0) * instances;
                break;
            case PrimitiveTopology::Triangles:
                stats.triangleCount += (elementCount / 3) * instances;
                break;
            case PrimitiveTopology::TriangleStrip:
                stats.triangleCount += (elementCount > 2 ? elementCount - 2 : 0) * instances;
                break;
            }
        }
    }  // namespace

    RHI::IndexType toRhiIndexType(IndexType type)
    {
        // IndexType::None 不会走到这里：调用方以 indexCount == 0 表达「非索引绘制」。
        // 注意旧公共头里 IndexType 的数值语义与新 RHI 不同（旧 1 = uint32），
        // 因此不能靠 static_cast 直传，必须显式翻译。
        return type == IndexType::Uint32 ? RHI::IndexType::Uint32 : RHI::IndexType::Uint16;
    }

    // ==================== 生命周期 ====================

    bool Session::create(const SessionDesc& desc)
    {
        runtime = asRuntime(desc.runtime);
        if (!runtime || !runtime->device)
        {
            return false;
        }
        surface = runtime->resolveSurface(desc.surface);
        if (!surface)
        {
            // resolveSurface 已记录具体原因
            return false;
        }
        if (surface->boundSession)
        {
            runtime->log
                .error(
                    "[rt] rxSessionCreate: surface is already bound to another Session. "
                    "Two Sessions drawing the same window will overwrite each other; use one Session per window");  // Surface 已被另一个 Session 绑定
            return false;
        }

        std::memcpy(clearColor, desc.clearColor, sizeof(clearColor));
        std::memcpy(viewMatrix, kIdentity4x4, sizeof(viewMatrix));
        std::memcpy(modelMatrix, kIdentity4x4, sizeof(modelMatrix));
        modelMatrixSet = false;
        stats = FrameStats{};
        inFrame = false;
        cmd = nullptr;
        frameId = 0;
        drawSequence = 0;

        surface->boundSession = this;
        runtime->sessions.push_back(this);
        // runtime->log.debug("[rt] Session ready: surface=%ux%u depth=%s",
        //     surface->width,
        //     surface->height,  // Session 就绪
        //     surface->hasDepth ? "on" : "off");
        return true;
    }

    void Session::destroy()
    {
        if (!runtime)
        {
            return;
        }
        if (inFrame)
        {
            // 帧未结束就销毁：命令记录器与后备缓冲都还占着，先补上收尾，
            // 否则设备的 beginFrame/submitFrame 配对被破坏，下一帧直接失败。
            runtime->log.error("[rt] rxSessionDestroy: frame not ended, forced cleanup");
            endFrame();
        }
        if (surface && surface->boundSession == this)
        {
            surface->boundSession = nullptr;
        }
        // 自动挂载的离屏深度纹理由 Session 拥有，销毁前必须还给设备
        releaseAutoDepthTexture();
        auto& list = runtime->sessions;
        list.erase(std::remove(list.begin(), list.end(), this), list.end());
        runtime = nullptr;
        surface = nullptr;
    }

    void Session::setClearColor(float r, float g, float b, float a)
    {
        clearColor[0] = r;
        clearColor[1] = g;
        clearColor[2] = b;
        clearColor[3] = a;
    }

    void Session::setViewMatrix(const float matrix[16])
    {
        if (!matrix)
        {
            return;
        }
        std::memcpy(viewMatrix, matrix, sizeof(viewMatrix));
    }

    void Session::setModelMatrix(const float matrix[16])
    {
        // nullptr = 复位为「不施加模型变换」，与 rxSessionSetViewMatrix 的
        // 「零矩阵沿用旧值」不同：模型矩阵是可选叠加项，必须能显式关掉，
        // 否则预览提交之后同一帧的后续提交会继续带着它。
        if (!matrix)
        {
            std::memcpy(modelMatrix, kIdentity4x4, sizeof(modelMatrix));
            modelMatrixSet = false;
            return;
        }
        std::memcpy(modelMatrix, matrix, sizeof(modelMatrix));
        modelMatrixSet = true;
    }

    void Session::setLighting3D(const Lighting3DDesc* desc)
    {
        if (!desc)
        {
            // 关闭光照：不再上传本 Session 的 FrameUniforms，给 3D 管线绑定
            // Runtime 的中性光照槽——白色环境光 + 曝光 1 + 无方向光，
            // 网格以材质漫反射色平铺。这里不能「不绑」：管线声明了
            // (set=0, binding=1)，空绑定在 Metal/GL 都是非法的，而且空出来的
            // 槽会沿用上一个 Session 留下的 UBO（跨窗口光照泄漏）。
            lighting3DEnabled = false;
            frameUniforms.lighting = Lighting3DDesc{};
            return;
        }

        frameUniforms.lighting = *desc;
        lighting3DEnabled = true;
    }

    // ==================== 帧 ====================
    RxResult Session::beginFrame()
    {
        if (!runtime || !runtime->device || !surface || !surface->rhi)
        {
            return RxResult::ErrorInvalidHandle;
        }
        if (inFrame)
        {
            runtime->log.error("[rt] rxSessionBeginFrame: previous frame not ended");
            return RxResult::ErrorUnknown;
        }
        // 同一 Runtime 同时只允许一个活动帧。在任何 acquire 之前拦截交错开帧：
        // 否则第二个 Session 会先拿到交换链图像，再被设备层（m_inFrame）拒绝，
        // 那张图像既不提交也不 present，交换链配对被破坏。
        if (runtime->frameSession != nullptr)
        {
            runtime->log.error(
                "[rt] rxSessionBeginFrame: Runtime already has an active frame; "
                "call rxSessionEndFrame on the current Session first. "
                "Multiple windows use one Runtime with N Surfaces rendered in sequence, not interleaved");
            return RxResult::ErrorUnknown;
        }
        // 离屏渲染不需要 acquireNextImage（无交换链）
        const bool isOffscreen = offscreenColorTexture.valid();
        // 离屏目标必须在开帧前补挂深度附件：没有深度缓冲时，GL 的深度测试
        // 恒通过，所有三角面按提交顺序互相覆盖，导出图会出现穿模/内外翻转。
        // 主视口的深度格式由 Surface 报告为 D32Float，这里保持一致，
        // 使离屏与视口复用同一批管线变体。
        if (isOffscreen && !offscreenDepthTexture.valid() && !inFrame)
        {
            if (offscreenWidth > 0 && offscreenHeight > 0)
            {
                RHI::TextureDesc depthDesc;
                depthDesc.width = offscreenWidth;
                depthDesc.height = offscreenHeight;
                depthDesc.format = RHI::Format::D32Float;
                depthDesc.usage = RHI::TextureUsage::DepthStencilAttachment;
                depthDesc.debugName = "RxSessionAutoDepth";
                const RHI::TextureHandle depth = runtime->device->createTexture(depthDesc);
                if (depth.valid())
                {
                    offscreenDepthTexture = depth;
                    ownsOffscreenDepthTexture = true;
                }
                else
                {
                    runtime->log.warn(
                        "[rt] rxSessionBeginFrame: auto depth attachment creation failed, "
                        "depth test will pass unconditionally");
                }
            }
            else
            {
                runtime->log.warn(
                    "[rt] rxSessionBeginFrame: offscreen target has zero extent, depth attachment skipped");
            }
        }
        bool acquiredSwapchainImage = false;
        if (!isOffscreen)
        {
            // GL 后端在 acquireNextImage 内部完成 makeCurrent，宿主不需要也不应该自己做。
            const RHI::RhiResult acquired = surface->rhi->acquireNextImage();
            if (acquired != RHI::RhiResult::Ok)
            {
                // OutOfDate 是正常的窗口尺寸变化，调用方 resize 后重试本帧，不记为错误。
                if (acquired != RHI::RhiResult::ErrorSwapchainOutOfDate)
                {
                    runtime->log.error(
                        "[rt] rxSessionBeginFrame: acquireNextImage failed (%s)",  // acquireNextImage 失败
                        RHI::resultName(acquired));
                }
                return toRxResult(acquired);
            }
            acquiredSwapchainImage = true;
        }

        cmd = runtime->device->beginFrame(surface->rhi);
        if (!cmd)
        {
            runtime->log.error(
                "[rt] rxSessionBeginFrame: device did not return command recorder");
            // 已经 acquire 到的交换链图像不能就这么丢：没提交也没 present，
            // 下一次 acquire 会错位。设备没能开帧时至少把图像归还给交换链。
            if (acquiredSwapchainImage && surface && surface->rhi)
            {
                const RHI::RhiResult presented = surface->rhi->present();
                if (presented != RHI::RhiResult::Ok)
                {
                    runtime->log.error("[rt] rxSessionBeginFrame: failed to present acquired image after "
                                       "beginFrame failure (%s)",
                        RHI::resultName(presented));
                }
            }
            return RxResult::ErrorDeviceLost;
        }

        // 窗口尺寸以 Surface 的实际交换链尺寸为准：宿主可能漏调 rxSurfaceResize。
        // 离屏渲染时用 offscreenWidth/Height。
        const RHI::Extent2D extent =
            isOffscreen ? RHI::Extent2D{ offscreenWidth, offscreenHeight } : surface->rhi->extent();
        if (!isOffscreen)
        {
            surface->width = extent.width;
            surface->height = extent.height;
        }

        // 3D 光照参数上传。必须在 beginRenderPass 之前：Vulkan 不允许在
        // RenderPass 内做缓冲拷贝。每帧无条件重传而不是「脏了才传」——
        // 光照 UBO 由整个 Runtime 共享，多窗口下每个 Session 的参数不同，
        // 按脏标记跳过会让第二个窗口沿用第一个窗口的光照。
        //
        // 关闭光照的 Session 不上传自己的参数，但必须确保中性光照绑定组存在：
        // 管线声明了 (set=0, binding=1)，空绑定是非法的，而且未占用的槽
        // 会沿用上一个 Session 留下的 UBO。中性槽的创建与上传都在此处完成，
        // 不在 render pass 内做缓冲拷贝。
        if (lighting3DEnabled)
        {
            runtime->uploadLighting3D(frameUniforms);
        }
        else
        {
            runtime->ensureLighting3DResources();
        }

        RHI::RenderPassBeginDesc pass{};
        pass.colorAttachmentCount = 1;
        if (isOffscreen)
        {
            // 离屏渲染：使用自定义颜色/深度纹理
            pass.colorAttachments[0].texture = offscreenColorTexture;
            pass.colorAttachments[0].loadOp = RHI::LoadOp::Clear;
            pass.colorAttachments[0].storeOp = RHI::StoreOp::Store;
            pass.colorAttachments[0].clearValue = { clearColor[0], clearColor[1], clearColor[2], clearColor[3] };
            if (offscreenDepthTexture.valid())
            {
                pass.hasDepthAttachment = true;
                pass.depthAttachment.texture = offscreenDepthTexture;
                pass.depthAttachment.loadOp = RHI::LoadOp::Clear;
                pass.depthAttachment.storeOp = RHI::StoreOp::DontCare;
                pass.depthAttachment.clearDepth = 1.0f;
            }
            else
            {
                pass.hasDepthAttachment = false;
            }
        }
        else
        {
            // 交换链渲染：使用当前后备缓冲
            pass.colorAttachments[0].texture = {};
            pass.colorAttachments[0].loadOp = RHI::LoadOp::Clear;
            pass.colorAttachments[0].storeOp = RHI::StoreOp::Store;
            pass.colorAttachments[0].clearValue = { clearColor[0], clearColor[1], clearColor[2], clearColor[3] };
            pass.hasDepthAttachment = surface->hasDepth;
            if (surface->hasDepth)
            {
                pass.depthAttachment.texture = surface->rhi->depthTexture();
                pass.depthAttachment.loadOp = RHI::LoadOp::Clear;
                pass.depthAttachment.storeOp = RHI::StoreOp::DontCare;
                pass.depthAttachment.clearDepth = 1.0f;
            }
        }
        pass.extent = extent;
        pass.debugName = isOffscreen ? "RxSessionPassOffscreen" : "RxSessionPass";

        const RHI::RhiResult began = cmd->beginRenderPass(pass);
        if (began != RHI::RhiResult::Ok)
        {
            runtime->log.error("[rt] rxSessionBeginFrame: beginRenderPass failed (%s)",
                RHI::resultName(began));
            // 设备帧已经开了，必须配对提交，否则后续所有帧都会被判为未配对。
            runtime->device->submitFrame();
            // 已 acquire 的交换链图像同样不能悬空：没有 render pass，
            // 但 present 是归还图像的唯一路径，跳过会破坏 acquire/present 配对。
            if (acquiredSwapchainImage && surface && surface->rhi)
            {
                const RHI::RhiResult presented = surface->rhi->present();
                if (presented != RHI::RhiResult::Ok)
                {
                    runtime->log.error("[rt] rxSessionBeginFrame: failed to present acquired image after "
                                       "beginRenderPass failure (%s)",
                        RHI::resultName(presented));
                }
            }
            cmd = nullptr;
            return toRxResult(began);
        }

        // 瞬态环按 Runtime 计数切段，而不是按 Session。同一 Runtime 同时
        // 只允许一个活动帧，因此每个 Session 开帧都会推进一段；环深度
        // 需要覆盖多窗口顺序提交时的在途帧数。切段发生在 beginRenderPass
        // 成功之后；绕回段 0 时的 waitIdle 策略见 TransientRing::beginFrame。
        runtime->transient.beginFrame();

        RHI::Viewport viewport{};
        viewport.width = static_cast<float>(extent.width);
        viewport.height = static_cast<float>(extent.height);
        cmd->setViewport(viewport);

        stats = FrameStats{};
        drawSequence = 0;

        inFrame = true;
        runtime->frameSession = this;
        return RxResult::Ok;
    }

    RxResult Session::allocTransient(uint64_t sizeBytes, TransientAlloc* out)
    {
        if (!out || sizeBytes == 0)
        {
            return RxResult::ErrorInvalidArgument;
        }
        if (!runtime)
        {
            return RxResult::ErrorInvalidHandle;
        }
        if (!inFrame)
        {
            runtime->log.error(
                "[rt] rxSessionAllocTransient: must be called between BeginFrame/EndFrame");
            return RxResult::ErrorUnknown;
        }
        if (!runtime->transient.allocate(sizeBytes, out))
        {
            return RxResult::ErrorOutOfMemory;
        }
        return RxResult::Ok;
    }

    bool Session::prepareSubmitState(const float* packetViewMatrix, const float* packetViewport, PushConstants* out)
    {
        // 视口：packet.viewport 优先（分屏/子视口场景），否则整个表面
        const bool hasPacketViewport = packetViewport != nullptr && packetViewport[2] > 0.0f && packetViewport[3] > 0.0f;
        const float viewportW = hasPacketViewport ? packetViewport[2] : static_cast<float>(surface->width);
        const float viewportH = hasPacketViewport ? packetViewport[3] : static_cast<float>(surface->height);
        if (hasPacketViewport)
        {
            RHI::Viewport viewport{};
            viewport.x = packetViewport[0];
            viewport.y = packetViewport[1];
            viewport.width = viewportW;
            viewport.height = viewportH;
            cmd->setViewport(viewport);
        }

        // 视图矩阵：packet 内的为本次提交的权威值；全零表示「沿用 Session 的」，
        // 这样只用 rxSessionSetViewMatrix 的调用方无需每次填 packet。
        if (packetViewMatrix == nullptr || isAllZero(packetViewMatrix))
        {
            std::memcpy(out->view, viewMatrix, sizeof(out->view));
        }
        else
        {
            std::memcpy(out->view, packetViewMatrix, sizeof(out->view));
            std::memcpy(viewMatrix, packetViewMatrix, sizeof(viewMatrix));
        }

        // 模型矩阵（可选）：与视图矩阵合并后仍写进同一个 push constant 的 uView，
        // 因此着色器与各后端都不需要知道「模型变换」这件事，顶点也不必在 CPU 上
        // 按模型矩阵重算一遍。见 rxSessionSetModelMatrix。
        if (modelMatrixSet)
        {
            float combined[16];
            multiply4x4(out->view, modelMatrix, combined);
            std::memcpy(out->view, combined, sizeof(out->view));
        }
        out->viewport[0] = viewportW;
        out->viewport[1] = viewportH;
        return hasPacketViewport;
    }

    bool Session::bindCommandState(
        const DrawCommand& command, uint32_t index, DrawStateCache& cache, PushConstants& push)
    {
        const RHI::BufferHandle vertexBuffer = runtime->resolveBuffer(command.vertexBuffer);
        if (!vertexBuffer.valid())
        {
            runtime->log.warn("[rt] command %u has invalid vertex buffer handle, skipped",
                static_cast<unsigned>(index));
            return false;
        }

        // 材质提供缺省线宽/点大小，命令里的非零值覆盖它
        const MaterialDesc* material = command.materialIndex != 0 && command.materialIndex < runtime->materials.size()
            ? &runtime->materials[command.materialIndex]
            : nullptr;
        float lineWidth = command.lineWidth > 0.0f ? command.lineWidth : (material ? material->lineWidth : 1.0f);
        const float pointSize = command.pointSize > 0.0f ? command.pointSize : (material ? material->pointSize : 1.0f);
        if (lineWidth <= 0.0f)
        {
            lineWidth = 1.0f;
        }

        // 线宽属于管线固定状态（Vulkan/Metal 都不能在录制期改），
        // 因此不同线宽必须落到不同管线。量化避免浮点抖动炸开管线数量。
        uint16_t pipelineIndex = command.pipelineIndex;
        if (pipelineIndex == 0)
        {
            pipelineIndex = runtime->resolvePipeline(command.vertexFormat,
                command.space,
                command.topology,
                currentColorFormat(),
                currentDepthFormat(),
                lineWidth);
        }
        else
        {
            // 显式指定了管线：内建管线是按交换链格式预热的，而离屏目标是另一种
            // 格式，3D 表面还多出深度附件格式。管线格式必须与附件格式一致是
            // API 契约，直接把预热那条绑上来会被 Metal 校验层判为 validation
            // error（实测像素仍正确，但属未定义行为）。同格式变体在这里按需
            // 补建；格式一致时是纯查询。
            pipelineIndex = runtime->pipelineWithFormats(pipelineIndex, currentColorFormat(), currentDepthFormat());
        }
        const RHI::PipelineHandle pipeline = runtime->rhiPipeline(pipelineIndex);
        if (!pipeline.valid())
        {
            runtime->log.warn(
                "[rt] command %u has no available pipeline (fmt=%d space=%d topo=%d), skipped",
                static_cast<unsigned>(index),
                static_cast<int>(command.vertexFormat),
                static_cast<int>(command.space),
                static_cast<int>(command.topology));
            return false;
        }

        if (pipelineIndex != cache.boundPipeline)
        {
            cmd->bindPipeline(pipeline);
            cache.boundPipeline = pipelineIndex;
            stats.pipelineSwitches += 1;
            // 换管线后 pushConstant 与绑定组的有效性由后端决定，
            // 统一重推一次比逐后端推理更可靠。
            cache.pushedValid = false;
            cache.boundVertexBuffer = BufferHandle::Invalid;
            cache.boundVertexOffset = UINT64_MAX;
            cache.boundTexture = TextureHandle::Invalid;
            cache.boundLighting = false;
        }

        // 3D 管线的光照绑定组：只有声明了 FrameUniforms 块的管线才绑，
        // 否则 GL 后端会对每条 2D 命令 warn 一次「未声明 binding 1」。
        // 必须绑一个合法的绑定组——空绑定是非法的。光照开启用本帧轮转槽，
        // 关闭则用 Runtime 的中性槽（白色环境光、曝光 1、无方向光），
        // 不会继承其他 Session 留下的参数，也不会读未定义数据。
        if (!cache.boundLighting && runtime->pipelineNeedsLighting3D(pipelineIndex))
        {
            const RHI::BindGroupHandle lightingGroup =
                (lighting3DEnabled && runtime->lightingBindGroup.valid()) ? runtime->lightingBindGroup
                                                                          : runtime->neutralLightingBindGroup;
            if (lightingGroup.valid())
            {
                cmd->bindBindGroup(0, lightingGroup);
                cache.boundLighting = true;
            }
            else
            {
                runtime->log.warn("[rt] 3D pipeline bound but lighting uniforms are unavailable, "
                                  "mesh will render unlit");
            }
        }

        push.pointSize = pointSize;
        // 3D 材质段：无材质时显式复位，否则上一条命令的颜色会泄漏到这条
        // ——同一帧里 2D 命令不读这段，但相邻的两个 3D 网格会串色。
        if (material)
        {
            std::memcpy(push.matDiffuse, material->color, sizeof(push.matDiffuse));
            std::memcpy(push.matAmbient, material->ambient, sizeof(push.matAmbient));
            std::memcpy(push.matSpecular, material->specular, sizeof(push.matSpecular));
            push.matShininess = material->shininess > 0.0f ? material->shininess : 1.0f;
        }
        else
        {
            const PushConstants defaults{};
            std::memcpy(push.matDiffuse, defaults.matDiffuse, sizeof(push.matDiffuse));
            std::memcpy(push.matAmbient, defaults.matAmbient, sizeof(push.matAmbient));
            std::memcpy(push.matSpecular, defaults.matSpecular, sizeof(push.matSpecular));
            push.matShininess = defaults.matShininess;
        }
        // 关闭光照时着色器只走环境项（中性槽白色环境光 + 曝光 1）。
        // 把环境色替换成漫反射色，使「无光照预览」呈现为材质本色平铺，
        // 而不是只读材质 ambient（常为 0 → 纯黑）。2D 管线不读这一段。
        if (!lighting3DEnabled)
        {
            std::memcpy(push.matAmbient, push.matDiffuse, sizeof(push.matAmbient));
        }
        if (!cache.pushedValid || std::memcmp(&cache.pushed, &push, sizeof(push)) != 0)
        {
            cmd->pushConstants(0, kPushConstantBytes, &push);
            cache.pushed = push;
            cache.pushedValid = true;
        }

        // vertexOffset / indexOffset 是**字节**偏移（与 TransientAlloc::offset
        // 同一坐标系），因此直接作为绑定偏移使用。
        // 多段提交里 firstVertex 是相对这个偏移算的，所以批次的 vertexOffset
        // 是整批的基准偏移，而不是其中某一段的起点。
        if (command.vertexBuffer != cache.boundVertexBuffer || command.vertexOffset != cache.boundVertexOffset)
        {
            cmd->bindVertexBuffer(0, vertexBuffer, command.vertexOffset);
            cache.boundVertexBuffer = command.vertexBuffer;
            cache.boundVertexOffset = command.vertexOffset;
        }

        if (command.texture != TextureHandle::Invalid && command.texture != cache.boundTexture)
        {
            const RHI::BindGroupHandle group = runtime->bindGroupForTexture(command.texture);
            if (group.valid())
            {
                cmd->bindBindGroup(0, group);
                cache.boundTexture = command.texture;
            }
            else
            {
                runtime->log.warn(
                    "[rt] command %u has invalid texture handle", static_cast<unsigned>(index));
            }
        }
        return true;
    }

    void Session::recordCommands(const DrawCommand* commands, const uint32_t* order, uint32_t count, PushConstants& push)
    {
        DrawStateCache cache{};

        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t index = order ? order[i] : i;
            const DrawCommand& command = commands[index];
            if (command.vertexCount == 0 && command.indexCount == 0)
            {
                continue;
            }

            if (!bindCommandState(command, index, cache, push))
            {
                continue;
            }

            const uint32_t instanceCount = command.instanceCount == 0 ? 1u : command.instanceCount;
            const bool indexed = command.indexCount > 0 && command.indexType != IndexType::None;

            if (indexed)
            {
                const RHI::BufferHandle indexBuffer = runtime->resolveBuffer(command.indexBuffer);
                if (!indexBuffer.valid())
                {
                    runtime->log.warn(
                        "[rt] command %u declares indexed draw but index buffer handle invalid, skipped",
                        static_cast<unsigned>(index));
                    continue;
                }
                cmd->bindIndexBuffer(indexBuffer, command.indexOffset, toRhiIndexType(command.indexType));
                cmd->drawIndexed(command.indexCount, instanceCount, 0, 0, command.firstInstance);
                accumulateTopologyStats(command.topology, command.indexCount, instanceCount, stats);
            }
            else
            {
                // 这条路径没有批次概念：绑定偏移就是顶点起点，因此 firstVertex 恒为 0
                cmd->draw(command.vertexCount, instanceCount, 0, command.firstInstance);
                accumulateTopologyStats(command.topology, command.vertexCount, instanceCount, stats);
            }

            stats.drawCallCount += 1;
            drawSequence += 1;
        }
    }

    void Session::recordBatches(const ResolvedBatch* batches,
        uint32_t batchCount,
        const RHI::DrawRange* ranges,
        uint32_t rangeCount,
        PushConstants& push)
    {
        DrawStateCache cache{};

        for (uint32_t b = 0; b < batchCount; ++b)
        {
            const ResolvedBatch& batch = batches[b];
            const DrawCommand& command = batch.command;
            if (!bindCommandState(command, b, cache, push))
            {
                continue;
            }

            const uint32_t instanceCount = command.instanceCount == 0 ? 1u : command.instanceCount;

            // 索引绘制不参与多段：索引值是相对 vertexOffset 的绝对值，拼接会让
            // 解释错位，因此它永远独占一个批次（rangeCount == 0）。
            if (batch.rangeCount == 0)
            {
                const RHI::BufferHandle indexBuffer = runtime->resolveBuffer(command.indexBuffer);
                if (!indexBuffer.valid())
                {
                    runtime->log.warn(
                        "[rt] batch %u declares indexed draw but index buffer handle invalid, skipped",
                        static_cast<unsigned>(b));
                    continue;
                }
                cmd->bindIndexBuffer(indexBuffer, command.indexOffset, toRhiIndexType(command.indexType));
                cmd->drawIndexed(command.indexCount, instanceCount, 0, 0, command.firstInstance);
                accumulateTopologyStats(command.topology, command.indexCount, instanceCount, stats);
                stats.drawCallCount += 1;
                drawSequence += 1;
                continue;
            }

            if (batch.rangeBegin + batch.rangeCount > rangeCount)
            {
                runtime->log.error("[rt] batch %u range window [%u,%u) exceeds range table size %u, skipped",
                    static_cast<unsigned>(b),
                    static_cast<unsigned>(batch.rangeBegin),
                    static_cast<unsigned>(batch.rangeBegin + batch.rangeCount),
                    static_cast<unsigned>(rangeCount));
                continue;
            }
            const RHI::DrawRange* batchRanges = ranges + batch.rangeBegin;

            if (batch.rangeCount == 1)
            {
                cmd->draw(batchRanges[0].vertexCount, instanceCount, batchRanges[0].firstVertex, command.firstInstance);
                accumulateTopologyStats(command.topology, batchRanges[0].vertexCount, instanceCount, stats);
            }
            else
            {
                // 一次提交 N 段不连续区间。段数上万时，逐段 draw 的驱动入口与
                // 状态校验开销就是整帧的成本（实测每次约 0.4us）。
                cmd->drawMulti(batchRanges, batch.rangeCount, instanceCount, command.firstInstance);
                // 按段累加统计：LineStrip 每段只画 n-1 条线，不能拿总顶点数算
                for (uint32_t r = 0; r < batch.rangeCount; ++r)
                {
                    accumulateTopologyStats(command.topology, batchRanges[r].vertexCount, instanceCount, stats);
                }
            }

            stats.drawCallCount += 1;
            drawSequence += 1;
        }
    }

    RxResult Session::submit(const DrawPacket& packet)
    {
        if (!runtime || !surface)
        {
            return RxResult::ErrorInvalidHandle;
        }
        if (!inFrame || !cmd)
        {
            runtime->log.error(
                "[rt] rxSessionSubmit: must be called between BeginFrame/EndFrame");
            return RxResult::ErrorUnknown;
        }
        if (packet.commandCount == 0)
        {
            return RxResult::Ok;
        }
        if (!packet.commands)
        {
            return RxResult::ErrorInvalidArgument;
        }

        // 顶点数据必须在任何绘制之前落到 GPU。旧实现把上传散在
        // 每条命令旁边，导致同一段瞬态内存可能在被引用后又被写。
        runtime->transient.flush();
        // 几何仓与瞬态环可以混用（常驻图元 + 预览线在同一帧），
        // 因此这条路径也要先把仓的脏区提交。
        stats.geometryUploadBytes += runtime->flushGeometryStores();

        PushConstants push{};
        const bool restoreViewport = prepareSubmitState(packet.viewMatrix, packet.viewport, &push);

        // 按 sortKey 稳定排序：同键命令保持提交顺序，覆盖层的叠放才可预测。
        sortScratch.resize(packet.commandCount);
        for (uint32_t i = 0; i < packet.commandCount; ++i)
        {
            sortScratch[i] = i;
        }
        const DrawCommand* commands = packet.commands;
        std::stable_sort(sortScratch.begin(), sortScratch.end(), [commands](uint32_t a, uint32_t b) {
            return commands[a].sortKey < commands[b].sortKey;
        });

        recordCommands(commands, sortScratch.data(), packet.commandCount, push);

        if (restoreViewport)
        {
            // 恢复整表面视口，避免影响同帧后续的 Submit
            RHI::Viewport full{};
            full.width = static_cast<float>(surface->width);
            full.height = static_cast<float>(surface->height);
            cmd->setViewport(full);
        }
        return RxResult::Ok;
    }

    RxResult Session::submitDrawList(DrawList* list, const float viewBounds[4])
    {
        return submitDrawListImpl(list, viewBounds, nullptr);
    }

    RxResult Session::submitDrawList3D(DrawList* list, const RxFrustum* frustum)
    {
        return submitDrawListImpl(list, nullptr, frustum);
    }

    RxResult Session::submitDrawListImpl(DrawList* list, const float* viewBounds, const RxFrustum* frustum)
    {
        if (!runtime || !surface)
        {
            return RxResult::ErrorInvalidHandle;
        }
        if (!list)
        {
            return RxResult::ErrorInvalidArgument;
        }
        if (!inFrame || !cmd)
        {
            runtime->log.error(
                "[rt] rxSessionSubmitDrawList: must be called between BeginFrame/EndFrame");
            return RxResult::ErrorUnknown;
        }

        // 常驻几何的脏区在这里一次性提交；瞬态环也要刷，因为同一帧里
        // 覆盖层仍可能走瞬态路径。
        runtime->transient.flush();
        stats.geometryUploadBytes += runtime->flushGeometryStores();

        PushConstants push{};
        const bool restoreViewport = prepareSubmitState(nullptr, nullptr, &push);

        uint32_t culled = 0;
        uint32_t merged = 0;
        const std::vector<ResolvedBatch>& batches = frustum != nullptr ? list->resolveFrustum(frustum, culled, merged)
                                                                       : list->resolve(viewBounds, culled, merged);
        stats.culledCommandCount += culled;
        stats.mergedDrawCount += merged;

        // resolve 已按 sortKey 排好序并完成成批，这里不需要再排一次——
        // 「每帧不重排」正是保留式列表相对 DrawPacket 的收益所在。
        // 成批之后一次提交覆盖多段不连续区间，draw call 数与命令数解耦。
        const std::vector<RHI::DrawRange>& ranges = list->resolvedRanges();
        recordBatches(batches.data(),
            static_cast<uint32_t>(batches.size()),
            ranges.data(),
            static_cast<uint32_t>(ranges.size()),
            push);

        if (restoreViewport)
        {
            RHI::Viewport full{};
            full.width = static_cast<float>(surface->width);
            full.height = static_cast<float>(surface->height);
            cmd->setViewport(full);
        }
        return RxResult::Ok;
    }

    RxResult Session::endFrame()
    {
        if (!runtime || !runtime->device)
        {
            return RxResult::ErrorInvalidHandle;
        }
        if (!inFrame)
        {
            runtime->log.error("[rt] rxSessionEndFrame: no beginFrame this frame");
            return RxResult::ErrorUnknown;
        }

        if (cmd)
        {
            cmd->endRenderPass();
        }
        const RHI::RhiResult submitted = runtime->device->submitFrame();

        stats.transientBytesUsed = runtime->transient.usedBytesThisFrame();
        stats.gpuMemoryBytes = runtime->device->gpuMemoryUsageBytes();

        // 瞬态环的容量该给多大，是个需要实测回答的问题：Metal 下 Runtime 在
        // 2D/3D 之间共享，transientBufferBytes 因此必须两边同源，不能靠猜
        // （收口前就是 2D 64MB / 3D 128MB 的无依据分叉）。这里在用量真的逼近
        // 容量时报一条——只在跨过 75% 的那一帧报一次，不是逐帧刷屏；溢出路径
        // 另有更重的告警（TransientRing::allocate）。
        if (!transientBudgetWarned && runtime->transient.capacityBytes() > 0 &&
            stats.transientBytesUsed * 4ull >= runtime->transient.capacityBytes() * 3ull)
        {
            transientBudgetWarned = true;
            runtime->log.warn("[rt] transient ring usage reached 75%% of segment capacity: this frame %llu / %llu bytes "
                              "(peak %llu). Consider raising RuntimeDesc::transientBufferBytes if pressure persists",
                static_cast<unsigned long long>(stats.transientBytesUsed),
                static_cast<unsigned long long>(runtime->transient.capacityBytes()),
                static_cast<unsigned long long>(runtime->transient.highWaterBytes()));
        }

        // 呈现与提交分离：多窗口时可以先各自 submitFrame，再统一 present。
        // 离屏渲染模式不需要 present（无交换链）。
        RHI::RhiResult presented = RHI::RhiResult::Ok;
        const bool isOffscreen = offscreenColorTexture.valid();
        if (!isOffscreen && surface && surface->rhi)
        {
            presented = surface->rhi->present();
        }

        inFrame = false;
        cmd = nullptr;
        frameId += 1;
        if (runtime->frameSession == this)
        {
            runtime->frameSession = nullptr;
        }

        if (submitted != RHI::RhiResult::Ok)
        {
            runtime->log.error("[rt] rxSessionEndFrame: submitFrame failed (%s)",
                RHI::resultName(submitted));
            return toRxResult(submitted);
        }
        if (presented != RHI::RhiResult::Ok)
        {
            if (presented != RHI::RhiResult::ErrorSwapchainOutOfDate)
            {
                runtime->log.error("[rt] rxSessionEndFrame: present failed (%s)",
                    RHI::resultName(presented));
            }
            return toRxResult(presented);
        }
        return RxResult::Ok;
    }

    RxResult Session::readPixels(
        int32_t x, int32_t y, uint32_t width, uint32_t height, void* outBytes, uint64_t outByteCapacity)
    {
        // 交换链渲染必须在帧内读取；离屏渲染由 readPixelsFromTexture 处理
        return readPixelsImpl(
            offscreenColorTexture.valid() ? offscreenColorTexture : surface->rhi->currentColorTexture(),
            x,
            y,
            width,
            height,
            outBytes,
            outByteCapacity,
            surface->rhi->colorFormat(),
            true);
    }

    RxResult Session::readPixelsFromTexture(RHI::TextureHandle texture,
        int32_t x,
        int32_t y,
        uint32_t width,
        uint32_t height,
        void* outBytes,
        uint64_t outByteCapacity)
    {
        if (!runtime || !runtime->device)
        {
            return RxResult::ErrorInvalidHandle;
        }
        if (!texture.valid())
        {
            return RxResult::ErrorInvalidArgument;
        }
        if (!outBytes || width == 0 || height == 0)
        {
            return RxResult::ErrorInvalidArgument;
        }

        // 离屏纹理读取不要求在帧内，但需要同步等待
        return readPixelsImpl(texture, x, y, width, height, outBytes, outByteCapacity, RHI::Format::RGBA8Unorm, false);
    }

    RxResult Session::readPixelsImpl(RHI::TextureHandle texture,
        int32_t x,
        int32_t y,
        uint32_t width,
        uint32_t height,
        void* outBytes,
        uint64_t outByteCapacity,
        RHI::Format format,
        bool requireInFrame)
    {
        if (!runtime || !runtime->device)
        {
            return RxResult::ErrorInvalidHandle;
        }
        if (!outBytes || width == 0 || height == 0)
        {
            return RxResult::ErrorInvalidArgument;
        }
        if (requireInFrame && !inFrame)
        {
            // EndFrame 之后后备缓冲已交给呈现，内容不再保证有效。
            // 这里报错而不是「尽力读一次」：读到上一帧或空白画面
            // 比明确失败更难排查。
            runtime->log.error("[rt] rxSessionReadPixels: must be called before EndFrame");
            return RxResult::ErrorUnknown;
        }

        constexpr uint64_t kBytesPerPixel = 4;
        const uint64_t required = static_cast<uint64_t>(width) * height * kBytesPerPixel;
        if (outByteCapacity < required)
        {
            runtime->log.error("[rt] rxSessionReadPixels: output buffer too small (need %llu, got %llu)",
                static_cast<unsigned long long>(required),
                static_cast<unsigned long long>(outByteCapacity));
            return RxResult::ErrorInvalidArgument;
        }

        if (!texture.valid())
        {
            runtime->log.error("[rt] rxSessionReadPixels: invalid texture handle");
            return RxResult::ErrorInvalidArgument;
        }

        // 已录制的绘制必须先落到附件上才能读到。GL 下 readTexture 内部
        // 会做同步读回，但命令仍可能停在驱动队列里。
        if (cmd)
        {
            cmd->endRenderPass();
        }
        // Metal 的帧命令在 present 前只是 CPU 侧编码，waitIdle 只等「已提交」
        // 的缓冲——不清帧就读，blit 会与未提交的绘制重排，读到上一帧内容
        // （§4.11）。flushFrameCommands 把帧命令提前 commit 并等待完成；
        // GL 后端命令流隐式同步，默认实现为空操作。
        runtime->device->flushFrameCommands();
        runtime->device->waitIdle();

        RHI::Rect2D region{};
        region.x = x;
        region.y = y;
        region.width = width;
        region.height = height;

        uint32_t rowPitch = 0;
        const RHI::RhiResult read = runtime->device->readTexture(texture, region, outBytes, outByteCapacity, &rowPitch);

        // 读回后必须重开 RenderPass：EndFrame 会无条件 endRenderPass，
        // 不重开就变成未配对的 end，后端会报错并把整帧判废。
        if (cmd && requireInFrame)
        {
            // 光照 UBO 不用在这里重传：本帧的内容在 BeginFrame 里已经写好，
            // 帧内没有任何接口能改它（setLighting3D 只写 CPU 侧的 frameUniforms）。
            RHI::RenderPassBeginDesc pass{};
            pass.colorAttachmentCount = 1;
            pass.colorAttachments[0].texture =
                offscreenColorTexture.valid() ? offscreenColorTexture : RHI::TextureHandle{};
            // Load 而不是 Clear：本帧已画好的内容不能被清掉
            pass.colorAttachments[0].loadOp = RHI::LoadOp::Load;
            pass.colorAttachments[0].storeOp = RHI::StoreOp::Store;
            pass.hasDepthAttachment = offscreenDepthTexture.valid() || surface->hasDepth;
            if (offscreenDepthTexture.valid())
            {
                pass.depthAttachment.texture = offscreenDepthTexture;
                pass.depthAttachment.loadOp = RHI::LoadOp::Load;
                pass.depthAttachment.storeOp = RHI::StoreOp::DontCare;
            }
            else if (surface->hasDepth)
            {
                pass.depthAttachment.texture = surface->rhi->depthTexture();
                pass.depthAttachment.loadOp = RHI::LoadOp::Load;
                pass.depthAttachment.storeOp = RHI::StoreOp::DontCare;
            }
            pass.extent = offscreenColorTexture.valid() ? RHI::Extent2D{ offscreenWidth, offscreenHeight }
                                                        : surface->rhi->extent();
            pass.debugName = "RxSessionPassAfterReadback";
            cmd->beginRenderPass(pass);
        }

        if (read != RHI::RhiResult::Ok)
        {
            runtime->log.error("[rt] rxSessionReadPixels: readTexture failed (%s)",
                RHI::resultName(read));
            return toRxResult(read);
        }

        // 契约是「恒 RGBA8、左上原点、rowPitch = width * 4」。
        // 后端返回的行距不同（对齐）时按契约压紧，交换链是 BGRA 时换通道，
        // 否则调用方要为每个后端各写一份解释代码。
        const uint32_t tight = width * static_cast<uint32_t>(kBytesPerPixel);
        auto* bytes = static_cast<uint8_t*>(outBytes);
        if (rowPitch != 0 && rowPitch != tight)
        {
            for (uint32_t row = 1; row < height; ++row)
            {
                std::memmove(
                    bytes + static_cast<size_t>(row) * tight, bytes + static_cast<size_t>(row) * rowPitch, tight);
            }
        }

        if (format == RHI::Format::BGRA8Unorm || format == RHI::Format::BGRA8Srgb)
        {
            for (uint64_t i = 0; i < required; i += kBytesPerPixel)
            {
                std::swap(bytes[i], bytes[i + 2]);
            }
        }
        return RxResult::Ok;
    }

    RxResult Session::setRenderTarget(
        RHI::TextureHandle colorTexture, RHI::TextureHandle depthTexture, uint32_t width, uint32_t height)
    {
        if (!runtime || !runtime->device)
        {
            return RxResult::ErrorInvalidHandle;
        }
        if (inFrame)
        {
            runtime->log.error(
                "[rt] rxSessionSetRenderTarget: must be called after EndFrame");
            return RxResult::ErrorUnknown;
        }

        // 目标未变化且调用方仍不提供深度时保留已挂载的自动深度，避免每次
        // 截图/导出都重建一张同尺寸深度纹理；尺寸或颜色附件变了就重建。
        const bool keepAutoDepth = ownsOffscreenDepthTexture && !depthTexture.valid() &&
            colorTexture.valid() && colorTexture == offscreenColorTexture &&
            width == offscreenWidth && height == offscreenHeight;
        if (ownsOffscreenDepthTexture && !keepAutoDepth)
        {
            releaseAutoDepthTexture();
        }
        offscreenColorTexture = colorTexture;
        if (!keepAutoDepth)
        {
            offscreenDepthTexture = depthTexture;
        }
        offscreenWidth = width;
        offscreenHeight = height;

        // runtime->log.debug("[rt] Session render target set: color=%s depth=%s %ux%u",
        //     colorTexture.valid() ? "valid" : "swapchain",
        //     depthTexture.valid() ? "valid" : "none",
        //     width,
        //     height);
        return RxResult::Ok;
    }

    void Session::releaseAutoDepthTexture()
    {
        if (ownsOffscreenDepthTexture && offscreenDepthTexture.valid() && runtime && runtime->device)
        {
            runtime->device->destroyTexture(offscreenDepthTexture);
            offscreenDepthTexture = {};
        }
        ownsOffscreenDepthTexture = false;
    }

    RxResult Session::queryVisibility(
        const float* aabbs, uint32_t aabbCount, const float viewBounds[4], VisibilityResult* out)
    {
        if (!out || !out->indices || !aabbs || !viewBounds)
        {
            return RxResult::ErrorInvalidArgument;
        }
        out->count = 0;
        if (aabbCount == 0 || out->capacity == 0)
        {
            return RxResult::Ok;
        }

        // aabbs 为紧凑排列的 (minX, minY, maxX, maxY)；viewBounds 同布局。
        // 纯 CPU 的矩形相交，不涉及 GPU——放在 DLL 内只是为了让调用方
        // 少写一份公式，语义上它不属于渲染。
        const float viewMinX = viewBounds[0];
        const float viewMinY = viewBounds[1];
        const float viewMaxX = viewBounds[2];
        const float viewMaxY = viewBounds[3];

        for (uint32_t i = 0; i < aabbCount; ++i)
        {
            const float* box = aabbs + static_cast<size_t>(i) * 4;
            const bool disjoint = box[2] < viewMinX || box[0] > viewMaxX || box[3] < viewMinY || box[1] > viewMaxY;
            if (disjoint)
            {
                continue;
            }
            if (out->count >= out->capacity)
            {
                // 容量不足不是错误：调用方按 count == capacity 判断是否需要扩容重试。
                if (runtime)
                {
                    runtime->log.warn(
                        "[rt] rxSessionQueryVisibility: output capacity %u full, results truncated",
                        out->capacity);
                }
                break;
            }
            out->indices[out->count] = i;
            out->count += 1;
        }
        return RxResult::Ok;
    }
}  // namespace Render::RT::detail