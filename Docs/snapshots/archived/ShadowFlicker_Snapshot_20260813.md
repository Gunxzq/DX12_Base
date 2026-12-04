# 阴影频闪排查快照 — 2026-08-13

> 状态：**剔除层内容已回退（2026-08-13 用户，保证正常运行）——阴影频闪/资源管理排查暂停待重开**
> 固有认知：**场景加载后相机数据（位置/视锥）在移动前无效**（未初始化/未应用渲染）——静止时无内容
> （候选集 coarse=0 属固有，非回归；大纲实体存在但渲染不触发，相机移动后才激活）
> 相关：`Docs/architecture/culling/S7_ShadowCulling.md`（阴影剔除架构 + 实施记录）、
> `Docs/architecture/core/SingleFrameStep.md`（单帧步进定案——错乱绘制拿错误帧方案）、
> `Docs/todos/BlockExpandCache_Replan.md`（块展开缓存失效重规划）

## 〇、当前状态（2026-08-13 更新）

- **剔除层内容已回退**（CullData RingBuffer 化 / 桶偏移 RingBuffer 等——用户操作，保证正常运行）
- **候选集全空（coarse=0）为固有已知问题**：相机数据移动前无效 → 静止无渲染内容（非回归）
- GridManager 崩溃（相机运动时）仍存在——连带资源管理问题，待专项
- 阴影频闪排查（hash 验证）暂停——待重开（需先解决相机数据初始化/候选集空前提）

## 一、排查链（量化证据驱动）

| 环节 | 证据 | 结论 |
|:--|:--|:--|
| **候选集 hash**（Editor CullDone，coarseHash/candidatesHash 实体 id 求和） | 静止 10 采样点**完全恒定**（coarse=24/candidates=20 hash 不变） | **分发输入确定** |
| **[InstanceCulling][Verify]** | visible=620 / total=803 (77.2%) 恒定 | GPU 可见数稳定 |
| **[ShadowArgsHash][Diag]**（shadowIndirectArgs 前部 readback 求和） | 静止 hash **变化**：427a8→40a86→41c6e（候选集确定后仍变） | **阴影 CS 输出不稳定**（输入确定但输出变） |
| 三帧 RingBuffer 审计 | bucketOffsetsUp 已 RingBuffer（3 帧）✅；**CullData 固定地址每帧 Map 重写（不滚动）❌** | CullData 跨帧竞争（GPU 落后 ≤3 帧时被覆盖）——频闪最可疑根因 |

## 二、修复清单（2026-08-13 实施）

| # | 修复 | 说明 |
|:--|:--|:--|
| 1 | **CullData RingBuffer 化** | m_cullDataBuffer 容量 ×kBucketOffsetsRingFrames（8 帧）+ `Upload(frameResMgr, frameIdx)` 段滚动写入 + `CreateCullDataSRV(segmentBase)`（SRV FirstElement 按段偏移 @816 已支持）+ CullingLayer 门面转发 m_bucketOffsetsFrameIdx；kCullDataCapacity 移 public（C2248） |
| 2 | **bucketOffsetsUp 3→8 帧放大** | kBucketOffsetsRingFrames=8（public 常量）+ 容量 ×8 + SetFlatInstances 取模 %8 |
| 3 | **适配器性能最高** | D3D12FeatureChecker CreateDevice -1 分支自动选 DedicatedVideoMemory 最大（MX330 独显——集显压力大 GPU 状态不稳定嫌疑）；显式 index 优先 |
| 4 | **候选集 + shadowIndirectArgs hash 日志** | 运行时观察静止确定性（RenderDoc 抓帧时刻 CPU/GPU 变慢异常不可见——改运行时 hash） |
| 5 | **块展开能力恢复** | 注释验证结论：块展开是实例主要来源（注释后实例 total=2）→ 恢复 |

## 三、待验证（编译运行后）

1. **`[ShadowArgsHash][Diag]` 静止 hash 是否转恒定**（此前 427a8→40a86→41c6e）——恒定 = CullData 跨帧覆盖根因坐实；仍变 = 剩余同类嫌疑（bucketArgsUp/shadowFrustumsUp 每帧 Map）
2. **频闪是否消除**（CullData/bucketOffsetsUp RingBuffer 化组合修复）
3. **GridManager 崩溃**（@158 Unmap——连带，非本链路）：排除越界（cbSize 256>112B）与已释放句柄悬垂（状态机保护）；根因在资源管理其他问题，留待资源生命周期专项或单帧步进（SingleFrameStep.md）单独定位

## 四、错乱绘制上下文（已知问题关联）

- 实体错乱仅相机运动时（块展开/桶归属随相机变化）；阴影错乱静止也持续十几帧 + 位置不对（输入确定但输出变——本次 CullData 跨帧覆盖修复）
- 定案：SingleFrameStep.md（2026-08-11）——拿错误帧定位低频偶发错乱（RenderDoc 抓帧时刻异常不可见的替代路径）
