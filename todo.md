### 现存问题记录（2026-08-26）

---

#### 一、已定位但未完全解决的核心问题

**1. RingBuffer 回绕后描述符（SRV/UAV）未及时刷新**
- **根因**：描述符（`FirstElement`）在创建时基于当时的物理偏移计算，回绕后数据写到新的物理地址，但描述符仍指向旧偏移，导致 GPU 读到错误数据。
- **已修复部分**：描述符已改为每帧幂等重建（`Upload` 在 `FrameSync` 中 `SetCullData` 后执行），日志确认时序正确。
- **遗留风险**：如果未来有新的 RingBuffer 消费者，必须同样遵循“分配 → Set地址 → Upload重建描述符”的时序。

---

#### 二、资源获取与匹配隐患

**2. `GetBufferResource` 与地址可能不匹配**
- 当前实现中，`Upload` 使用 `frameResMgr->GetBufferResource("CullData")` 获取资源，但 `m_cullDataAddr` 可能属于其他段（如扩容后 `currentSegment` 改变）。
- **潜在问题**：如果 `Allocate` 失败复用旧地址，但 `GetBufferResource` 返回新段，会导致描述符指向错误资源。
- **建议**：添加按地址查找资源的方法，或用 `m_cullDataRes`（`SetCullData` 传入）代替。

**3. 扩容时地址切换的同步问题**
- 扩容后，`FrameResourceManager::currentSegment` 更新，但 `CullingRenderer` 中缓存的 `m_cullDataAddr` 等可能仍是旧段地址（如果分配失败复用了旧值）。
- **建议**：分配成功后立即更新 `m_cullDataAddr`，并确保 `GetBufferResource` 返回匹配的资源。

---

#### 三、数据残留与零初始化

**4. RingBuffer 回绕后残留数据**
- 回绕后，物理偏移 0 处可能残留旧帧数据，虽然描述符重建后指向新数据，但 UAV 缓冲（如 `DrawCommandsUAV`）的部分区域可能未被完全覆盖，导致间接绘制参数中包含垃圾值。
- **建议**：在回绕分支中，对 `m_mappedData`（UPLOAD 堆）清零；对 DEFAULT 堆，使用 `ClearUnorderedAccessViewUint` 或 `CopyBufferRegion` 从零缓冲覆盖。

---

#### 四、LightManager 的独立 RingBuffer 问题

**5. LightManager 内部 RingBuffer 回收失效**
- `LightManager::UpdateAndUpload` 中调用 `Reclaim(fence)` 使用当前帧 `fence`（未完成），导致回收无效。
- 已通过外部 `BeginFrame(completedFence)` 修复，但 `LightManager` 仍每帧可能分配 `LightConstants`（由于 `m_lightDirty` 被错误置脏）。
- **建议**：确保 `RebuildShadowConstants` 不再置脏 `m_lightDirty`，并检查 `SetAmbientLight` 等是否每帧无条件置脏。

---

#### 五、架构与代码质量

**6. 描述符重建与分配逻辑分散**
- 当前 `Upload` 在 `Immediate` 和 `FrameSync` 两个地方调用，虽然已移除 `Immediate` 中的调用，但架构上仍易混淆。
- **建议**：统一在 `FrameSync` 中完成所有 RingBuffer 分配、地址设置、描述符重建，避免时序依赖。

**7. 缺乏自动化验证**
- 没有单元测试或集成测试来验证 RingBuffer 回绕、扩容、描述符重建的正确性。
- **建议**：添加模拟测试，检查 `byteOffset` 是否按 stride 对齐，以及回绕后 `firstElement` 是否正确。

---

#### 六、性能与优化

**8. 每帧全量重建描述符的性能开销**
- 当前每帧重建所有描述符（CullData、DrawCommandsUAV、CompactInstanceData、段表 SRV），可能造成 CPU 开销。
- **建议**：仅当分配地址变化时重建（但逻辑复杂），或接受当前开销。

---

### 优先级建议

1. **高**（影响正确性）：资源匹配、数据残留、LightManager 回收。
2. **中**（影响稳定性）：扩容同步、描述符重建统一。
3. **低**（优化）：性能开销、自动化测试。