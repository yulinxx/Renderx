// 3D 网格片元 / P3N3
//
// Blinn-Phong，三方向光（主光/补光/轮廓光）+ 环境项 + 视角补光。
// 光照放在 DLL 内而不是烘进顶点色：高光是视角相关的，烘进顶点意味着
// 相机一动就要重传全部顶点（十万面网格每帧数 MB），或者干脆没有高光。
//
// 材质来自 PushConstants 的 3D 段（per-draw），光照来自 FrameUniforms（per-pass）。
// 这个分工的理由见 rx_lighting_3d.glsl 的注释。
//
// **本文件逐项对齐宿主原 m_meshProgram 的片元逻辑**（RenderWidget3D::initPrograms）。
// 迁移的目标是把裸 GL 收进 DLL，不是顺手改画面：四处容易"顺手改好"的地方
// 都刻意保留了原语义，各自的理由写在下面。
#version 330 core

#include "rx_push_constants.glsl"
#include "rx_lighting_3d.glsl"

in vec3 vWorldPos;
in vec3 vNormal;

out vec4 FragColor;

/// 网格材质的默认光泽度，与 Engine3D 的 SyMeshEntity::shininess 默认值保持一致。
/// 设置页的光泽度是这个基准的倍率：取默认值时倍率为 1，高光与只按材质算相同。
const float rxDefaultShininess = 32.0;

/// 单个方向光的漫反射 + 高光贡献。enabled 为 0 时整条支路跳过。
///
/// litAmount 是该光源"照亮了多少"的标量（与材质无关），供视角补光判断
/// 这一面是否还需要补：主光已经打满的面，补光不再叠加。
vec3 rxShadeDirectional(RxDirectionalLight light, vec3 normal, vec3 viewDir, out float litAmount)
{
    litAmount = 0.0;
    if (light.enabled == 0u)
    {
        return vec3(0.0);
    }

    vec3 lightDir = normalize(light.direction);

    // 双面光照取 abs(dot) 而不是"把法线翻向视线"：CAD 导出的网格绕序与法线
    // 都不可靠（见 Lighting3D.h 的说明），abs 让正反面一视同仁；翻法线的做法
    // 在自交/开放曲面上会沿视线方向出现明暗突变。
    float ndotl = (uDoubleSided != 0u) ? abs(dot(normal, lightDir))
                                       : max(dot(normal, lightDir), 0.0);
    vec3 result = uMatDiffuse.rgb * light.color * (light.intensity * ndotl);
    // 用 Rec.601 亮度把光色折成标量：彩色光（比如暖色主光）也要参与"是否已照亮"的判断
    litAmount = light.intensity * dot(light.color, vec3(0.299, 0.587, 0.114)) * ndotl;

    // 高光不按 ndotl > 0 门控：双面模式下 dot 为负的面同样要有高光，
    // 门控会让背面高光整片消失。
    if (uSpecularEnabled != 0u)
    {
        vec3 halfway = normalize(lightDir + viewDir);
        // 传 0（零初始化的 Lighting3DDesc）按基准处理，否则高光会被拉成一片糊
        float shininessBase = uLightingShininess > 0.0 ? uLightingShininess : rxDefaultShininess;
        float shininess = max(uMatShininess * (shininessBase / rxDefaultShininess), 1.0);
        float spec = pow(max(dot(normal, halfway), 0.0), shininess);
        result += uMatSpecular * light.color * (spec * light.intensity * uSpecularIntensity);
    }
    return result;
}

/// 视角补光强度：只填暗部，受光面不叠加。
///
/// 主光/补光/轮廓光都是**世界空间**固定方向：模型转到背光面时，那一片只剩
/// 环境光（材质 ambient 0.2 × 强度 0.3 ≈ 0.06），深腔与侧壁基本看不出形状。
/// 视角补光的方向恒为「表面 → 相机」，所以无论怎么转，正在看的那一面总有光。
///
/// 关键在 litAmount：直接叠加会让本来已经受光的面过曝（主光 1.0 + 补光 0.35
/// 就已经超过 1）。这里按 (1 - 已照亮量) 衰减，等效于"阴影里的填充光"：
///   - 受光面 litAmount≈1 → 补光贡献 0，画面与不加补光时完全一致；
///   - 背光面 litAmount≈0 → 补光满强度，暗部抬到能看清形状。
float rxViewLightAmount(vec3 normal, vec3 viewDir, float litAmount)
{
    if ((uLightingFlags & 1u) == 0u || uViewLightIntensity <= 0.0)
    {
        return 0.0;
    }
    float ndotv = (uDoubleSided != 0u) ? abs(dot(normal, viewDir))
                                       : max(dot(normal, viewDir), 0.0);
    // 掠射角（ndotv→0）本来就是轮廓，补光跟着淡出，避免边缘发糊
    float fill = clamp(1.0 - litAmount, 0.0, 1.0);
    return uViewLightIntensity * fill * ndotv;
}

void main()
{
    // 退化法线兜底：导入网格里存在零长法线，normalize 会得到 NaN，
    // 整个三角面变成黑洞。给一个固定朝向比 NaN 好排查。
    vec3 normal = vNormal;
    if (!(dot(normal, normal) > 1e-6))
    {
        normal = vec3(0.0, 0.0, 1.0);
    }
    normal = normalize(normal);

    // 视线方向同理：相机恰好落在表面上时 uViewPos - vWorldPos 为零向量
    vec3 viewDir = uViewPos - vWorldPos;
    if (!(dot(viewDir, viewDir) > 1e-6))
    {
        viewDir = vec3(0.0, 0.0, 1.0);
    }
    else
    {
        viewDir = normalize(viewDir);
    }

    vec3 color = vec3(0.0);
    if (uAmbientEnabled != 0u)
    {
        color += uMatAmbient * uAmbientColor * uAmbientIntensity;
    }

    // 三盏灯累加的同时记录"已照亮量"，交给视角补光做衰减
    float litAmount = 0.0;
    float lightAmount = 0.0;
    color += rxShadeDirectional(uKeyLight, normal, viewDir, lightAmount);
    litAmount += lightAmount;
    color += rxShadeDirectional(uFillLight, normal, viewDir, lightAmount);
    litAmount += lightAmount;
    color += rxShadeDirectional(uRimLight, normal, viewDir, lightAmount);
    litAmount += lightAmount;

    // 视角补光只走漫反射，不产生高光：高光会随相机移动"黏"在模型表面，
    // 观察雕刻面时会盖掉刀纹的明暗层次。
    color += uMatDiffuse.rgb * rxViewLightAmount(normal, viewDir, litAmount);

    // 顺序是先曝光再抬下限，不能调换：亮度下限的语义是"最终画面不低于这个亮度"，
    // 若先抬下限再乘曝光，曝光 < 1 时下限会被一起压掉，暗腔重新变黑。
    color *= uExposure;
    // 抬成中性灰而不是按材质色抬：材质色乘下限会让深色件的暗面仍旧接近黑，
    // 而这个参数存在的唯一目的就是看清深腔/窄槽的形状。
    color = max(color, vec3(uMinBrightness));

    FragColor = vec4(color, uMatDiffuse.a);
}
