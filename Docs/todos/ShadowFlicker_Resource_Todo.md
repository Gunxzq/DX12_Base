# 阴影频闪 + 资源管理待办（2026-08-13）

> 状态：**剔除层内容已回退（用户 2026-08-13）——排查暂停待重开**
> 关联：`Docs/snapshots/ShadowFlicker_Snapshot_20260813.md`（排查链快照，含固有认知：相机数据移动前无效→
> 静止候选集空属固有）、`Docs/architecture/culling/S7_ShadowCulling.md`（实施记录）、
> `Docs/architecture/core/SingleFrameStep.md`（单帧步进定案）

## 〇、当前状态（2026-08-13）

- **剔除层内容已回退**（CullData RingBuffer 化 / 桶偏移 RingBuffer 等——用户操作，保证正常运行）
- **候选集全空（coarse=0）为固有已知问题**：相机数据（位置/视锥）移动前无效 → 静止无渲染内容
  （大纲实体存在但渲染不触发，相机移动后才激活）——**重开排查前需先解决相机数据初始化前提**
- GridManager 崩溃（相机运动时）仍存在——连带资源管理问题

## 一、阴影频闪验证（暂停待重开）

- [ ] **重开前提**：解决"相机数据移动前无效"——场景加载后相机数据初始化/应用（静止即有候选集）
- [ ] **验证 `[ShadowArgsHash][Diag]` 静止 hash 恒定**（CullData/bucketOffsetsUp RingBuffer 化重开后）：
      - [ ] hash 转恒定 → CullData 跨帧覆盖根因坐实（频闪消除）
      - [ ] hash 仍变 → 剩余同类嫌疑：**bucketArgsUp / shadowFrustumsUp**（每帧 Map 覆盖，未 RingBuffer）——
            按同模式 RingBuffer 化（对齐 kBucketOffsetsRingFrames）
- [ ] **频闪消除确认**（静止观察 + 相机运动）
- [ ] 若频闪仍存且 hash 恒定 → 转查渲染消费侧（ExecuteIndirect/PSO 状态）或实施 SingleFrameStep.md 单帧步进拿错误帧

## 二、资源管理（连带问题，非阴影链路）

- [ ] **GridManager::UpdateAndUpload@158 Unmap 崩溃**（连带受害者）：已排除越界（cbSize 256>112B）与
      已释放句柄悬垂（GpuResourceManager 状态机保护）；根因在资源管理其他问题——待资源生命周期专项
      （GpuResourceManager 句柄池与设备重建/资源释放时序审计）或单帧步进单独定位
- [ ] **每帧 Map 覆盖缓冲盘点**（RingBuffer 化后续项）：bucketArgsUp（SetBucketDrawArgs）、
      shadowFrustumsUp（Editor 阴影收集块）——与 bucketOffsetsUp/CullData 同类跨帧竞争风险，
      统一评估 RingBuffer 化

## 三、既有待办（延续）

- [ ] 块展开缓存重规划（`BlockExpandCache_Replan.md`）——引用化后缓存失效，需独立重规划
      （2026-08-10 定案，优先任务）
- [ ] SSR 验证（`SSR_Todo.md`）——kSsrCompositeEnabled=false 回退止损，待重开验证
