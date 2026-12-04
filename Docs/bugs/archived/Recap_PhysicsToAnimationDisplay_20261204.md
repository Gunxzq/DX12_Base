# 复盘：从接入物理系统 → 今日角色动画展示（跨阶段问题链）

> 日期：2026-12-04　范围：物理接入、剔除、编辑器文档化/容器化、渲染管线、资产管线、动画数据源
> 性质：**跨阶段复盘**（非单一 bug）。每条给出「现象 → 根因 → 处置/去处」，末尾是共性教训与检查清单。
> 相关专题文档：`docs/architecture/assets/CharacterAsset.md` §11、`docs/architecture/rendering/RenderPipelineSpecification.md` 附A、`docs/architecture/core/AsyncPipelineResponsibilities.md` 附B。

---

## 1. 物理接入（Jolt）

| 现象 | 根因 | 处置/去处 |
|:--|:--|:--|
| 块（cluster）粗筛被物理实体干扰、或靠"排除物理实体/forceVisible"绕过粗筛才正确 | 用"排除法"掩盖剔除集合错误 | 定案：物理与剔除互不代偿，块粗筛只用几何包围盒（cell 空间盒）判断 |
| 碰撞体与显示不符 | 碰撞包围盒与仿真用盒不同源 | 定案：碰撞包围盒必须与仿真盒一致 |
| 场景一打开物体乱飞 | 仿真自动启动 | 定案：物理仿真**默认暂停**，开关放在场景视口工具栏附近 |
| 场景构造隐式挂物理 | 构造器内置"自动挂载/排除规则" | 定案：**不自动挂载**——挂不挂物理属于开发者自己决定 |

## 2. 剔除（HZB / 阴影 / 视口隔离）

| 现象 | 根因 | 处置/去处 |
|:--|:--|:--|
| 自遮挡导致大量错误剔除 | HZB 比较 bias 缺失 | 引入自遮挡 bias（见 `docs/architecture/culling/`） |
| 阴影把子网格拆分后上下关系错乱 | 子网格拆分后阴影绘制顺序/深度关系错 | **当前不修**：根因是强相位门控，见 §3 |
| 多视口互相串数据 | 描述符槽/缓冲被多视口共用 | 定案 per-view 隔离：输入可同源但**槽独占**，无 HZB 写 null SRV，输出缓冲每视口独立（`PerViewResources.md`） |

## 3. 编辑器文档化 / 容器化

| 现象 | 根因 | 处置/去处 |
|:--|:--|:--|
| 打开资产文档即设备移除（0x887A0005） | 在 UI 相位里创建渲染资源 | 文档打开改为**帧首同步点**：`Open()` 只入队 → `ProcessPendingOpens()`（Immediate，早于 Update/PreRender/材质上传）→ `OpenImmediate()` |
| 预览模式部分 PASS 还在跑 → 时序错乱/#541/#921 | 用强相位门控（按 phase 选择性执行）裁剪管线 | 门控被**否决**：改为全局管线开关 + **各 system 内早退**（双条件：管线开 + 相位允许），帧驱动器零门控 |
| 视图层与 ECS 类型耦合 | 回调签名暴露 ECS 类型 | `OnEntitiesBuilt(uint64_t, const std::vector<uint64_t>&)`，文档层只见句柄 |
| 面板各自为政、显隐/停靠混乱 | Layout 持有具体面板 | Panel 体系：面板实现 `IEditorPanel`，Layout 只注册/Dock/遍历；面板自管显隐 |
| 资产浏览器与文件目录同质化 | 两套浏览视图 | 只保留 Asset Manager，Content Browser 不再注册 |

## 4. 渲染管线（直绘 / 蒙皮 / 相机）

| 现象 | 根因 | 处置/去处 |
|:--|:--|:--|
| 蒙皮直绘一帧就设备移除 | `SkinnedRenderItem.instanceBuffer = 0` 且 FrameSync 只回填不透明批 → `SetGraphicsRootShaderResourceView(4, 0)` | 渲染器侧"地址 0 跳过"防护 + FrameSync 补齐蒙皮批上传与地址回填（规则 33） |
| 蒙皮几何不写 G-buffer | 手搓 PSO 用 `CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT)`（`LESS`），与反向 Z 相反 | 手搓 PSO 必须 `DepthFunc = kDepthFuncEqual`（规则 34） |
| 预览相机太远、旋转被重置、操作反直觉 | 聚焦距离用视锥角度公式（偏远）+ 每次聚焦覆盖轨道距离 + WASD 改写机位 | 距离改为包围球半径×2.2（上限 50）；`m_orbitUserZoomed` 后聚焦不再覆盖；轨道模式禁用 Strafe/Walk；右键拖拽旋转、滚轮缩放 |
| 角色材质"数据正确但画面不对" | CPU 侧 `InstanceData.MaterialIndex` **从未写入**（`instData={}`→0），shader 恒读第 0 行 | `SkinnedRenderItemBuilder` 补该字段（见 RenderPipelineSpecification 附A） |

## 5. 资产管线（`.character` / 材质）

| 现象 | 根因 | 处置/去处 |
|:--|:--|:--|
| 属性卡能改、保存后丢 | Desc/SceneLoader/Export/Construct **四端**只改了两端 | 定案：ECS 组件字段变更必须四端同步（规则 23） |
| 材质全 0 / 找不到上传 | 材质常量缓冲上传只存在于 `LoadScene` 内；文档路径不经场景 loader → 守卫 `!m_context` 静默返回 | 抽 `UploadMaterialBuffer` 共用；`m_context/m_heapTag` 在 `BuildFromDescription` 入口落地；守卫改显式日志（附B） |
| 打开角色文档直接崩溃 | 批完成回调**可能同步**（缓存命中/空资产快速路径），而 `m_batch` 尚未赋值 | `m_batch` 判空 + 告警；任何"回调晚于赋值"的假设都要消除 |
| `.character` 声明与加载器不匹配 | 声明沿用"场景引用角色"的写法；而 City 的可用口径是 `mesh` 对象 + 内联 `materials` | 按 City 口径重写声明；`.character` 交给 **CharacterLoader**（按后缀的资产管线），World Builder 只做 ECS 装配（CharacterAsset §11） |
| 角色资产加载失败但只看到"装配跳过" | `.character` 内是相对路径，`LoadFromJSON` 用 ifstream（相对 exe 目录）→ 骨架无效 → `IsValid()` 吞掉原因 | 统一 `ResolveContentPath` + 无效原因诊断（mesh=?/skeleton=?） |

## 6. 动画数据源

| 现象 | 根因 | 处置/去处 |
|:--|:--|:--|
| 姿势怎么调都不对（换绑/换空间/换转换全失败） | `kd-03.bone` 是**生成器 bug 之前**的产物：15/15 根骨 position 全 0、父子世界骨长 14/14 为 0（绑定退化）；逐骨旋转也无法用任何单一正交变换复现 | 用同一次合并的 `Script.bone`（29 骨、28 个非零平移）过滤出 15 根变形骨重建；`Tools/bone_verify.mjs` 验收（同姿态骨长偏差 0.0000） |
| 权威来源不明确 | HOD 与 ANI 的矩阵数据不同（HOD 存标准姿势+骨架参考） | 定案：绑定矩阵只取 **ANI 母版首帧 HOD**（`MergeFromANI`）；CLI 已补 `importani` 命令 |

---

## 共性教训（本次全部问题的归类）

1. **单侧修改**：只改 CPU 侧或只改 shader 侧。→ 渲染链路改动必须过"三端"：CPU 数据字段 → 根签名槽位 → shader 的 register/索引来源。
2. **静默失败**：空指针/空列表/0 条材质/无批，全部 `return` 而不打日志，导致"看起来没执行"。→ 任何"空 / 0"先落 WARN 再决定是否跳过。
3. **假定异步**：批完成回调本就可能同步（缓存命中、空资产快速路径）。→ 赋值顺序不得假设"回调一定晚于赋值"。
4. **数据比代码旧**：生成器修好了，但产物没重生成，模型仍带着旧 bug。→ 数据资产要有可执行的验收判据（如 bone_verify 的三项检查）。
5. **职责错位**：素材加载、ECS 构造、GPU 上传混在一个入口（`LoadScene`）。→ loader 解析 / 构造器发 GPU 任务 / 回调里做 ECS，三段分离。

## 开工前自检清单（渲染或资产相关任务）

- [ ] 改的数据字段，shader 端在哪读？（register/space、结构体 offset、索引来源）
- [ ] 改的根签名槽位，绑定处是否同一 N？（`SetGraphicsRootDescriptorTable(N, …)` ↔ `register(tK, spaceS)`）
- [ ] 新路径是否经过"只有某个入口才有"的副作用？（如 `m_context` 赋值、材质上传、MarkDirty）
- [ ] 每个新增的"空/0"分支是否都有日志？
- [ ] 依赖的数据资产能否一条命令验证？（`Tools/bone_verify.mjs` 等）
