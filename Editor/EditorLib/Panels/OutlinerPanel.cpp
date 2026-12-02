#include "OutlinerPanel.h"
#include "Asset/IO/Loader/SceneDescription.h"
#include "Boot/GameContext.h"
#include "ECS/Core/Components/Camera.h"
#include "ECS/Core/Components/Light.h"
#include "ECS/Core/Components/Name.h"
#include "ECS/Core/Components/Render.h"
#include "ECS/Core/Components/Tags.h"
#include "ECS/Core/Components/Transform.h"
#include "ECS/Core/Components/Water.h"
#include "ECS/Core/Registry.h"
#include "ECS/SceneTagComponent.h"
#include "ECS/World.h"
#include "EditorSceneManager.h"
#include "EditorStrings.h"
#include "Scene/SceneManager.h"
#include "ThirdParty/imgui/imgui.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

using namespace DX12Engine;

// ========================================================================
// 实体模板（从 JSON 加载）
// ========================================================================

namespace {

// ── Hex string → UTF-8 ──────────────────────────────────────────────
// Converts "e79c" to UTF-8 byte sequence "\xEE\x9E\x9C" for ImGui rendering.
static std::string HexToUtf8(const std::string &hex) {
    if (hex.empty())
        return {};
    unsigned long cp = std::stoul(hex, nullptr, 16);
    std::string r;
    if (cp < 0x80) {
        r += static_cast<char>(cp);
    } else if (cp < 0x800) {
        r += static_cast<char>(0xC0 | (cp >> 6));
        r += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        r += static_cast<char>(0xE0 | (cp >> 12));
        r += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        r += static_cast<char>(0x80 | (cp & 0x3F));
    }
    return r;
}

// ── Entity → icon ───────────────────────────────────────────────────
// Inspects an entity's components and returns the matching icon UTF-8.
static std::string GetEntityIcon(ECS::Registry *registry, ECS::Entity entity) {
    using namespace DX12Engine;
    if (registry->template TryGetComponent<ECS::CameraComponent>(entity))
        return HexToUtf8("e9f5"); // 24gf-videoCamera
    if (auto *lc = registry->template TryGetComponent<ECS::LightComponent>(entity)) {
        if (lc->type < 0.5f)
            return HexToUtf8("e664"); // direction light
        else if (lc->type < 1.5f)
            return HexToUtf8("e65b"); // point light
        else
            return HexToUtf8("e66c"); // spot light
    }
    if (registry->template TryGetComponent<ECS::WaterComponent>(entity))
        return HexToUtf8("e602"); // water
    if (registry->template TryGetComponent<ECS::MeshComponent>(entity) ||
        registry->template TryGetComponent<ECS::OpaqueTag>(entity))
        return HexToUtf8("e878"); // cube
    // default: empty / node
    return HexToUtf8("e79c"); // Node
}

// ── Category → icon ─────────────────────────────────────────────────
static std::string GetCategoryIcon(const std::string &category) {
    if (category == "General")
        return HexToUtf8("e79c"); // Node
    if (category == "Lighting")
        return HexToUtf8("e644"); // 灯光
    if (category == "Primitives")
        return HexToUtf8("eb36"); // 几何体
    return {};                    // Rendering / Environment — no icon yet
}

struct EntityTemplate {
    std::string name;
    std::string category;
    std::string description;
    std::string icon;
    std::string iconUnicode; // iconfont Unicode codepoint, e.g. "e79c"
    nlohmann::json components;
};

struct EntityTemplateDB {
    std::vector<EntityTemplate> templates;

    bool LoadFromFile(const std::string &path) {
        std::ifstream f(path);
        if (!f.is_open())
            return false;
        try {
            nlohmann::json j;
            f >> j;
            for (const auto &t : j["templates"]) {
                EntityTemplate et;
                et.name = t["name"].get<std::string>();
                et.category = t.value("category", "General");
                et.description = t.value("description", "");
                et.icon = t.value("icon", "");
                et.iconUnicode = t.value("icon_unicode", "");
                et.components = t["components"];
                templates.push_back(std::move(et));
            }
            return true;
        } catch (...) {
            return false;
        }
    }

    /// 获取所有不重复的分类（按出现顺序）
    std::vector<std::string> GetCategories() const {
        std::vector<std::string> cats;
        for (const auto &t : templates) {
            bool found = false;
            for (const auto &c : cats) {
                if (c == t.category) {
                    found = true;
                    break;
                }
            }
            if (!found)
                cats.push_back(t.category);
        }
        return cats;
    }
};

static EntityTemplateDB s_templateDB;

} // anonymous namespace

// ========================================================================
// 初始化
// ========================================================================

void OutlinerPanel::InitializeContext(Boot::GameContext *context) { m_context = context; }

// ========================================================================
// 每帧绘制
// ========================================================================

void OutlinerPanel::Draw(float deltaTime) {
    if (!m_visible)
        return;

    ImGui::Begin(GetWindowName(), &m_visible);

    // 记录焦点状态（供 Editor 输入上下文切换）
    m_outlinerFocused = ImGui::IsWindowFocused();

    ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.8f, 1.0f), "Scene Hierarchy");
    ImGui::Separator();

    if (m_editorSceneMgr) {
        auto *sceneMgr = m_editorSceneMgr->GetSceneManager();
        if (!sceneMgr) {
            ImGui::TextDisabled("(no scene manager)");
            ImGui::End();
            return;
        }

        // ── 右键菜单（空白区域） ──
        if (ImGui::IsWindowHovered() && ImGui::IsMouseClicked(1)) {
            ImGui::OpenPopup("OutlinerContextMenu");
        }
        bool openCreatePopup = false;
        if (ImGui::BeginPopup("OutlinerContextMenu")) {
            if (ImGui::MenuItem(EditorStrings::Get("outliner_create_entity", "Create Entity"))) {
                openCreatePopup = true;
            }
            ImGui::Separator();
            if (ImGui::MenuItem(EditorStrings::Get("outliner_delete_entity", "Delete Selected"))) {
                if (m_getSelectedEntity) {
                    auto sel = m_getSelectedEntity();
                    if (sel != ECS::INVALID_ENTITY) {
                        sceneMgr->RemoveEntity(static_cast<uint64_t>(sel));
                        m_rowsDirty = true; // 实体删除 → 行缓存失效
                        if (m_selectEntity)
                            m_selectEntity(ECS::INVALID_ENTITY);
                    }
                }
            }
            ImGui::EndPopup();
        }

        uint32_t entityCount = 0;
        auto *registry = sceneMgr->GetRegistry();
        uint64_t activeSceneId = m_editorSceneMgr->GetActiveSceneId();
        if (registry) {
            // ── 行缓存（变更驱动重建）：实体列表 7624 行不再每帧全量遍历
            //    虚拟列表：仅渲染可见行（ImGuiListClipper），参考 UE SListView
            // 修复：组合 view<NameComponent, SceneTagComponent> 对 Editor 自定义组件
            // （SceneTagComponent 定义于 Editor/EditorLib/ECS）可能返回空 → rows=0 大纲消失；
            // 对齐 Dispatch（OctreeCulling）已验证模式：单 view<NameComponent> + TryGetComponent
            // 轮询：每帧轻量计数有 NameComponent 的实体（任何路径的 CRUD 都改变总数 → 缓存自动失效）。
            // 注意：不用 Registry::AllEntities()——其实现为 view<entt::type_list<>>（空类型列表 = 恒空 view），
            // aliveCount 恒 0 导致轮询永不触发、实体加载后大纲不刷新（BugFix：首个 Tab rows=0）
            size_t aliveCount = 0;
            for (auto e : registry->view<ECS::NameComponent>())
                ++aliveCount;
            if (m_rowsDirty || aliveCount != m_cacheAliveCount || activeSceneId != m_cacheSceneId) {
                // 诊断计数（首个 Tab rows=0 排查：区分 view 空 / SceneTagComponent 缺失 / sceneId 不匹配）
                uint32_t diagViewCount = 0, diagMatchedCount = 0;
                m_rows.clear();
                m_rows.reserve(8192);
                auto view = registry->view<ECS::NameComponent>();
                for (auto ent : view) {
                    ++diagViewCount;
                    auto &nameComp = view.get<ECS::NameComponent>(ent);
                    auto *tag = registry->TryGetComponent<SceneTagComponent>(ent);
                    if (!tag || tag->sceneId != activeSceneId)
                        continue;
                    ++diagMatchedCount;
                    auto ecsEntity = static_cast<DX12Engine::ECS::Entity>(ent);
                    OutlinerRow row;
                    row.entity = ecsEntity;
                    char idBuf[48];
                    snprintf(idBuf, sizeof(idBuf), "##ol_%llu", static_cast<unsigned long long>(nameComp.persistentId));
                    row.idBuf = idBuf;
                    row.icon = GetEntityIcon(registry, ecsEntity);
                    row.name = nameComp.name;
                    m_rows.push_back(std::move(row));
                }

                m_rowsDirty = false;
                m_cacheSceneId = activeSceneId;
                m_cacheAliveCount = aliveCount;
            }
            entityCount = static_cast<uint32_t>(m_rows.size());

            // ── 虚拟列表渲染（官方 ImGuiListClipper 用法，参考 imgui_demo/社区） ──
            // 关键：Selectable label 必须含可见文本（图标+名称），纯 ID 空 label（##ol_）
            // 导致 ItemSize 高度异常 → clipper 计算错误 → 内容不渲染（社区 issue #6165 同因）
            {
                ImGuiListClipper clipper;
                // 显式行高：clipper 依赖首个 item 测量行高，若测量异常（或窗口高度计算偏差）
                // 会持续 displayEnd=1 只渲染 1 行（日志实证）；指定 GetTextLineHeightWithSpacing
                // 后 clipper 直接用固定行高计算可见范围，确定性正确
                clipper.Begin(static_cast<int>(m_rows.size()), ImGui::GetTextLineHeightWithSpacing());
                while (clipper.Step()) {
                    // 诊断：clipper 渲染范围（首个 Tab 不显示排查）
                    {
                        static uint32_t s_diagFrame2 = 0;
                        if ((++s_diagFrame2 % 120) == 1) {
                            if (m_context && m_context->Logging) {
                                m_context->Logging->Info(
                                    "[Outliner][Diag] clipper rows={} displayStart={} displayEnd={}", m_rows.size(),
                                    clipper.DisplayStart, clipper.DisplayEnd);
                            }
                        }
                    }
                    for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                        const auto &row = m_rows[static_cast<size_t>(i)];

                        // 可见文本 + ##唯一ID（行高正常，官方风格一行一个 Selectable）
                        std::string label = row.icon.empty() ? row.name : (row.icon + " " + row.name);
                        label += row.idBuf; // "##ol_<persistentId>"
                        bool isSelected = m_getSelectedEntity && m_getSelectedEntity() == row.entity;
                        if (ImGui::Selectable(label.c_str(), &isSelected)) {
                            if (m_selectEntity) {
                                m_selectEntity(row.entity);
                            }
                        }
                    }
                }
            }
        }
        if (entityCount == 0) {
            ImGui::TextDisabled("(empty scene)");
        }

        // ── Godot 风格创建实体的弹窗（带分类+搜索） ──
        // 延迟打开弹窗（避免在右键菜单帧中打开导致冲突）
        if (openCreatePopup) {
            ImGui::OpenPopup(EditorStrings::Get("outliner_create_title", "Create Entity"));
            m_createSearchBuf[0] = '\0';
            m_createSelectedCategory = -1;
        }

        // p_open 传本地变量，弹窗标题栏显示 X 关闭按钮
        bool createPopupOpen = true;
        ImVec2 center = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(420, 480), ImGuiCond_Appearing);
        if (ImGui::BeginPopupModal(EditorStrings::Get("outliner_create_title", "Create Entity"), &createPopupOpen,
                                   ImGuiWindowFlags_NoDocking)) {
            // 搜索框（顶部固定，不参与滚动）
            ImGui::PushItemWidth(-1);
            ImGui::InputTextWithHint("##create_search", EditorStrings::Get("outliner_create_search", "Search..."),
                                     m_createSearchBuf, sizeof(m_createSearchBuf));
            ImGui::PopItemWidth();
            ImGui::Separator();

            std::string searchStr = m_createSearchBuf;
            for (auto &c : searchStr)
                c = static_cast<char>(tolower(c));

            // 加载模板（懒加载）
            if (s_templateDB.templates.empty()) {
                if (m_context && m_context->ProjectConfig) {
                    std::string tmplPath = m_context->ProjectConfig->Root + "/Editor/Config/entity_templates.json";
                    m_context->Logging->Info("[Outliner] Loading templates from: {}", tmplPath);
                    if (s_templateDB.LoadFromFile(tmplPath)) {
                        m_context->Logging->Info("[Outliner] Loaded {} templates: {}", s_templateDB.templates.size(),
                                                 [&]() {
                                                     std::string names;
                                                     for (auto &t : s_templateDB.templates)
                                                         names += t.name + " (" + t.category + "), ";
                                                     return names;
                                                 }());
                    } else {
                        m_context->Logging->Warn("[Outliner] Failed to load entity templates from: {}", tmplPath);
                    }
                } else {
                    if (m_context)
                        m_context->Logging->Warn("[Outliner] ProjectConfig is null, cannot resolve template path");
                    else
                        OutputDebugStringA("[Outliner] m_context is null\n");
                }
            }

            // 左右两栏：分类列表 + 模板列表（各自独立滚动条）
            float bottomBarHeight = ImGui::GetFrameHeightWithSpacing() + 8.0f;
            float leftWidth = 140.0f;
            // 左：分类列表
            if (ImGui::BeginChild("##create_categories", ImVec2(leftWidth, -bottomBarHeight), true)) {
                auto cats = s_templateDB.GetCategories();
                const float catPadL = 8.0f;
                const float catIconW = 26.0f;
                // "All" 条目
                {
                    std::string allIcon = HexToUtf8("e79c"); // Node
                    bool allSelected = m_createSelectedCategory < 0 || m_createSelectedCategory >= (int)cats.size();
                    ImGui::Selectable("##cat_-1", &allSelected, ImGuiSelectableFlags_AllowDoubleClick);
                    if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
                        m_createSelectedCategory = -1;

                    float rowX = ImGui::GetCursorPosX();
                    ImGui::SameLine(0.0f, 0.0f);
                    ImGui::SetCursorPosX(rowX + catPadL);
                    if (!allIcon.empty())
                        ImGui::TextUnformatted(allIcon.c_str());
                    ImGui::SameLine(0.0f, 0.0f);
                    ImGui::SetCursorPosX(rowX + catPadL + catIconW);
                    ImGui::TextUnformatted(EditorStrings::Get("outliner_create_all", "All"));
                }
                for (int i = 0; i < (int)cats.size(); ++i) {
                    std::string catIcon = GetCategoryIcon(cats[i]);
                    bool catSelected = (m_createSelectedCategory == i);
                    char catId[32];
                    snprintf(catId, sizeof(catId), "##cat_%d", i);
                    ImGui::Selectable(catId, &catSelected, ImGuiSelectableFlags_AllowDoubleClick);
                    if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
                        m_createSelectedCategory = i;

                    float rowX = ImGui::GetCursorPosX();
                    ImGui::SameLine(0.0f, 0.0f);
                    ImGui::SetCursorPosX(rowX + catPadL);
                    if (!catIcon.empty())
                        ImGui::TextUnformatted(catIcon.c_str());
                    ImGui::SameLine(0.0f, 0.0f);
                    ImGui::SetCursorPosX(rowX + catPadL + catIconW);
                    ImGui::TextUnformatted(cats[i].c_str());
                }
                ImGui::EndChild();
            }
            ImGui::SameLine();
            // 右：模板列表
            if (ImGui::BeginChild("##create_templates", ImVec2(0, -bottomBarHeight), true)) {
                if (s_templateDB.templates.empty()) {
                    ImGui::TextDisabled("(no templates loaded)");
                } else {
                    auto cats = s_templateDB.GetCategories();
                    for (int i = 0; i < (int)s_templateDB.templates.size(); ++i) {
                        const auto &t = s_templateDB.templates[i];

                        if (m_createSelectedCategory >= 0 && m_createSelectedCategory < (int)cats.size()) {
                            if (t.category != cats[m_createSelectedCategory])
                                continue;
                        }

                        if (!searchStr.empty()) {
                            std::string nameLower = t.name;
                            for (auto &c : nameLower)
                                c = static_cast<char>(tolower(c));
                            if (nameLower.find(searchStr) == std::string::npos)
                                continue;
                        }

                        // Template item: invisible Selectable + fixed-position icon/name
                        std::string tmplIcon = HexToUtf8(t.iconUnicode);
                        char tplId[32];
                        snprintf(tplId, sizeof(tplId), "##tpl_%d", i);
                        ImGui::Selectable(tplId, false, ImGuiSelectableFlags_AllowDoubleClick);
                        if (ImGui::IsItemClicked(ImGuiMouseButton_Left) &&
                            ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                            CreateEntityFromTemplate(i, sceneMgr);
                            ImGui::CloseCurrentPopup();
                            break;
                        }

                        const float tplPadL = 8.0f;
                        const float tplIconW = 26.0f;
                        float rowX = ImGui::GetCursorPosX();
                        ImGui::SameLine(0.0f, 0.0f);
                        ImGui::SetCursorPosX(rowX + tplPadL);
                        if (!tmplIcon.empty())
                            ImGui::TextUnformatted(tmplIcon.c_str());
                        ImGui::SameLine(0.0f, 0.0f);
                        ImGui::SetCursorPosX(rowX + tplPadL + tplIconW);
                        ImGui::TextUnformatted(t.name.c_str());
                        if (!t.description.empty() && ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("%s", t.description.c_str());
                        }
                    }
                }
                ImGui::EndChild();
            }

            // 底部：取消按钮（固定位置，不受滚动影响）
            ImGui::Separator();
            float cancelBtnWidth = 100.0f;
            ImGui::SetCursorPosX(ImGui::GetContentRegionAvail().x - cancelBtnWidth);
            if (ImGui::Button(EditorStrings::Get("common_cancel", "Cancel"), ImVec2(cancelBtnWidth, 0))) {
                ImGui::CloseCurrentPopup();
            }

            // 用户点击 X 关闭弹窗
            if (!createPopupOpen)
                ImGui::CloseCurrentPopup();

            ImGui::EndPopup();
        }
    } else {
        ImGui::TextDisabled("(no editor scene manager)");
    }

    ImGui::End();
}

// ========================================================================
// 选中状态恢复
// ========================================================================

void OutlinerPanel::RestoreSelection(uint64_t persistentId) {
    // 场景构造完成后由 EditorSceneManager 调用 → 行缓存失效（实体已加载，重建列表）
    // 根因修复：SwitchScene 先设 sceneId、实体后加载，缓存失效条件（sceneId 变化）无法
    // 感知加载完成 → m_rows 恒空 → 大纲内容消失
    m_rowsDirty = true;

    // persistentId=0 表示无选中实体，清除旧选中
    if (persistentId == 0) {
        ClearSelectedEntity();
        return;
    }
    if (!m_editorSceneMgr)
        return;

    auto *sceneMgr = m_editorSceneMgr->GetSceneManager();
    if (!sceneMgr)
        return;

    // 遍历实体，查找匹配 persistentId 的实体
    for (auto handle : m_editorSceneMgr->GetActiveEntities()) {
        auto *nameComp = sceneMgr->GetComponent<ECS::NameComponent>(handle);
        if (!nameComp)
            continue;
        if (nameComp->persistentId == persistentId) {
            // 通过统一选中入口设置
            if (m_selectEntity) {
                m_selectEntity(static_cast<DX12Engine::ECS::Entity>(handle));
            }
            if (m_context) {
                m_context->Logging->Info("[OutlinerPanel] Restored selection: persistentId={}, entity={}", persistentId,
                                         handle);
            }
            return;
        }
    }
    // 未找到匹配实体（可能已被删除）
    if (m_selectEntity)
        m_selectEntity(DX12Engine::ECS::INVALID_ENTITY);
}

// ========================================================================
// 从模板创建实体
// ========================================================================

void OutlinerPanel::CreateEntityFromTemplate(int templateIndex, DX12Engine::Scene::SceneManager *sceneMgr) {
    if (!sceneMgr || templateIndex < 0 || templateIndex >= (int)s_templateDB.templates.size())
        return;

    const auto &t = s_templateDB.templates[templateIndex];

    // 1. 创建空实体
    auto *registry = sceneMgr->GetRegistry();
    uint64_t handle = sceneMgr->CreateEntity();
    m_rowsDirty = true; // 实体创建 → 行缓存失效
    auto entity = static_cast<ECS::Entity>(handle);

    // 2. 添加 NameComponent
    ECS::NameComponent nameComp;
    nameComp.persistentId = ECS::NextPersistentId();
    nameComp.name = t.name;
    registry->AddComponent<ECS::NameComponent>(entity, std::move(nameComp));

    // 构建 EntityDesc（用于注册到快照，确保可保存）
    Resource::EntityDesc eDesc;
    eDesc.name = t.name;
    {
        char buf[17];
        snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(nameComp.persistentId));
        eDesc.persistentId = buf;
    }

    // 3. 遍历 JSON 组件配置，逐个添加 ECS 组件
    for (auto it = t.components.begin(); it != t.components.end(); ++it) {
        const std::string &key = it.key();
        const auto &val = it.value();

        if (key == "transform") {
            ECS::TransformComponent tc;
            Resource::TransformDesc tDesc;
            if (val.contains("position") && val["position"].is_array() && val["position"].size() >= 3) {
                tc.position = {val["position"][0].get<float>(), val["position"][1].get<float>(),
                               val["position"][2].get<float>()};
                tDesc.position = {val["position"][0].get<float>(), val["position"][1].get<float>(),
                                  val["position"][2].get<float>()};
            }
            if (val.contains("rotation") && val["rotation"].is_array() && val["rotation"].size() >= 4) {
                tc.rotation = {val["rotation"][0].get<float>(), val["rotation"][1].get<float>(),
                               val["rotation"][2].get<float>(), val["rotation"][3].get<float>()};
                tDesc.rotation = {val["rotation"][0].get<float>(), val["rotation"][1].get<float>(),
                                  val["rotation"][2].get<float>(), val["rotation"][3].get<float>()};
            }
            if (val.contains("scale") && val["scale"].is_array() && val["scale"].size() >= 3) {
                tc.scale = {val["scale"][0].get<float>(), val["scale"][1].get<float>(), val["scale"][2].get<float>()};
                tDesc.scale = {val["scale"][0].get<float>(), val["scale"][1].get<float>(),
                               val["scale"][2].get<float>()};
            }
            registry->AddComponent<ECS::TransformComponent>(entity, std::move(tc));
            eDesc.transform = std::move(tDesc);

        } else if (key == "camera") {
            ECS::CameraComponent cc;
            Resource::CameraDesc cDesc;
            if (val.contains("fov")) {
                cc.fov = val["fov"].get<float>();
                cDesc.fov = cc.fov;
            }
            if (val.contains("orthoSize")) {
                cc.orthoSize = val["orthoSize"].get<float>();
                cDesc.orthoSize = cc.orthoSize;
            }
            if (val.contains("nearPlane")) {
                cc.nearPlane = val["nearPlane"].get<float>();
                cDesc.nearPlane = cc.nearPlane;
            }
            if (val.contains("farPlane")) {
                cc.farPlane = val["farPlane"].get<float>();
                cDesc.farPlane = cc.farPlane;
            }
            if (val.contains("isMain"))
                cc.isMain = val["isMain"].get<bool>();
            if (val.contains("projection")) {
                cc.projection = (val["projection"].get<std::string>() == "orthographic")
                                    ? ECS::ProjectionType::Orthographic
                                    : ECS::ProjectionType::Perspective;
                cDesc.projection = val["projection"].get<std::string>();
            }
            cDesc.isMain = cc.isMain;
            registry->AddComponent<ECS::CameraComponent>(entity, std::move(cc));
            eDesc.camera = std::move(cDesc);

        } else if (key == "light") {
            ECS::LightComponent lc;
            Resource::LightDesc lDesc;
            if (val.contains("type")) {
                const std::string &typeStr = val["type"].get<std::string>();
                if (typeStr == "directional") {
                    lc.type = 0.0f;
                    lDesc.type = "directional";
                } else if (typeStr == "point") {
                    lc.type = 1.0f;
                    lDesc.type = "point";
                } else if (typeStr == "spot") {
                    lc.type = 2.0f;
                    lDesc.type = "spot";
                }
            }
            if (val.contains("color") && val["color"].is_array() && val["color"].size() >= 4) {
                lc.strength = {val["color"][0].get<float>(), val["color"][1].get<float>(), val["color"][2].get<float>(),
                               val["color"][3].get<float>()};
            }
            if (val.contains("intensity"))
                lc.strength.w = val["intensity"].get<float>();
            if (val.contains("range"))
                lc.range = val["range"].get<float>();
            // 填充 LightDesc
            lDesc.color = {lc.strength.x, lc.strength.y, lc.strength.z, 1.0f};
            lDesc.intensity = lc.strength.w;
            lDesc.range = lc.range;
            registry->AddComponent<ECS::LightComponent>(entity, std::move(lc));
            eDesc.light = std::move(lDesc);

        } else if (key == "water") {
            registry->AddComponent<ECS::WaterComponent>(entity);
            Resource::WaterDesc wDesc;
            if (val.contains("amplitude"))
                wDesc.amplitude = val["amplitude"].get<float>();
            if (val.contains("frequency"))
                wDesc.frequency = val["frequency"].get<float>();
            if (val.contains("speed"))
                wDesc.speed = val["speed"].get<float>();
            if (val.contains("direction"))
                wDesc.direction = val["direction"].get<float>();
            eDesc.water = std::move(wDesc);
            if (m_context) {
                m_context->Logging->Warn("[Outliner] Water template needs WaterManager integration (TODO)");
            }

        } else if (key == "opaque") {
            registry->AddComponent<ECS::OpaqueTag>(entity);
            eDesc.opaque = true;
        } else if (key == "transparent") {
            registry->AddComponent<ECS::TransparentTag>(entity);
            eDesc.transparent = true;
        }
        // mesh 暂不实现（需要从 AssetBrowser 选择具体网格/材质）
    }

    // 4. 添加 SceneTagComponent（使 Outliner 的按 sceneId 过滤能查到）
    if (m_editorSceneMgr) {
        uint64_t sceneId = m_editorSceneMgr->GetActiveSceneId();
        if (sceneId != 0) {
            registry->AddComponent<SceneTagComponent>(entity, SceneTagComponent{sceneId});
        }
    }

    if (m_context) {
        m_context->Logging->Info("[Outliner] Created entity '{}' from template '{}', handle={}", t.name, t.name,
                                 handle);
    }

    // 5. 选中新创建的实体
    if (m_selectEntity) {
        m_selectEntity(entity);
    }
}