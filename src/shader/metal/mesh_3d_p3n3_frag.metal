// 3D 网格 / P3N3 —— 片段阶段，Blinn-Phong 光照
//
// 与 GLSL 版（src/shader/mesh_3d_p3n3.frag）逐行对应。两端画面必须一致：
// 同一个模型在 Windows（GL）与 macOS（Metal）上换后端不该变样，因此这里的
// 每个取舍都对齐 GLSL 版的注释，不要单边"顺手改好"。
//
// 光照模型：
//   - 环境光：uAmbientColor * uAmbientIntensity
//   - 三个方向光（Key/Fill/Rim）：Lambert 漫反射 + Blinn-Phong 高光
//   - 视角补光：方向 = 表面→相机，只填暗部（见 rxViewLightAmount）
//   - 材质：pc.uMatDiffuse（漫反射）+ pc.uMatAmbient（环境系数）+ pc.uMatSpecular（高光颜色/指数）

#include <metal_stdlib>
using namespace metal;

#include "rx_push_constants.metal"

// 顶点着色器输出
struct RxFragmentIn
{
    float4 position [[position]];
    float3 vNormal;
    float3 vWorldPos;
};

// 与顶点着色器一致的 FrameUniforms 定义。
// 布局约束同 mesh_3d_p3n3_vert.metal / rx_push_constants.metal：
// MSL 标量不共享 float3 尾槽，「vec3+同槽标量」一律用 float4 承载。
struct RxDirectionalLight
{
    float4 directionAndEnabled;  // offset 0：xyz=direction，w=enabled(uint 位模式)
    float4 colorAndIntensity;    // offset 16：xyz=color，w=intensity
};
static_assert(sizeof(RxDirectionalLight) == 32, "RxDirectionalLight must be 32 bytes");

struct FrameUniforms
{
    float4 uAmbientColorEnabled;   // offset 0：xyz=ambientColor，w=ambientEnabled
    float uAmbientIntensity;       // offset 16
    uint uDoubleSided;             // offset 20
    uint uSpecularEnabled;         // offset 24
    float uSpecularIntensity;      // offset 28

    RxDirectionalLight uKeyLight;   // offset 32
    RxDirectionalLight uFillLight;  // offset 64
    RxDirectionalLight uRimLight;   // offset 96

    float4 uViewPosMinBrightness;  // offset 128：xyz=viewPos，w=minBrightness
    float uExposure;               // offset 144
    float uLightingShininess;      // offset 148：设置页"光泽度"，默认 32 即 1 倍
    float uViewLightIntensity;     // offset 152：视角补光强度
    uint uLightingFlags;           // offset 156：bit0 = 视角补光启用
};
static_assert(sizeof(FrameUniforms) == 160, "FrameUniforms must be 160 bytes, same as Lighting3DDesc");

/// 网格材质的默认光泽度，与 GLSL 版 rxDefaultShininess 一致
constant float rxDefaultShininess = 32.0;

struct RxShadeResult
{
    float3 color;
    /// 该光源"照亮了多少"的标量（与材质无关），供视角补光判断是否还需要补
    float litAmount;
};

/// 计算一个方向光的贡献。
///
/// 双面语义：由调用方按 [[front_facing]] 把背面法线翻向观察者（见 fs_main），
/// 这里只做 max(N·L, 0)。GLSL 版走的是另一条路（|N·L|），两端只在
/// "正面朝前、光在背后"这一种情形下结论不同 —— 这是迁移时就存在的差异，
/// 不是本次引入；Metal 侧由 Mesh3DDoubleSidedLightsBackFacingQuad 与
/// Mesh3DLightingFollowsLightDirection 锁着，改动前请先确认两端的取舍。
RxShadeResult rxShadeDirectional(float3 N, float3 V, float3 L,
                                 float3 lightColor, float lightIntensity,
                                 float3 matDiffuse, float3 matSpecular, float matShininess,
                                 bool specularEnabled, float specularIntensity,
                                 float shininessBase)
{
    RxShadeResult out;
    out.color = float3(0.0);

    float diffuse = max(dot(N, L), 0.0);

    out.color = matDiffuse * lightColor * (lightIntensity * diffuse);
    // Rec.601 亮度把光色折成标量，彩色光同样参与"是否已照亮"的判断
    out.litAmount = lightIntensity * dot(lightColor, float3(0.299, 0.587, 0.114)) * diffuse;

    // 高光不按 NdotL > 0 门控（同 GLSL 版），且必须乘 uSpecularIntensity：
    // 漏掉它会让设置页的"高光强度"在 Metal 上完全失效。
    if (specularEnabled)
    {
        float3 H = normalize(V + L);
        float NdotH = max(dot(N, H), 0.0);
        // 传 0（零初始化的 Lighting3DDesc）按基准处理，否则高光会被拉成一片糊
        float base = shininessBase > 0.0 ? shininessBase : rxDefaultShininess;
        float shininess = max(matShininess * (base / rxDefaultShininess), 1.0);
        float spec = pow(NdotH, shininess);
        out.color += matSpecular * lightColor * (spec * lightIntensity * specularIntensity);
    }
    return out;
}

/// 视角补光：方向恒为「表面 → 相机」，按 (1 - 已照亮量) 衰减，只填暗部。
/// 与 GLSL 版 rxViewLightAmount 完全一致。
///
/// 注意 MSL 里 FrameUniforms 的成员不是全局变量（GLSL 的无实例名 uniform 块是），
/// 所以强度与标志位必须显式传进来。
///
/// 与 GLSL 版 rxViewLightAmount 的 ndotv 判定保持一致：双面模式下取 |N·V|
/// （法线已按 front_facing 翻过，abs 只是兜住"相机贴到表面内部"的退化情形），
/// 单面模式取 max(N·V, 0)，背向相机的面不吃补光。
float rxViewLightAmount(float3 N, float3 V, float litAmount, float viewLightIntensity,
                        uint lightingFlags, bool doubleSided)
{
    if ((lightingFlags & 1u) == 0u || viewLightIntensity <= 0.0)
    {
        return 0.0;
    }
    float facing = doubleSided ? abs(dot(N, V)) : max(dot(N, V), 0.0);
    float fill = clamp(1.0 - litAmount, 0.0, 1.0);
    return viewLightIntensity * fill * facing;
}

fragment float4 fs_main(RxFragmentIn in [[stage_in]],
                        constant RxPushConstants& pc [[buffer(30)]],
                        // set=0/binding=1 → Metal buffer index 17（见
                        // metalCommon.h 的 kMetalBindGroupBufferBase 约定）
                        constant FrameUniforms& frame [[buffer(17)]],
                        bool frontFacing [[front_facing]])
{
    // 退化法线兜底：导入网格里存在零长法线，normalize 得到 NaN 会让整个三角面
    // 变成黑洞。GLSL 版有同样的护栏，这里不能省。
    float3 N = in.vNormal;
    if (!(dot(N, N) > 1e-6))
    {
        N = float3(0.0, 0.0, 1.0);
    }
    N = normalize(N);

    // 视线方向同理：相机恰好落在表面上时差向量为零
    float3 toEye = frame.uViewPosMinBrightness.xyz - in.vWorldPos;
    float3 V = (dot(toEye, toEye) > 1e-6) ? normalize(toEye) : float3(0.0, 0.0, 1.0);

    // 从 float4 同槽字段解包：xyz 是向量、w 是标量（uint 标志位按位重解释）
    const bool ambientEnabled = as_type<uint>(frame.uAmbientColorEnabled.w) != 0;
    const float3 ambientColor = frame.uAmbientColorEnabled.xyz;
    const float minBrightness = frame.uViewPosMinBrightness.w;
    const bool doubleSided = frame.uDoubleSided != 0;
    const bool specularEnabled = frame.uSpecularEnabled != 0;

    // 双面光照：背面把法线翻向观察者，而不是让整片变黑。
    // Metal 没有 gl_FrontFacing 内置变量，正面朝向通过片元函数的
    // [[front_facing]] 参数传入；何为正面由管线的 frontFacingWinding 决定。
    if (doubleSided && !frontFacing)
    {
        N = -N;
    }

    // 材质参数
    float3 matDiffuse = pc.uMatDiffuse.rgb;
    float3 matAmbient = pc.uMatAmbient.rgb;  // xyz only
    float3 matSpecular = pc.uMatSpecular.rgb;
    float shininess = pc.uMatSpecular.w;

    // 初始化颜色
    float3 color = float3(0.0);

    // 环境光
    if (ambientEnabled)
    {
        color += matAmbient * ambientColor * frame.uAmbientIntensity;
    }

    // 三个方向光
    float litAmount = 0.0;
    if (as_type<uint>(frame.uKeyLight.directionAndEnabled.w) != 0)
    {
        RxShadeResult r = rxShadeDirectional(N, V, normalize(frame.uKeyLight.directionAndEnabled.xyz),
                                             frame.uKeyLight.colorAndIntensity.xyz,
                                             frame.uKeyLight.colorAndIntensity.w,
                                             matDiffuse, matSpecular, shininess,
                                             specularEnabled, frame.uSpecularIntensity,
                                             frame.uLightingShininess);
        color += r.color;
        litAmount += r.litAmount;
    }

    if (as_type<uint>(frame.uFillLight.directionAndEnabled.w) != 0)
    {
        RxShadeResult r = rxShadeDirectional(N, V, normalize(frame.uFillLight.directionAndEnabled.xyz),
                                             frame.uFillLight.colorAndIntensity.xyz,
                                             frame.uFillLight.colorAndIntensity.w,
                                             matDiffuse, matSpecular, shininess,
                                             specularEnabled, frame.uSpecularIntensity,
                                             frame.uLightingShininess);
        color += r.color;
        litAmount += r.litAmount;
    }

    if (as_type<uint>(frame.uRimLight.directionAndEnabled.w) != 0)
    {
        RxShadeResult r = rxShadeDirectional(N, V, normalize(frame.uRimLight.directionAndEnabled.xyz),
                                             frame.uRimLight.colorAndIntensity.xyz,
                                             frame.uRimLight.colorAndIntensity.w,
                                             matDiffuse, matSpecular, shininess,
                                             specularEnabled, frame.uSpecularIntensity,
                                             frame.uLightingShininess);
        color += r.color;
        litAmount += r.litAmount;
    }

    // 视角补光：只走漫反射，不产生高光（理由同 GLSL 版）
    color += matDiffuse * rxViewLightAmount(N, V, litAmount,
                                           frame.uViewLightIntensity, frame.uLightingFlags,
                                           doubleSided);

    // 顺序必须与 GLSL 版一致：先曝光，再抬下限。
    // 反过来的话曝光 < 1 时下限会被一起压掉，暗腔重新变黑。
    color *= frame.uExposure;
    color = max(color, float3(minBrightness));

    // 透明度来自材质 alpha
    return float4(color, pc.uMatDiffuse.a);
}
