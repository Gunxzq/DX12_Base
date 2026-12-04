# 主题归并 · 资产与导入导出

> **2026-12-05 文档整理**：41 份独立记录归并为 6 份（本文件是其中之一）。原文在 `archived/`。
> 现行文档：`architecture/assets/`（AssetSpecification / AssetTypeDefinition / CharacterAsset / SkeletalMeshAssetPipeline 等）。

| 原文 | 问题 | 结论 / 关键点 |
|:--|:--|:--|
| [archived/BugFix_AssimpFBXTextureEndIterator.md](archived/BugFix_AssimpFBXTextureEndIterator.md) | assimp 6.0.4 FBX 导出器崩溃（`cannot dereference end map/set iterator`） | 第三方库内部对纹理路径容器的迭代越界；规避方案见原文 |
| [archived/BugFix_FBXExporter_EmissiveColor.md](archived/BugFix_FBXExporter_EmissiveColor.md) | X→FBX 链路发光材质丢失 | assimp 6.0.4 FBX 导出器不写 `EmissiveColor`，需自行补写 |
| [archived/BugFix_LightDesc_MissingFalloffFields.md](archived/BugFix_LightDesc_MissingFalloffFields.md) | 光源保存后衰减参数丢失 | `SceneLoader::ParseLight` 漏了 `falloffStart/falloffEnd/spotPower/shadowBias` → **四端一致性**规则 23 的来源案例 |

---

**延伸阅读**：`.atomcode.md` **规则 23**（ECS 组件 ↔ Desc 序列化 ↔ 属性卡 ↔ `SceneLoader::Parse*` 四端一致）；
资产体系分层见 `architecture/assets/AssetSpecification.md`（原子资产三元组 + 复合资产）。
