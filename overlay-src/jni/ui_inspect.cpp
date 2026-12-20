#include "overlay_state.h"
#include "imgui.h"

#include <algorithm>
#include <cstdio>
#include <string>

void renderInspectTab() {
    const ImGuiStyle &style = ImGui::GetStyle();
    float availW = ImGui::GetContentRegionAvail().x;
    float availH = ImGui::GetContentRegionAvail().y;

    // 1. Engine & LKM telemetry + Speed Status
    char spdStatus[48];
    if (!g_ui.lkmLoaded) {
        std::snprintf(spdStatus, sizeof(spdStatus), "變速: 未載入");
    } else if (!g_ui.enabled) {
        std::snprintf(spdStatus, sizeof(spdStatus), "變速: OFF (待機)");
    } else if (g_ui.softOff) {
        std::snprintf(spdStatus, sizeof(spdStatus), "變速: 1.00x 保偏移");
    } else if (g_ui.scaleMilli == 0) {
        std::snprintf(spdStatus, sizeof(spdStatus), "變速: 0x 凍結");
    } else {
        std::snprintf(spdStatus, sizeof(spdStatus), "變速: %.2fx", g_ui.scaleMilli / 1000.0f);
    }

    ImGui::Text("目標: %s | PID:%d | UID:%d | %s",
                g_ui.pkg.empty() ? "未鎖定" : g_ui.pkg.c_str(), g_ui.pid, g_ui.uid, spdStatus);
    ImGui::Text("攔截/s: vDSO %lld | VCT %lld | Sys %lld | Slp %lld",
                g_ui.rVdso, g_ui.rCntvct, g_ui.rGt, g_ui.rSleep);

    float bw2 = (availW - style.ItemSpacing.x) * 0.5f;
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.56f, 0.34f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    if (ImGui::Button("鎖定前臺進程##in_fg", ImVec2(bw2, 0))) {
        sendAction("lock_fg");
    }
    ImGui::PopStyleColor(2);
    ImGui::SameLine();
    if (ImGui::Button("重新整理進程列表##in_ps", ImVec2(bw2, 0))) {
        sendHelperCmd("PS", "PS");
    }

    // 2. Process List (expanded height so 7+ processes are visible, full-width tappable buttons)
    if (ImGui::CollapsingHeader("進程列表 (點擊同時鎖定 PID 與變速 UID)", ImGuiTreeNodeFlags_DefaultOpen)) {
        float psH = std::max(240.0f, availH * 0.44f);
        ImGui::BeginChild("##ps_list", ImVec2(0, psH), true);
        if (g_ui.procs.empty()) {
            ImGui::TextDisabled("點擊「鎖定前臺進程」或「重新整理進程列表」...");
        }
        for (size_t i = 0; i < g_ui.procs.size(); ++i) {
            const auto &p = g_ui.procs[i];
            bool active = (g_ui.pid == p.pid && p.pid > 0);
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.54f, 0.34f, 0.96f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            }
            char lbl[180];
            std::snprintf(lbl, sizeof(lbl), "[%d] %s##ps_%zu", p.pid, p.name.c_str(), i);
            if (ImGui::Button(lbl, ImVec2(-1, 0))) {
                std::string arg = std::to_string(p.pid) + "\t" + std::to_string(p.uid) + "\t" + p.name;
                sendAction("attach_pid", arg.c_str());
            }
            if (active) ImGui::PopStyleColor(2);
        }
        ImGui::EndChild();
    }

    // 3. Hex Viewer
    if (ImGui::CollapsingHeader("記憶體 Hex 檢視器")) {
        char addrBtn[96];
        std::snprintf(addrBtn, sizeof(addrBtn), "位址: %s##in_addr",
                      g_ui.hexAddr.empty() ? "(點擊輸入 Hex)" : g_ui.hexAddr.c_str());
        if (ImGui::Button(addrBtn, ImVec2(availW * 0.62f, 0))) {
            requestInputDialog("hex_addr", "輸入十六進位記憶體位址", "例如 7becc38000", g_ui.hexAddr, false);
        }
        ImGui::SameLine();
        if (ImGui::Button("讀取 128B##in_read", ImVec2(-1, 0)) && !g_ui.hexAddr.empty()) {
            sendHelperCmd("HEXDUMP", "HEXDUMP " + g_ui.hexAddr + " 128");
        }

        ImGui::BeginChild("##hex_box", ImVec2(0, 150.0f), true);
        ImGui::SetWindowFontScale(0.78f);
        for (const auto &l : g_ui.hexLines) {
            ImGui::TextUnformatted(l.c_str());
        }
        ImGui::SetWindowFontScale(1.0f);
        ImGui::EndChild();
    }

    // 4. Maps & Module Base
    if (ImGui::CollapsingHeader("記憶體區段 (/proc/pid/maps) 與 .so 基底")) {
        ImGui::Checkbox("僅 rw-p 可寫區段##in_rw", &g_ui.mapsRwOnly);
        ImGui::SameLine();
        if (ImGui::Button("讀取 Maps##in_maps", ImVec2(-1, 0))) {
            sendHelperCmd("MAPS", g_ui.mapsRwOnly ? "MAPS rw" : "MAPS all");
        }
        if (ImGui::Button(("查 .so 基底: " + g_ui.modQuery + "##in_mod").c_str(), ImVec2(availW * 0.65f, 0))) {
            requestInputDialog("mod_so", "查詢載入模組基底 (.so 名稱)", "例如 libil2cpp.so", g_ui.modQuery, false);
        }
        if (!g_ui.modResult.empty()) {
            ImGui::SameLine();
            ImGui::Text("%s", g_ui.modResult.c_str());
        }

        ImGui::BeginChild("##maps_box", ImVec2(0, 140.0f), true);
        ImGui::SetWindowFontScale(0.78f);
        for (const auto &l : g_ui.mapLines) {
            ImGui::TextUnformatted(l.c_str());
        }
        ImGui::SetWindowFontScale(1.0f);
        ImGui::EndChild();
    }

    // 5. Safe Quit (relocated from top bar to prevent accidental taps)
    ImGui::Separator();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.82f, 0.22f, 0.24f, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    if (ImGui::Button("徹底退出##in_quit", ImVec2(-1, 0))) {
        sendAction("quit");
    }
    ImGui::PopStyleColor(2);
}
