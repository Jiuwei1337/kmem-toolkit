#include "overlay_state.h"
#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

void renderExecTab() {
    const ImGuiStyle &style = ImGui::GetStyle();
    float availW = ImGui::GetContentRegionAvail().x;

    // 1. Speed Control Section (UidSpeed LKM)
    if (ImGui::CollapsingHeader("速度控制 (uid_speed.ko)", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (!g_ui.lkmLoaded) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.56f, 0.34f, 0.96f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            if (ImGui::Button("一鍵載入 /data/1/uid_speed.ko##ex_load", ImVec2(-1, 0))) {
                sendAction("load_lkm");
            }
            ImGui::PopStyleColor(2);
        } else {
            if (g_ui.uid > 1000) {
                ImGui::Text("變速目標: %s (UID %d)",
                            g_ui.pkg.empty() ? "App" : g_ui.pkg.c_str(), g_ui.uid);
            } else {
                ImGui::TextDisabled("變速目標: 請先在「檢視」進程列表點擊目標 App");
            }

            float halfW = (availW - style.ItemSpacing.x) * 0.5f;
            const char *offLbl = (g_ui.enabled && g_ui.softOff) ? "原速保偏移 (1x)##ex_off" : "關閉加速 (OFF)##ex_off";
            if (ImGui::Button(offLbl, ImVec2(halfW, 0))) sendAction("off");
            ImGui::SameLine();
            bool frozen = (g_ui.enabled && g_ui.scaleMilli == 0);
            if (frozen) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.48f, 0.86f, 0.96f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            }
            if (ImGui::Button(frozen ? "解凍時間##ex_fz" : "凍結時間 (0x)##ex_fz", ImVec2(halfW, 0))) {
                sendAction("freeze_toggle");
            }
            if (frozen) ImGui::PopStyleColor(2);

            // Normal speed presets
            static const int presets[] = {500, 1000, 2000, 4000, 8000};
            static const char *pLbls[] = {"0.5x##ep0", "1.0x##ep1", "2.0x##ep2", "4.0x##ep3", "8.0x##ep4"};
            float pW = (availW - 4.0f * style.ItemSpacing.x) * 0.2f;
            for (int i = 0; i < 5; ++i) {
                if (i > 0) ImGui::SameLine();
                bool act = (g_ui.enabled && g_ui.scaleMilli == presets[i]);
                if (act) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.56f, 0.34f, 0.96f));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
                }
                if (ImGui::Button(pLbls[i], ImVec2(pW, 0))) {
                    char buf[16];
                    std::snprintf(buf, sizeof(buf), "%d", presets[i]);
                    g_ui.sliderSpeed = presets[i] / 1000.0f;
                    sendAction("set_scale", buf);
                }
                if (act) ImGui::PopStyleColor(2);
            }

            // 0.1x ~ 100x slider + manual native numeric input
            float manualW = ImGui::CalcTextSize("手動輸入").x + style.FramePadding.x * 2.5f;
            float sliderW = std::max(80.0f, availW - manualW - style.ItemSpacing.x);
            ImGui::SetNextItemWidth(sliderW);
            if (ImGui::SliderFloat("##ex_spd", &g_ui.sliderSpeed, 0.1f, 100.0f, "%.2fx")) {
                g_ui.sliderDragging = true;
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                g_ui.sliderDragging = false;
                int m = std::max(100, std::min(100000, (int)std::lround(g_ui.sliderSpeed * 1000.0f)));
                char buf[16];
                std::snprintf(buf, sizeof(buf), "%d", m);
                sendAction("set_scale", buf);
            }
            ImGui::SameLine();
            if (ImGui::Button("手動輸入##ex_man", ImVec2(manualW, 0))) {
                char initBuf[16];
                std::snprintf(initBuf, sizeof(initBuf), "%.2f", g_ui.sliderSpeed);
                requestInputDialog("speed_manual", "手動輸入常態變速倍率 (0.001 ~ 10000)",
                                   "輸入倍率，例如 3.5 或 200", initBuf, true);
            }

            // Compact 3-button row: [打開小窗 / 關閉小窗] [倍率循環] [自訂]
            float col1W = availW * 0.44f;
            float col2W = availW * 0.28f;
            if (g_ui.boostWinOpen) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.88f, 0.44f, 0.06f, 0.96f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.95f, 0.84f, 0.62f, 0.96f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.18f, 0.10f, 0.02f, 1.0f));
            }
            if (ImGui::Button(g_ui.boostWinOpen ? "關閉小窗##ex_twin" : "打開小窗##ex_twin", ImVec2(col1W, 0))) {
                sendAction("toggle_boost_win");
            }
            ImGui::PopStyleColor(2);
            ImGui::SameLine();

            char boostCycLbl[32];
            std::snprintf(boostCycLbl, sizeof(boostCycLbl), "%.1fx##bp_cyc", g_ui.boostScaleMilli / 1000.0f);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.86f, 0.45f, 0.08f, 0.96f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            if (ImGui::Button(boostCycLbl, ImVec2(col2W, 0))) {
                int nextBoost = 2000;
                if (g_ui.boostScaleMilli < 3500) nextBoost = 5000;
                else if (g_ui.boostScaleMilli < 8500) nextBoost = 10000;
                else nextBoost = 2000;
                char buf[16];
                std::snprintf(buf, sizeof(buf), "%d", nextBoost);
                sendAction("set_boost_scale", buf);
            }
            ImGui::PopStyleColor(2);
            ImGui::SameLine();
            if (ImGui::Button("自訂##bp_cust", ImVec2(-1, 0))) {
                char initBuf[16];
                std::snprintf(initBuf, sizeof(initBuf), "%.1f", g_ui.boostScaleMilli / 1000.0f);
                requestInputDialog("boost_manual", "自訂臨時變速倍率 (0.001 ~ 10000)",
                                   "輸入倍率，例如 8.0 或 500", initBuf, true);
            }

            // Compact 3-button row: [時間跳轉] [+Ns] [自訂]
            char jmpGoLbl[40];
            if (g_ui.totalJumpMs != 0) {
                std::snprintf(jmpGoLbl, sizeof(jmpGoLbl), "時間跳轉(%+.0fs)##ej_go", g_ui.totalJumpMs / 1000.0);
            } else {
                std::snprintf(jmpGoLbl, sizeof(jmpGoLbl), "時間跳轉##ej_go");
            }
            char jmpValLbl[32];
            std::snprintf(jmpValLbl, sizeof(jmpValLbl), "%+ds##ej_val", g_ui.customJumpSec);

            if (ImGui::Button(jmpGoLbl, ImVec2(col1W, 0))) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(g_ui.customJumpSec) * 1000LL);
                sendAction("jump", buf);
            }
            ImGui::SameLine();
            if (ImGui::Button(jmpValLbl, ImVec2(col2W, 0))) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(g_ui.customJumpSec) * 1000LL);
                sendAction("jump", buf);
            }
            ImGui::SameLine();
            if (ImGui::Button("自訂##ej_man", ImVec2(-1, 0))) {
                char initBuf[24];
                std::snprintf(initBuf, sizeof(initBuf), "%d", g_ui.customJumpSec);
                requestInputDialog("jump_manual", "輸入時間跳轉秒數 (可填負數)",
                                   "例: 60 / 3600 / 86400 / -60", initBuf, true);
            }

            // Stage 3.4/3.5 Toggles
            float col2 = ImGui::GetCursorStartPos().x + availW * 0.52f;
            bool rt = g_ui.rt;
            if (ImGui::Checkbox("REALTIME##ex_rt", &rt)) sendAction("set_rt", rt ? "1" : "0");
            ImGui::SameLine(col2);
            bool slp = g_ui.sleep;
            if (ImGui::Checkbox("睡眠縮放##ex_slp", &slp)) sendAction("set_sleep", slp ? "1" : "0");
            bool vct = g_ui.vct;
            if (ImGui::Checkbox("vDSO/CNTVCT##ex_vct", &vct)) sendAction("set_vct", vct ? "1" : "0");
            ImGui::SameLine(col2);
            bool psd = g_ui.paused;
            if (ImGui::Checkbox("掛起進程##ex_psd", &psd)) sendAction("set_pause", psd ? "1" : "0");
        }
    }

    ImGui::Separator();

    // 2. .ct Table & Local Batch Macro Section
    if (ImGui::CollapsingHeader(".ct 地址表 / 本地批次巨集 (/data/1/tables)", ImGuiTreeNodeFlags_DefaultOpen)) {
        float halfW = (availW - style.ItemSpacing.x) * 0.5f;
        if (ImGui::Button("重整列表##tb_ref", ImVec2(halfW, 0))) {
            sendAction("list_tables");
        }
        ImGui::SameLine();
        if (ImGui::Button("匯入指定 .ct##tb_imp", ImVec2(halfW, 0))) {
            requestInputDialog("ct_import_path", "匯入 .ct 檔案路徑",
                               "/data/1/tables/export.ct", g_ui.customCtPath, false);
        }

        float listH = std::max(72.0f, ImGui::GetContentRegionAvail().y - 24.0f);
        ImGui::BeginChild("##tb_list", ImVec2(0, listH), true);
        if (g_ui.tableFiles.empty()) {
            ImGui::TextDisabled("/data/1/tables/ 目前無 .ct 或 .kmem 檔案");
        } else {
            for (size_t i = 0; i < g_ui.tableFiles.size(); ++i) {
                const std::string &fn = g_ui.tableFiles[i];
                bool isCt = (fn.size() >= 3 && fn.substr(fn.size() - 3) == ".ct");
                ImGui::Text("%s", fn.c_str());
                ImGui::SameLine();
                char btn[32];
                std::snprintf(btn, sizeof(btn), "%s##tb_%zu", isCt ? "匯入" : "執行", i);
                if (ImGui::Button(btn)) {
                    std::string full = "/data/1/tables/" + fn;
                    if (isCt) sendHelperCmd("CT_IMPORT", "CT_IMPORT " + full);
                    else sendHelperCmd("SCRIPT_LOG", "RUN_SCRIPT " + full);
                }
            }
        }
        for (const auto &l : g_ui.scriptLogs) {
            ImGui::TextDisabled("%s", l.c_str());
        }
        ImGui::EndChild();
    }
}
