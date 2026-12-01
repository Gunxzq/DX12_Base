#include "Frustum.h"
#include "Renderer/Scene/Camera.h"
#include "Renderer/Scene/LightManager/LightResourceTypes.h"
#include "Renderer/RHI/DepthConvention.h" // Reversed-Z 投影封装（禁止直接调 XMMatrix*LH）
#include <cmath>

namespace DX12Engine::Renderer {

namespace {
constexpr int PLANE_LEFT = 0;   // 左平面
constexpr int PLANE_RIGHT = 1;  // 右平面
constexpr int PLANE_BOTTOM = 2; // 下平面
constexpr int PLANE_TOP = 3;    // 上平面
constexpr int PLANE_NEAR = 4;   // 近平面
constexpr int PLANE_FAR = 5;    // 远平面

// 角点索引
constexpr int CORNER_NEAR_BL = 0; // 近平面左下
constexpr int CORNER_NEAR_BR = 1; // 近平面右下
constexpr int CORNER_NEAR_TL = 2; // 近平面左上
constexpr int CORNER_NEAR_TR = 3; // 近平面右上
constexpr int CORNER_FAR_BL = 4;  // 远平面左下
constexpr int CORNER_FAR_BR = 5;  // 远平面右下
constexpr int CORNER_FAR_TL = 6;  // 远平面左上
constexpr int CORNER_FAR_TR = 7;  // 远平面右上

void NormalizePlanes(Frustum &out) {
    // planes 是 XMFLOAT4（与 GPU 侧 ViewFrustumData 布局一致），读写必须显式 load/store
    for (auto &plane : out.planes) {
        DirectX::XMVECTOR p = DirectX::XMPlaneNormalize(DirectX::XMLoadFloat4(&plane));
        DirectX::XMStoreFloat4(&plane, p);
    }
}

void ComputePlanesFromCorners(Frustum &out) {
    using namespace DirectX;

    // 从角点构建平面，法线方向指向视锥体内部。
    //
    // 使用 XMVector3Cross 计算法线，然后自动校正方向：
    // 取视锥体中心点（near/far 中心的均值），若法线指向远离中心点则取反。
    //
    // 平面方程: N·P + d = 0，正半空间（N·P + d > 0）为内部。

    auto load = [](const XMFLOAT3 &f) { return XMLoadFloat3(&f); };

    // 视锥体中心点（用于判断法线方向）
    XMVECTOR nearC = load(out.nearCenter);
    XMVECTOR farC = load(out.farCenter);
    XMVECTOR frustumCenter = XMVectorScale(XMVectorAdd(nearC, farC), 0.5f);

    auto buildPlane = [&](XMVECTOR A, XMVECTOR B, XMVECTOR C) -> XMVECTOR {
        XMVECTOR edge1 = XMVectorSubtract(B, A);
        XMVECTOR edge2 = XMVectorSubtract(C, A);
        XMVECTOR normal = XMVector3Cross(edge1, edge2);
        // 确保法线指向视锥体内部：从 A 指向 frustumCenter 应与法线同向
        XMVECTOR toCenter = XMVectorSubtract(frustumCenter, A);
        XMVECTOR dotVal = XMVector3Dot(normal, toCenter);
        if (XMVectorGetX(dotVal) < 0.0f) {
            normal = XMVectorNegate(normal);
        }
        return XMPlaneFromPointNormal(A, normal);
    };

    // 左平面
    XMStoreFloat4(&out.planes[PLANE_LEFT], buildPlane(load(out.corners[CORNER_NEAR_BL]),
                                                      load(out.corners[CORNER_FAR_BL]),
                                                      load(out.corners[CORNER_NEAR_TL])));
    // 右平面
    XMStoreFloat4(&out.planes[PLANE_RIGHT], buildPlane(load(out.corners[CORNER_NEAR_BR]),
                                                       load(out.corners[CORNER_NEAR_TR]),
                                                       load(out.corners[CORNER_FAR_BR])));
    // 下平面
    XMStoreFloat4(&out.planes[PLANE_BOTTOM], buildPlane(load(out.corners[CORNER_NEAR_BL]),
                                                        load(out.corners[CORNER_NEAR_BR]),
                                                        load(out.corners[CORNER_FAR_BL])));
    // 上平面
    XMStoreFloat4(&out.planes[PLANE_TOP], buildPlane(load(out.corners[CORNER_NEAR_TL]),
                                                     load(out.corners[CORNER_FAR_TL]),
                                                     load(out.corners[CORNER_NEAR_TR])));
    // 近平面
    XMStoreFloat4(&out.planes[PLANE_NEAR], buildPlane(load(out.corners[CORNER_NEAR_BL]),
                                                      load(out.corners[CORNER_NEAR_BR]),
                                                      load(out.corners[CORNER_NEAR_TL])));
    // 远平面
    XMStoreFloat4(&out.planes[PLANE_FAR], buildPlane(load(out.corners[CORNER_FAR_BL]),
                                                     load(out.corners[CORNER_FAR_TL]),
                                                     load(out.corners[CORNER_FAR_BR])));

    NormalizePlanes(out);
}

} // namespace

void FrustumUtils::BuildFromLight(Frustum &out, const Light &light) {
    DirectX::XMVECTOR pos = DirectX::XMLoadFloat4(&light.Position);
    DirectX::XMVECTOR dir = DirectX::XMLoadFloat4(&light.Direction);
    DirectX::XMVECTOR up = DirectX::XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);

    // 防止 up 向量与 dir 平行（退化情况）
    if (fabsf(DirectX::XMVectorGetX(DirectX::XMVector3Dot(dir, up))) > 0.99f)
        up = DirectX::XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f);

    float range = light.Range > 0.0f ? light.Range : 50.0f;

    DirectX::XMMATRIX view, proj;

    // 光源类型：0=方向光, 1=点光, 2=聚光
    if (light.Type == 0.0f) {
        // 方向光：正交投影（位置通常无意义，使用默认远平面大值）
        DirectX::XMVECTOR lightPos = DirectX::XMVectorSubtract(pos, DirectX::XMVectorScale(dir, range * 2.0f));
        view = DirectX::XMMatrixLookAtLH(lightPos, pos, up);
        proj = Depth::OrthographicLH(range, range, 0.1f, range * 3.0f);
    } else if (light.Type == 2.0f) {
        // 聚光：透视投影，FOV 为固定 45°（或可使用 SpotPower 推导）
        view = DirectX::XMMatrixLookAtLH(pos, DirectX::XMVectorAdd(pos, dir), up);
        proj = Depth::PerspectiveFovLH(XMConvertToRadians(45.0f), 1.0f, 0.1f, range);
    } else {
        // 点光（Type==1）：默认使用 90° 透视投影，面向一个面（相当于 6 面立方体贴图的一个面）
        view = DirectX::XMMatrixLookAtLH(pos, DirectX::XMVectorAdd(pos, dir), up);
        proj = Depth::PerspectiveFovLH(XM_PIDIV2, 1.0f, 0.1f, range);
    }

    DirectX::XMMATRIX viewProj = DirectX::XMMatrixMultiply(view, proj);
    BuildFromMatrix(out, viewProj);

    // 光源视锥没有 HZB
    out.hzbIndex = 0xFFFFFFFF;
    out.hzbMipCount = 0;

    // 截面尺寸元数据（FrustumUtils::GetSectionSize 依赖）：
    // 方向光 = 正交投影（截面沿轴恒定）；点光/聚光 = 透视（截面随距顶点线性放大）
    if (light.Type == 0.0f) {
        DirectX::XMVECTOR apex = DirectX::XMVectorSubtract(pos, DirectX::XMVectorScale(dir, range * 2.0f));
        DirectX::XMStoreFloat3(&out.apexPos, apex);
        out.isOrtho = true;
    } else {
        out.apexPos = {light.Position.x, light.Position.y, light.Position.z};
        out.isOrtho = false;
    }
    out.nearDist = 0.1f; // 与上面三处投影矩阵的 NearZ 保持一致
}

void FrustumUtils::BuildFromCamera(Frustum &out, const Camera &cam) {

    // 1. 获取坐标基向量（相机内部维护）
    DirectX::XMVECTOR pos = DirectX::XMLoadFloat3(&cam.Position);
    DirectX::XMVECTOR fwd = DirectX::XMLoadFloat3(&cam.Forward);
    DirectX::XMVECTOR up = DirectX::XMLoadFloat3(&cam.Up);

    // 2. 计算近/远平面（剔除远平面使用 CullFarPlane）
    float nearZ = cam.NearPlane;
    float farZ = cam.CullFarPlane;

    // 3. 构建视图矩阵
    DirectX::XMMATRIX view = DirectX::XMMatrixLookAtLH(pos, DirectX::XMVectorAdd(pos, fwd), up);

    // 4. 根据相机类型构建投影矩阵
    DirectX::XMMATRIX proj;
    if (cam.Type == ProjectionType::Orthographic) {
        // 【正交模式】使用 OrthoSize 和 AspectRatio 计算宽高
        float orthoWidth = cam.OrthoSize * cam.AspectRatio;
        proj = Depth::OrthographicLH(orthoWidth, cam.OrthoSize, nearZ, farZ);
    } else {
        // 【透视模式】默认路径
        proj = Depth::PerspectiveFovLH(cam.FOV, cam.AspectRatio, nearZ, farZ);
    }

    // 5. 组合矩阵并调用通用构建方法（复用 BuildFromMatrix 提取平面）
    DirectX::XMMATRIX viewProj = DirectX::XMMatrixMultiply(view, proj);
    BuildFromMatrix(out, viewProj);

    // 6. 截面尺寸元数据（FrustumUtils::GetSectionSize 依赖）：顶点 = 相机位置，
    //    近平面距离 = nearZ，透视/正交决定截面是否随距离放大
    out.apexPos = cam.Position;
    out.nearDist = nearZ;
    out.isOrtho = (cam.Type == ProjectionType::Orthographic);
}

void FrustumUtils::BuildFromMatrix(Frustum &out, const DirectX::XMMATRIX &viewProj) {
    // Gribb/Hartmann 方法从 View-Projection 矩阵提取平面
    //
    // 标准 Gribb/Hartmann 公式为 OpenGL 右手系设计：
    //   左 = row3+row0, 右 = row3-row0, 下 = row3+row1, 上 = row3-row1,
    //   近 = row3+row2, 远 = row3-row2
    //
    // 对于 DX 左手系 XMMatrixPerspectiveFovLH：
    //   - 近平面直接用 row2（因为 DX 映射 Z 到 [0,1]）
    //   - 左平面符号需要取反：-(row3+row0)
    //   - 其他平面保持与标准公式一致
    //
    // 验证方法：使用 DX 内置 BoundingCreateFromMatrix 进行交叉验证。
    //
    // 参考：https://www8.cs.umu.se/kurser/5DV051/HT12/lab/plane_extraction.pdf
    //       Lengyel, "Oblique View Frustums for Shadow Maps and Other Tricks"

    // 提取矩阵行
    DirectX::XMVECTOR row0 = viewProj.r[0];
    DirectX::XMVECTOR row1 = viewProj.r[1];
    DirectX::XMVECTOR row2 = viewProj.r[2];
    DirectX::XMVECTOR row3 = viewProj.r[3];

    // 左平面: -(row3 + row0) — DX 左手系修正
    DirectX::XMStoreFloat4(&out.planes[PLANE_LEFT], DirectX::XMVectorNegate(DirectX::XMVectorAdd(row3, row0)));
    // 右平面: row3 - row0
    DirectX::XMStoreFloat4(&out.planes[PLANE_RIGHT], DirectX::XMVectorSubtract(row3, row0));
    // 下平面: row3 + row1
    DirectX::XMStoreFloat4(&out.planes[PLANE_BOTTOM], DirectX::XMVectorAdd(row3, row1));
    // 上平面: row3 - row1
    DirectX::XMStoreFloat4(&out.planes[PLANE_TOP], DirectX::XMVectorSubtract(row3, row1));
    // 近平面: row2 (DX 投影映射 Z 到 [0,1])
    DirectX::XMStoreFloat4(&out.planes[PLANE_NEAR], row2);
    // 远平面: row3 - row2
    DirectX::XMStoreFloat4(&out.planes[PLANE_FAR], DirectX::XMVectorSubtract(row3, row2));

    // 归一化所有平面
    NormalizePlanes(out);

    // 2026-08-13 修复（阴影全白根因，S7_ShadowCulling.md）：Gribb/Hartmann 提取假设
    // 透视投影（近平面=row2、左平面取反等 DX 修正），而方向光阴影用【正交投影】
    // （XMMatrixOrthographicOffCenterLH）→ 提取的平面方向/位置错误 → CS FrustumCullSphere
    // 全失败（内部点 d 恒负）→ shadowIndirectArgs InstanceCount=0 → ExecuteIndirect 空调用
    // → 阴影图全白（RenderDoc 导出实证 IndirectDrawIndexed(<N, 0>)）。
    //
    // 2026-11-01：原先这里还有一段“逐平面按内部点翻转法线”的修正，现由本函数末尾的
    // ComputePlanesFromCorners 统一接管（叉积建平面 + 中心点定向 + 归一化），
    // 因此该翻转块已删除，避免两套定向逻辑同时作用于 planes。
    DirectX::XMVECTOR det = DirectX::XMVectorZero();
    DirectX::XMMATRIX invVP = DirectX::XMMatrixInverse(&det, viewProj);
    if (DirectX::XMVector4Equal(det, DirectX::XMVectorZero()) == false) {
        // 2026-08-14（多视锥粗筛 §3.5 必要补充）：填充角点/近远中心——QueryFrustumInternal
        // 依赖 GetCorners 计算 AABB 格子范围 + GetNearCenter/GetFarCenter 做锥形预筛。
        // 此前 BuildFromMatrix 只填 planes（Gribb/Hartmann），m_corners 保持默认零值 →
        // 光源视锥（Editor 用 BuildFromMatrix 构建）粗筛 AABB 退化为中心一点 → 查询错乱。
        // 用逆 VP 变换 NDC 立方体 8 角点（DX 左手系 Z∈[0,1]）得到世界角点（透视/正交均适用）。
        auto unproject = [&invVP](float ndcX, float ndcY, float ndcZ) {
            DirectX::XMVECTOR p = DirectX::XMVector4Transform(DirectX::XMVectorSet(ndcX, ndcY, ndcZ, 1.0f), invVP);
            return DirectX::XMVectorDivide(p, DirectX::XMVectorSplatW(p));
        };
        DirectX::XMVECTOR nc = unproject(0.0f, 0.0f, 0.0f); // 近平面中心
        DirectX::XMVECTOR fc = unproject(0.0f, 0.0f, 1.0f); // 远平面中心
        DirectX::XMStoreFloat3(&out.nearCenter, nc);
        DirectX::XMStoreFloat3(&out.farCenter, fc);
        DirectX::XMStoreFloat3(&out.corners[CORNER_NEAR_BL], unproject(-1.0f, -1.0f, 0.0f));
        DirectX::XMStoreFloat3(&out.corners[CORNER_NEAR_BR], unproject(1.0f, -1.0f, 0.0f));
        DirectX::XMStoreFloat3(&out.corners[CORNER_NEAR_TL], unproject(-1.0f, 1.0f, 0.0f));
        DirectX::XMStoreFloat3(&out.corners[CORNER_NEAR_TR], unproject(1.0f, 1.0f, 0.0f));
        DirectX::XMStoreFloat3(&out.corners[CORNER_FAR_BL], unproject(-1.0f, -1.0f, 1.0f));
        DirectX::XMStoreFloat3(&out.corners[CORNER_FAR_BR], unproject(1.0f, -1.0f, 1.0f));
        DirectX::XMStoreFloat3(&out.corners[CORNER_FAR_TL], unproject(-1.0f, 1.0f, 1.0f));
        DirectX::XMStoreFloat3(&out.corners[CORNER_FAR_TR], unproject(1.0f, 1.0f, 1.0f));

        // ── 权威路径（2026-11-01，对齐大型引擎做法）──
        // 由【世界空间角点】重建 6 个平面（叉积求法线 + 中心点朝内定向 + 归一化），
        // 覆盖上面 Gribb/Hartmann 行提取的结果。
        //
        // 为什么必须换：行提取的正确性依赖矩阵存储约定。DirectXMath 是行主序 + 行向量
        // （clip = p × M），平面应为【列】组合（col3 ± col0/col1/col2）；用行时 LookAt 的
        // 平移项落在 row3，相机离世界原点越远 row3 模长越大、row0/row1/row2 相对可忽略，
        // 于是 LEFT/RIGHT/BOTTOM/TOP/FAR 五个平面趋于共线 → 视锥退化成薄板 → 剔除几乎全灭。
        // 实测（shadow_test，37 个实例）：p0≈p1≈p2≈p3≈p5≈(0.85,0.353,0.391,0.391)，
        // 只有 NEAR 独立，GPU 侧 gVisibleCount=2。
        //
        // 角点法只依赖世界坐标，与行/列约定无关，透视与正交统一适用。
        ComputePlanesFromCorners(out);
    }

    DirectX::XMStoreFloat4x4(&out.viewProj, viewProj);
}

ViewFrustumData FrustumUtils::ToViewFrustumData(const Frustum &frustum) {
    ViewFrustumData data = {};
    // 1. 拷贝 6 个平面
    for (int i = 0; i < 6; ++i)
        data.planes[i] = frustum.planes[i];

    // 2. 拷贝 viewProj
    data.viewProj = frustum.viewProj;

    // 3. 拷贝元数据（如果是光源，lightPosRange 需要在别处填充）
    data.hzbIndex = frustum.hzbIndex;
    data.hzbMipCount = frustum.hzbMipCount;
    data.viewBit = frustum.viewBit;
    data.ViewFrustumDataPad0 = 0;

    return data;
}

// ========================================================================
// 沿中心轴的截面尺寸（锥形遍历预筛用）
// ========================================================================
//
// 2026-11-01 重写：旧实现（class Frustum::GetSectionSize）依赖 _DEBUG 下的 m_params，
// 非调试分支 widthAtDist/heightAtDist 从未赋值、函数尾部又无条件清零 → 恒返回 0/0。
// 也就是说 SpatialHashGrid 里 4 处「沿视线切分的锥形预筛」一直拿 0 在跑（等于永久停用）。
//
// 新实现只用 POD 自带数据：近平面 8 角点给出近截面 W/H，apexPos + nearDist 给出顶点距离。
//   - 透视：截面按相似三角形随距顶点距离线性放大  W(d) = Wnear * d / nearDist
//   - 正交：截面沿中心轴恒定                      W(d) = Wnear
// 元数据未标定（apexPos/nearDist 未填、角点未填充）时返回 0/0，调用方必须跳过预筛。

void FrustumUtils::GetSectionSize(const Frustum &f, float depth, float &outWidth, float &outHeight) {
    outWidth = 0.0f;
    outHeight = 0.0f;

    // 元数据未标定 或 截面落在顶点之前（含 depth<=0）
    if (f.nearDist <= 1e-6f || depth <= 1e-6f)
        return;

    using namespace DirectX;

    // 近截面尺寸（角点布局：0-3 近平面 BL/BR/TL/TR，4-7 远平面）
    const XMVECTOR nBL = XMLoadFloat3(&f.corners[CORNER_NEAR_BL]);
    const XMVECTOR nBR = XMLoadFloat3(&f.corners[CORNER_NEAR_BR]);
    const XMVECTOR nTL = XMLoadFloat3(&f.corners[CORNER_NEAR_TL]);
    const float nearW = XMVectorGetX(XMVector3Length(XMVectorSubtract(nBR, nBL)));
    const float nearH = XMVectorGetX(XMVector3Length(XMVectorSubtract(nTL, nBL)));

    // 角点未填充（BuildFromMatrix 的逆 VP 分支失败）→ 禁用预筛，退化为保守遍历
    if (nearW <= 1e-6f || nearH <= 1e-6f)
        return;

    if (f.isOrtho) {
        outWidth = nearW;
        outHeight = nearH;
        return;
    }

    const float k = depth / f.nearDist;
    outWidth = nearW * k;
    outHeight = nearH * k;
}

} // namespace DX12Engine::Renderer