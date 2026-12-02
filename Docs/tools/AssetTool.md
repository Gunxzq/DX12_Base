# AssetTool — 资产转换与生成工具（规划）

> 日期：2026-07-06
> 关联：`DxMeshFormat.h`、`MaterialDesc.h`、`GeometryGenerator.h`、`M3dLoader.h`

---

## 定位

一个命令行 exe 工具，两个职责：

```
AssetTool gen    程序化几何体导出
AssetTool import 外部格式转换
```

不依赖运行时引擎代码，只依赖 `Asset/Definitions/` 下的格式定义头文件和 `ThirdParty/` 下的库（assimp、stb_image、nlohmann）。

---

## 子命令

### `gen` — 生成程序化几何体

复用 `GeometryGenerator` 的逻辑，输出 `.dxmesh` 二进制文件。

```
AssetTool gen cube --size 1 -o cube.dxmesh
AssetTool gen cylinder --radius 1 --height 2 --segments 32 -o cylinder.dxmesh
AssetTool gen sphere --radius 1 --segments 16 -o sphere.dxmesh
AssetTool gen grid --width 10 --depth 10 --segments 10 -o grid.dxmesh
AssetTool gen torus --radius 2 --tubeRadius 0.5 -o torus.dxmesh
```

可选参数：`--static`（默认）、`--skinned`（以后扩展）。

### `import` — 外部格式转换

使用 assimp 读取外部模型文件，输出 `.dxmesh` + 可选 `.mat`。

```
AssetTool import statue.fbx -o statue.dxmesh
AssetTool import statue.fbx -o statue.dxmesh --skinned
AssetTool import statue.fbx -o statue.dxmesh --export-material statue.mat
```

转换流程：

```
assimp ReadFile(FBX) → M3dMeshData（现有结构）
  ↓
顶点格式转换（BLENDINDICES → R8G8B8A8_UINT 等）
  ↓
写入 DxMeshHeader + Vertex Data + Index Data
  ↓
（可选）根据 assimp 材质参数生成 .mat JSON
```

### `png2dds` / `png2dds-dir` / `png2dds-watch` — 纹理转换（不依赖 DirectXTex）

`stb_image` 解码 + 手写 DDS 头，输出**未压缩 R8G8B8A8**（DX10 扩展头 → 引擎 `DDSLoader` 可直接加载，
并能表达 `_SRGB`）。**不做 BC 压缩**（BC1/BC3/BC7 编码仍由外部工具或后续扩展承担）。

```
AssetTool png2dds in.png out.dds [flags]
AssetTool png2dds-dir   <in_dir> <out_dir> [flags]
AssetTool png2dds-watch <in_dir> <out_dir> [--interval <ms>] [flags]
```

- `--mips`（默认开）/ `--no-mips`：CPU 盒式降采样生成完整 mip 链，DDS 头 `dwMipMapCount` 写实际层数
  （**注意**：`dwMipMapCount = 0` 会被引擎当作"完整链"解析，单 mip 文件必须写 1，否则加载失败）；
- `--auto-srgb`（默认）/ `--srgb` / `--linear`：`*_basecolor`、`*_albedo`、`*_diffuse` → `R8G8B8A8_UNORM_SRGB`，
  其余（法线/粗糙度/AO/高度）→ 线性；
- `--flip-green`：OpenGL(+Y) → D3D(-Y)；文件名含 `normal` 且带 `_gl` 时**自动启用**；
- `--pack-mr`：灰度 roughness 打包为 `R=metallic(0)` / `G=roughness` / `B=0` / `A=255`（对齐着色器
  `metallic = mr.r; roughness = mr.g;`）；
- `png2dds-watch`：监视目录，开发者丢入 png/jpg 后自动转换（开发期常驻，Ctrl+C 退出）。

### `dds-srgb` — 纯头部补丁：把颜色贴图标成 `_SRGB`（2026-12-02）

```
AssetTool dds-srgb <file|dir> [--dry-run] [--include-all] [--revert]
```

**不触碰压缩数据**，只改 DDS 头 —— 零重压缩、零质量损失、秒级完成。用于把已有 LDR 资产补上色彩空间标记
（引擎侧 `TextureLoadTask` 的 SRV 直接继承资源格式，所以"改头"就等于"生效"）。

| 源格式 | 动作 |
|:--|:--|
| 带 DX10 头的 `R8G8B8A8/BC1/BC2/BC3/BC7_UNORM` | 只改 `dxgiFormat` 为对应 `_SRGB`（已有 sRGB → 跳过） |
| 旧 `fourCC` `DXT1`/`DXT5`（无 DX10 头） | 重写为 **DX10 头**（数据整体后移 20B）+ `BC1/BC3_UNORM_SRGB` |
| mask `RGB32`（通道序可判定时） | 重写为 DX10 头 + `R8G8B8A8/B8G8R8A8_UNORM_SRGB`，**同时把 `ddspf.dwFlags` 改成 `DDPF_FOURCC` 并清空掩码**（否则引擎仍按掩码读成线性，sRGB 白标） |
| `BC4/BC5`（法线/单通道） | 跳过（无 sRGB 变体） |
| 文件名含 `_normal/_nrm/_mr/_ao/_occ/_disp/_height/_spec/_mask` | **默认跳过**（数据贴图必须保持线性），`--include-all` 可强制 |

附带修复：`dwMipMapCount == 0` 的文件会按实际数据量反推真实层数 —— 引擎把 0 当"完整链"解析，
数据不足时会直接加载失败（本项目 `asfa.dds`、`checkboard.dds` 就是这样踩的坑）。

常用姿势：

```
AssetTool dds-srgb Content/City/Textures --dry-run   # 先预检，确认要改哪些
AssetTool dds-srgb Content/City/Textures             # 实际写入（幂等，重跑全 skip）
AssetTool dds-srgb some.dds --revert                 # 回退成线性格式
```

---

## 项目位置

```
Engine/Tools/AssetTool/
├── CMakeLists.txt         ← 独立 exe 目标
├── main.cpp               ← 入口（argparse）
├── GenCommand.cpp/.h      ← gen 子命令
├── ImportCommand.cpp/.h   ← import 子命令
├── DxMeshWriter.cpp/.h    ← .dxmesh 写入
└── MatWriter.cpp/.h       ← .mat JSON 写入
```

依赖链：

```
AssetTool
  ├── Asset/Definitions/Mesh/DxMeshFormat.h    ← 格式定义
  ├── Asset/Definitions/Material/MaterialDesc.h ← 格式定义
  ├── ThirdParty/nlohmann/json.hpp            ← JSON 写入
  ├── ThirdParty/assimp                       ← 模型导入
  └── Engine/Renderer/Utils/GeometryGenerator.h ← 程序化几何生成（提取公共部分）
```

---

## 开发路线

| 阶段 | 内容 | 前提 |
|:----:|:-----|:-----|
| P0 | gen 子命令：复用 `GeometryGenerator` 输出 `.dxmesh` | — |
| P1 | import 子命令：assimp → `.dxmesh` | assimp 集成 |
| P2 | import 子命令：assimp 材质 → `.mat` | P1 |
| P3 | 批量转换（场景 JSON → 所有依赖资产） | P1 + P2 |
| ✅ P4 | 纹理转换 `png2dds` / `-dir` / `-watch`（未压缩 RGBA8 + mip 链 + sRGB/翻G/MR 打包，2026-12-01 落地） | stb_image（无 DirectXTex） |

---

## 不做的功能

- **UI/编辑器集成**：纯命令行，编辑器集成留给未来 Scene Editor
- **运行时热更新**：`AssetTool` 是离线工具，不参与运行时
- **纹理 BC 压缩**：`png2dds*` 只产出未压缩 `R8G8B8A8`（DX10 头，可选 mip 链）；BC1/BC3/BC7 编码器不做，
  需要 BC 压缩时用外部工具转换（**不依赖 DirectXTex** 是硬约束——`AssetTool` 侧只用 stb_image 解码）
