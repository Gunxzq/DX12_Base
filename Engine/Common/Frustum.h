#pragma once

#include <DirectXMath.h>
#include <cstdint>

// Camera 的真实定义在全局命名空间（Renderer/Scene/Camera.h 全文未包 namespace）。
// 前向声明必须与真实定义同处全局作用域：若写进 DX12Engine::Renderer，会在该命名空间内
// 注入一个永不完整的幻影类型，遮蔽全局 ::Camera（C++ 非限定名查找一旦命中本层声明即停止
// 向外层搜索），导致所有在 Renderer 作用域内按值持有 Camera 的成员报 C2079。
struct Camera;

namespace DX12Engine::World {
struct Light; // 光照资源类型已迁入 World（LightResourceTypes.h）
} // namespace DX12Engine::World

namespace DX12Engine::Renderer {

struct ViewFrustumData {
    DirectX::XMFLOAT4 planes[6];     // 当前视口的视锥平面
    DirectX::XMFLOAT4X4 viewProj;    // 当前视口矩阵（用于 HZB 投影和光源锥体）
    DirectX::XMFLOAT4 lightPosRange; // 光源位置 xyz + 范围 w（可选，供点光剔除优化）
    uint32_t hzbIndex;               // 对应 HZB 的 Slice 索引；0xFFFFFFFF = 无HZB（如阴影）
    uint32_t hzbMipCount;            // 该 HZB 的 Mip 层级数；0 = 禁用
    uint32_t viewBit;                // 该视口对应的位掩码（如 1u << 5）
    uint32_t ViewFrustumDataPad0;    // Padding 补齐（4B）
};

// 纯粹的视锥几何数据（POD，无行为，无生命周期）
struct Frustum {
    DirectX::XMFLOAT4 planes[6];  // 6 个视锥平面
    DirectX::XMFLOAT3 corners[8]; // 8 个角点
    DirectX::XMFLOAT3 nearCenter;
    DirectX::XMFLOAT3 farCenter;
    DirectX::XMFLOAT4X4 viewProj; // 视口的 ViewProj 矩阵（用于 HZB 投影）

    // 用于 GPU 剔除的元数据（视口管理器分配）
    uint32_t hzbIndex = 0xFFFFFFFF;
    uint32_t hzbMipCount = 0;
    uint32_t viewBit = 0;

    // ===== 截面尺寸推导元数据（FrustumUtils::GetSectionSize 用；CPU 侧，不进 GPU 上传结构）=====
    // 视锥顶点：透视 = 相机/光源位置（锥角汇聚点）；正交 = 近平面中心
    DirectX::XMFLOAT3 apexPos = {0.0f, 0.0f, 0.0f};
    float nearDist = 0.0f; // 顶点 → 近平面距离；<=0 = 未标定（GetSectionSize 返回 0，调用方跳过锥形预筛）
    bool isOrtho = false;  // 正交视锥：截面尺寸沿中心轴恒定（不随距离放大）
};

// 纯工具函数（无状态，只做数学变换）
namespace FrustumUtils {

void BuildFromCamera(Frustum &out, const Camera &cam);
void BuildFromLight(Frustum &out, const World::Light &light);
void BuildFromMatrix(Frustum &out, const DirectX::XMMATRIX &viewProj);
ViewFrustumData ToViewFrustumData(const Frustum &f);

/// 沿视锥中心轴、距顶点 depth 处的截面宽高（世界单位）
/// @param depth 从 apexPos 沿 nearCenter→farCenter 轴量的距离（不是到相机的任意距离）
/// @note 输出 0/0 表示元数据未标定（apexPos/nearDist 未填）或 depth 在顶点之前——
///       调用方必须跳过锥形预筛、退化为保守遍历，不得据此剔除任何东西
void GetSectionSize(const Frustum &f, float depth, float &outWidth, float &outHeight);

} // namespace FrustumUtils
} // namespace DX12Engine::Renderer