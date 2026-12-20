#include "overlay_state.h"
#include "imgui.h"

#include <cstdio>
#include <string>

void renderSavedTab() {
    const ImGuiStyle &style = ImGui::GetStyle();
    float availW = ImGui::GetContentRegionAvail().x;
    float bw4 = (availW - 3.0f * style.ItemSpacing.x) / 4.0f;

    if (ImGui::Button("刷新##sv_ref", ImVec2(bw4, 0))) {
        sendHelperCmd("SAVED_LIST", "SAVE_LIST");
    }
    ImGui::SameLine();
    if (ImGui::Button("全選##sv_all", ImVec2(bw4, 0))) {
        for (auto &s : g_ui.saved) s.checked = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("反選##sv_inv", ImVec2(bw4, 0))) {
        for (auto &s : g_ui.saved) s.checked = !s.checked;
    }
    ImGui::SameLine();
    if (ImGui::Button("刪除##sv_del", ImVec2(bw4, 0))) {
        for (const auto &s : g_ui.saved) {
            if (s.checked) sendHelperCmd("", "SAVE_DEL " + std::to_string(s.id));
        }
        sendHelperCmd("SAVED_LIST", "SAVE_LIST");
    }

    float bw3 = (availW - 2.0f * style.ItemSpacing.x) / 3.0f;
    float bw4b = (availW - 3.0f * style.ItemSpacing.x) / 4.0f;
    if (ImGui::Button("全部凍結##sv_f1", ImVec2(bw4b, 0))) {
        sendHelperCmd("", "SAVE_FREEZE_ALL 1");
        sendHelperCmd("SAVED_LIST", "SAVE_LIST");
    }
    ImGui::SameLine();
    if (ImGui::Button("全部解凍##sv_f0", ImVec2(bw4b, 0))) {
        sendHelperCmd("", "SAVE_FREEZE_ALL 0");
        sendHelperCmd("SAVED_LIST", "SAVE_LIST");
    }
    ImGui::SameLine();
    if (ImGui::Button("匯出 .ct##sv_exp", ImVec2(bw4b, 0))) {
        requestInputDialog("ct_export_path", "匯出 .ct 檔案路徑",
                           "/data/1/tables/export.ct", g_ui.customCtPath, false);
    }
    ImGui::SameLine();
    char ivLbl[24];
    std::snprintf(ivLbl, sizeof(ivLbl), "%dms##iv_cyc", g_ui.freezeIntervalMs);
    if (ImGui::Button(ivLbl, ImVec2(bw4b, 0))) {
        int next = 100;
        if (g_ui.freezeIntervalMs <= 50) next = 100;
        else if (g_ui.freezeIntervalMs <= 100) next = 250;
        else if (g_ui.freezeIntervalMs <= 250) next = 500;
        else next = 50;
        g_ui.freezeIntervalMs = next;
        sendHelperCmd("", "FREEZE_INTERVAL " + std::to_string(next));
    }

    // Saved items list
    float savedH = std::max(90.0f, ImGui::GetContentRegionAvail().y * 0.44f);
    ImGui::BeginChild("##sv_list", ImVec2(0, savedH), true);
    for (size_t i = 0; i < g_ui.saved.size(); ++i) {
        auto &s = g_ui.saved[i];
        char chkId[24];
        std::snprintf(chkId, sizeof(chkId), "##sc_%d", s.id);
        ImGui::Checkbox(chkId, &s.checked);
        ImGui::SameLine();

        char fzId[24];
        std::snprintf(fzId, sizeof(fzId), "凍##sf_%d", s.id);
        bool fz = s.frozen;
        if (ImGui::Checkbox(fzId, &fz)) {
            sendHelperCmd("", "SAVE_SET " + std::to_string(s.id) + " frozen " + (fz ? "1" : "0"));
            sendHelperCmd("SAVED_LIST", "SAVE_LIST");
        }
        ImGui::SameLine();

        char nmBtn[96];
        std::snprintf(nmBtn, sizeof(nmBtn), "%s##sn_%d", s.name.c_str(), s.id);
        if (ImGui::Button(nmBtn)) {
            std::string req = "saved_rename_" + std::to_string(s.id);
            requestInputDialog(req.c_str(), "重新命名變數", "名稱 (無空白)", s.name, false);
        }
        ImGui::SameLine();

        char valBtn[64];
        std::snprintf(valBtn, sizeof(valBtn), "%s##sv_%d", s.liveVal.c_str(), s.id);
        if (ImGui::Button(valBtn)) {
            std::string req = "saved_edit_" + std::to_string(s.id);
            std::string dlgTitle = s.encTag.empty() ? "修改數值" : "修改數值 (自動加密寫入)";
            requestInputDialog(req.c_str(), dlgTitle.c_str(), "輸入新數值", s.liveVal, true);
        }
        if (!s.encTag.empty()) {
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::TextColored(ImVec4(0.84f, 0.36f, 0.05f, 1.0f), "已加密");
        }
        ImGui::SameLine(0.0f, 6.0f);
        std::string shortAddr = (s.addr.size() > 6) ? (".." + s.addr.substr(s.addr.size() - 6)) : s.addr;
        ImGui::TextDisabled("[%s|%s]", shortAddr.c_str(), s.type.c_str());
    }
    ImGui::EndChild();

    // Smart Nearby Radar + 1-level Sub-pointer Inspector
    if (ImGui::CollapsingHeader("智慧周邊雷達 (±4KB 變化 & ±512B 1級子指標)", ImGuiTreeNodeFlags_DefaultOpen)) {
        std::string center = g_ui.radarCenterAddr;
        for (const auto &s : g_ui.saved) {
            if (s.checked) { center = s.addr; break; }
        }
        if (center.empty() && !g_ui.saved.empty()) center = g_ui.saved[0].addr;
        g_ui.radarCenterAddr = center;

        ImGui::Text("圓心位址: %s", center.empty() ? "(請先保存並勾選項目)" : center.c_str());
        if (ImGui::Button("拍攝 ±4KB 快照##rd_snap", ImVec2(bw3, 0)) && !center.empty()) {
            sendHelperCmd("RADAR_INIT", "RADAR_INIT " + center);
        }
        ImGui::SameLine();
        if (ImGui::Button("偵測變化##rd_diff", ImVec2(bw3, 0))) {
            sendHelperCmd("RADAR_DIFF", "RADAR_DIFF");
        }
        ImGui::SameLine();
        if (ImGui::Button("掃描子指標##rd_ptr", ImVec2(bw3, 0)) && !center.empty()) {
            sendHelperCmd("RADAR_PTRS", "RADAR_PTRS " + center);
        }

        float bw2 = (availW - style.ItemSpacing.x) * 0.5f;
        if (ImGui::Button("找基址 (1~2級)##ptr_scan", ImVec2(bw2, 0)) && !center.empty()) {
            sendHelperCmd("PTR_SCAN", "PTR_SCAN " + center + " 4096 2");
        }
        ImGui::SameLine();
        if (ImGui::Button("複篩基址 (重開後)##ptr_re", ImVec2(bw2, 0)) && !center.empty()) {
            sendHelperCmd("PTR_RESCAN", "PTR_RESCAN " + center);
        }

        float rdH = std::max(72.0f, ImGui::GetContentRegionAvail().y - 24.0f);
        ImGui::BeginChild("##rd_out", ImVec2(0, rdH), true);
        if (!g_ui.radarStatus.empty()) {
            ImGui::TextColored(ImVec4(0.10f, 0.42f, 0.78f, 1.0f), "%s", g_ui.radarStatus.c_str());
            ImGui::Separator();
        }
        if (!g_ui.ptrChains.empty()) {
            ImGui::TextColored(ImVec4(0.68f, 0.30f, 0.05f, 1.0f), "靜態基址鏈 (%zu):", g_ui.ptrChains.size());
            ImGui::SetWindowFontScale(0.84f);
            for (const auto &ch : g_ui.ptrChains) {
                ImGui::TextUnformatted(ch.c_str());
            }
            ImGui::SetWindowFontScale(1.0f);
        }
        if (!g_ui.radarDiffs.empty()) {
            ImGui::TextColored(ImVec4(0.10f, 0.42f, 0.78f, 1.0f), "變化偏移 (%zu):", g_ui.radarDiffs.size());
            for (size_t i = 0; i < g_ui.radarDiffs.size(); ++i) {
                const auto &d = g_ui.radarDiffs[i];
                ImGui::Text("%s (%s) D:%s F:%s", d.offset.c_str(), d.addr.c_str(),
                            d.i32Change.c_str(), d.f32Change.c_str());
                ImGui::SameLine();
                char ab[24];
                std::snprintf(ab, sizeof(ab), "+保存##rda_%zu", i);
                if (ImGui::Button(ab)) {
                    sendHelperCmd("", "SAVE_ADD " + d.addr + " D Radar" + d.offset + " 0 0");
                    sendHelperCmd("SAVED_LIST", "SAVE_LIST");
                }
            }
        }
        if (!g_ui.radarPtrs.empty()) {
            ImGui::TextColored(ImVec4(0.12f, 0.52f, 0.30f, 1.0f), "1級子指標 (%zu):", g_ui.radarPtrs.size());
            for (size_t i = 0; i < g_ui.radarPtrs.size(); ++i) {
                const auto &p = g_ui.radarPtrs[i];
                ImGui::Text("%s -> %s [%s] D:[%s]", p.offset.c_str(), p.ptrAddr.c_str(),
                            p.region.c_str(), p.i32Preview.c_str());
                ImGui::SameLine();
                char hb[24];
                std::snprintf(hb, sizeof(hb), "Hex##rdh_%zu", i);
                if (ImGui::Button(hb)) {
                    g_ui.hexAddr = p.ptrAddr;
                    g_ui.activeTab = 3;
                    sendHelperCmd("HEXDUMP", "HEXDUMP " + p.ptrAddr + " 128");
                }
            }
        }
        ImGui::EndChild();
    }
}
