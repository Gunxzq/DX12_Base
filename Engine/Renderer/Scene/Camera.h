#pragma once

#include <DirectXMath.h>
#include <cstdint>

using namespace DirectX;

// 投影类型枚举
enum class ProjectionType : uint8_t {
    Perspective, // 透视投影（3D 游戏常用）
    Orthographic // 正交投影（UI、2D、编辑器常用）
};

// 相机结构体：纯数据容器 (POD)
struct Camera {
    // 显式声明默认构造函数
    Camera() = default;

    ProjectionType Type = ProjectionType::Perspective;

    // 透视参数
    float FOV = XMConvertToRadians(60.0f); // 垂直视场角
    float AspectRatio = 16.0f / 9.0f;

    // 正交参数
    float OrthoSize = 10.0f; // 正交视图的高度一半

    // 通用裁剪面（2026-08-12 定案：渲染 < 剔除，双裁剪面分离——行业标准）
    // 注意：以下为**上限 + 推荐默认值**，具体场景（室内/开放世界）可按需调小
    float NearPlane = 0.5f;
    float FarPlane = 2500.0f;     // 渲染视锥远平面上限（紧，投影矩阵/深度缓冲/SSAO——实际画图边界）
    float CullFarPlane = 4500.0f; // 剔除视锥远平面上限（宽，CPU/L2 GPU 剔除——计算可见列表边界）

    XMFLOAT3 Position = {0.0f, 0.0f, 0.0f};
    XMFLOAT3 Rotation = {0.0f, 0.0f, 0.0f}; // Pitch, Yaw, Roll (弧度)

    // 相机运动预测（用于剔除延迟补偿）
    XMFLOAT3 Velocity = {0.0f, 0.0f, 0.0f};     // 当前帧速度（米/秒）
    XMFLOAT3 PrevPosition = {0.0f, 0.0f, 0.0f}; // 上一帧位置

    // 相机基向量（龙书风格，手动维护，避免欧拉角万向节死锁）
    XMFLOAT3 Forward = {0.0f, 0.0f, 1.0f}; // Look direction
    XMFLOAT3 Up = {0.0f, 1.0f, 0.0f};      // Up direction
    XMFLOAT3 Right = {1.0f, 0.0f, 0.0f};   // Right direction

    XMMATRIX ViewMatrix;
    XMMATRIX ProjMatrix;
    XMMATRIX ViewProjMatrix;
    XMMATRIX InverseView;
    XMMATRIX InverseProj;
    XMMATRIX InverseViewProj;
    XMMATRIX PrevViewProjMatrix;

    // ── TAA 抖动（2026-12-02）──
    // ProjMatrix/ViewProjMatrix 是**抖动后**的（渲染用）；下面两份是未抖动版本，供 TAA 重投影。
    XMMATRIX ProjectionUnjittered;   // 未抖动投影
    XMMATRIX ViewProjUnjittered;     // 未抖动 ViewProj（当前帧）
    XMMATRIX PrevViewProjUnjittered; // 未抖动 ViewProj（上一帧）
    // 抖动量（**NDC 单位**，已含像素→NDC 换算）；
    float JitterX = 0.0f, JitterY = 0.0f;         // 当前帧
    float PrevJitterX = 0.0f, PrevJitterY = 0.0f; // 上一帧（TAA 抵消位移用）

    struct {
        bool bFollowTarget : 1;   // 是否跟随某个实体（第三人称）
        bool bLockPitch : 1;      // 是否锁定俯仰角（FPS 常用）
        bool bSmoothMovement : 1; // 是否启用位置平滑插值
    } Flags;

    XMFLOAT3 TargetOffset = {0.0f, 2.0f, -5.0f};
};