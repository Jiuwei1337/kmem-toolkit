#include "overlay_state.h"
#include "imgui.h"

#include <cstdio>
#include <string>

namespace {

const char *kTypeLabels[] = {"B", "W", "D", "F", "Q", "E"};

std::string buildRegionString() {
    std::string r;
    auto add = [&](bool on, const char *tag) {
        if (!on) return;
        if (!r.empty()) r += ",";
        r += tag;
    };
    add(g_ui.regA, "A");
    add(g_ui.regCa, "Ca");
    add(g_ui.regCd, "Cd");
    add(g_ui.regCb, "Cb");
    add(g_ui.regJh, "Jh");
    add(g_ui.regXa, "Xa");
    add(g_ui.regXs, "Xs");
    add(g_ui.regOther, "O");
    return r.empty() ? std::string("ALL") : r;
}

} // namespace

void renderSearchTab() {
    const ImGuiStyle &style = ImGui::GetStyle();
    float availW = ImGui::GetContentRegionAvail().x;

    // Target header
    if (g_ui.pid > 0) {
        ImGui::Text("目標 PID:%d %s", g_ui.pid, g_ui.pkg.empty() ? "" : g_ui.pkg.c_str());
    } else {
        ImGui::TextDisabled("目標: 尚未綁定（請點「選擇進程」或在「檢視」挑選 App）");
    }
    float topGap = style.ItemSpacing.x;
    float pickW = (availW - 2.0f * topGap) * 0.42f;
    float refW = (availW - 2.0f * topGap) * 0.29f;
    if (ImGui::Button("選擇進程##s_pick", ImVec2(pickW, 0))) {
        g_ui.undoArmed = false;
        g_ui.activeTab = 3;
        sendHelperCmd("PS", "PS");
    }
    ImGui::SameLine();
    if (ImGui::Button("刷新數值##s_refval", ImVec2(refW, 0))) {
        sendHelperCmd("RESULTS", "RESULTS 0 100");
    }
    ImGui::SameLine();
    if (ImGui::Button("清空結果##s_clr", ImVec2(-1, 0))) {
        g_ui.undoArmed = false;
        sendHelperCmd("CLEAR_RES", "CLEAR");
    }

    // Type selector B / W / D / F / Q / E
    float tW = (availW - 5.0f * style.ItemSpacing.x) / 6.0f;
    for (int i = 0; i < 6; ++i) {
        if (i > 0) ImGui::SameLine();
        bool active = (g_ui.searchTypeIdx == i);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.50f, 0.86f, 0.96f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        char lbl[16];
        std::snprintf(lbl, sizeof(lbl), "%s##vt_%d", kTypeLabels[i], i);
        if (ImGui::Button(lbl, ImVec2(tW, 0))) g_ui.searchTypeIdx = i;
        if (active) ImGui::PopStyleColor(2);
    }

    // Region checkboxes (2 neat rows of 4)
    ImGui::Checkbox("A", &g_ui.regA); ImGui::SameLine();
    ImGui::Checkbox("Ca", &g_ui.regCa); ImGui::SameLine();
    ImGui::Checkbox("Cd", &g_ui.regCd); ImGui::SameLine();
    ImGui::Checkbox("Cb", &g_ui.regCb);
    ImGui::Checkbox("Jh", &g_ui.regJh); ImGui::SameLine();
    ImGui::Checkbox("Xa", &g_ui.regXa); ImGui::SameLine();
    ImGui::Checkbox("Xs", &g_ui.regXs); ImGui::SameLine();
    ImGui::Checkbox("O", &g_ui.regOther);

    // Search expression input + Encrypted search toggle
    char exprBtn[96];
    std::snprintf(exprBtn, sizeof(exprBtn), "數值: %s##expr_btn",
                  g_ui.searchExpr.empty() ? "(點擊輸入)" : g_ui.searchExpr.c_str());
    float encChkW = ImGui::CalcTextSize("加密值").x + ImGui::GetFrameHeight() + style.ItemSpacing.x * 3.0f + 16.0f;
    float exprW = std::max(100.0f, availW - encChkW);
    if (ImGui::Button(exprBtn, ImVec2(exprW, 0))) {
        requestInputDialog("search_expr", "搜尋數值 / 範圍 / 聯合表達式",
                           "例: 100 或 90~110 或 100X8 或 100D;2.5F::64", g_ui.searchExpr, false);
    }
    ImGui::SameLine();
    ImGui::Checkbox("加密值", &g_ui.encMode);

    const char *vt = kTypeLabels[g_ui.searchTypeIdx];
    std::string regs = buildRegionString();
    float bw3 = (availW - 2.0f * style.ItemSpacing.x) / 3.0f;

    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.56f, 0.34f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    if (ImGui::Button("新搜尋##s_new", ImVec2(bw3, 0))) {
        g_ui.undoArmed = false;
        if (g_ui.encMode) {
            sendHelperCmd("SEARCH_RES", std::string("ENC_INIT ") + vt + " " + g_ui.searchExpr + " " + regs);
        } else {
            sendHelperCmd("SEARCH_RES", std::string("SEARCH ") + vt + " " + g_ui.searchExpr + " " + regs);
        }
    }
    ImGui::PopStyleColor(2);
    ImGui::SameLine();
    if (ImGui::Button("改善##s_ref", ImVec2(bw3, 0))) {
        g_ui.undoArmed = false;
        if (g_ui.encMode || g_ui.encPending) {
            sendHelperCmd("SEARCH_RES", std::string("ENC_REFINE ") + vt + " " + g_ui.searchExpr);
        } else {
            sendHelperCmd("SEARCH_RES", std::string("REFINE ") + vt + " " + g_ui.searchExpr);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("聯合##s_grp", ImVec2(bw3, 0))) {
        g_ui.undoArmed = false;
        sendHelperCmd("SEARCH_RES", std::string("GROUP ") + g_ui.searchExpr + " " + regs);
    }

    // Fuzzy row
    float bw5 = (availW - 4.0f * style.ItemSpacing.x) / 5.0f;
    if (ImGui::Button("模糊初##fz_0", ImVec2(bw5, 0))) {
        g_ui.undoArmed = false;
        sendHelperCmd("SEARCH_RES", std::string("FUZZY_INIT ") + vt + " " + regs);
    }
    ImGui::SameLine();
    if (ImGui::Button("變大##fz_inc", ImVec2(bw5, 0))) { g_ui.undoArmed = false; sendHelperCmd("SEARCH_RES", "FUZZY INC"); }
    ImGui::SameLine();
    if (ImGui::Button("變小##fz_dec", ImVec2(bw5, 0))) { g_ui.undoArmed = false; sendHelperCmd("SEARCH_RES", "FUZZY DEC"); }
    ImGui::SameLine();
    if (ImGui::Button("不變##fz_eq", ImVec2(bw5, 0))) { g_ui.undoArmed = false; sendHelperCmd("SEARCH_RES", "FUZZY UNCHANGED"); }
    ImGui::SameLine();
    if (ImGui::Button("變化##fz_ne", ImVec2(bw5, 0))) { g_ui.undoArmed = false; sendHelperCmd("SEARCH_RES", "FUZZY CHANGED"); }

    // Noise filter & Binary split + Double-confirm Undo tools
    double now = ImGui::GetTime();
    if (g_ui.undoArmed && (now - g_ui.undoArmTime > 3.5)) {
        g_ui.undoArmed = false;
    }

    if (ImGui::Button("過濾跳動##f_stable", ImVec2(bw3, 0))) {
        g_ui.undoArmed = false;
        sendHelperCmd("SEARCH_RES", "FILTER_STABLE 3 320");
    }
    ImGui::SameLine();
    if (ImGui::Button("二分試改+1##bi_test", ImVec2(bw3, 0))) {
        g_ui.undoArmed = false;
        sendHelperCmd("BISECT", "BISECT_TEST");
    }
    ImGui::SameLine();
    if (g_ui.undoArmed) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.84f, 0.18f, 0.20f, 0.98f));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.86f, 0.50f, 0.14f, 0.95f));
    }
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    if (ImGui::Button(g_ui.undoArmed ? "確認撤回?##s_undo" : "撤回##s_undo", ImVec2(bw3, 0))) {
        if (!g_ui.undoArmed) {
            g_ui.undoArmed = true;
            g_ui.undoArmTime = now;
        } else {
            g_ui.undoArmed = false;
            sendHelperCmd("UNDO_RES", "UNDO");
        }
    }
    ImGui::PopStyleColor(2);

    float bw2 = (availW - style.ItemSpacing.x) * 0.5f;
    if (ImGui::Button("保留前半##bi_1", ImVec2(bw2, 0))) { g_ui.undoArmed = false; sendHelperCmd("SEARCH_RES", "BISECT_KEEP first 1"); }
    ImGui::SameLine();
    if (ImGui::Button("保留後半##bi_2", ImVec2(bw2, 0))) { g_ui.undoArmed = false; sendHelperCmd("SEARCH_RES", "BISECT_KEEP second 1"); }

    ImGui::Separator();
    const char *hintNote = g_ui.encPending
                               ? " (加密快照就緒，改值後點「改善」)"
                               : (g_ui.fuzzyPending ? " (請先點變大/變小/不變)" : "");
    ImGui::Text("結果: %zu | 顯示: %zu%s", g_ui.totalResults, g_ui.results.size(), hintNote);

    // Batch actions row
    float bw4 = (availW - 3.0f * style.ItemSpacing.x) / 4.0f;
    if (ImGui::Button("全選##sel_all", ImVec2(bw4, 0))) {
        for (auto &r : g_ui.results) r.selected = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("反選##sel_inv", ImVec2(bw4, 0))) {
        for (auto &r : g_ui.results) r.selected = !r.selected;
    }
    ImGui::SameLine();
    if (ImGui::Button("批次修改##batch_w", ImVec2(bw4, 0))) {
        g_ui.undoArmed = false;
        requestInputDialog("search_write", "批次修改選中 (未選則改全部)",
                           "輸入目標數值", g_ui.batchEditVal, true);
    }
    ImGui::SameLine();
    if (ImGui::Button("保存選中##save_sel", ImVec2(bw4, 0))) {
        int saved = 0;
        for (const auto &r : g_ui.results) {
            if (!r.selected) continue;
            sendHelperCmd("", "SAVE_RESULT " + std::to_string(r.index));
            if (++saved >= 32) break;
        }
        sendHelperCmd("SAVED_LIST", "SAVE_LIST");
    }

    // Results table
    float listH = std::max(90.0f, ImGui::GetContentRegionAvail().y - 28.0f);
    ImGui::BeginChild("##res_scroll", ImVec2(0, listH), true);
    for (size_t i = 0; i < g_ui.results.size(); ++i) {
        auto &r = g_ui.results[i];
        char chkId[24];
        std::snprintf(chkId, sizeof(chkId), "##rs_%zu", i);
        ImGui::Checkbox(chkId, &r.selected);
        ImGui::SameLine();
        ImGui::Text("%s [%s|%s] = %s", r.addr.c_str(), r.type.c_str(),
                    r.region.c_str(), r.val.c_str());
        if (!r.encTag.empty()) {
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::TextColored(ImVec4(0.84f, 0.36f, 0.05f, 1.0f), "已加密");
        }
        ImGui::SameLine(std::max(80.0f, ImGui::GetWindowContentRegionMax().x - 76.0f));
        char hexId[24];
        std::snprintf(hexId, sizeof(hexId), "Hex##rh_%zu", i);
        if (ImGui::Button(hexId)) {
            g_ui.hexAddr = r.addr;
            g_ui.activeTab = 3;
            sendHelperCmd("HEXDUMP", "HEXDUMP " + r.addr + " 128");
        }
    }
    ImGui::EndChild();
}
