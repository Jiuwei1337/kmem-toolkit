#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "imgui.h"
#include "imgui_impl_opengl3.h"
#include "overlay_state.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "KMemImGui", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "KMemImGui", __VA_ARGS__)

UiState g_ui;

static JavaVM *g_jvm = nullptr;
static jobject g_serviceObj = nullptr;
static jmethodID g_onActionMid = nullptr;
static jmethodID g_onInputMid = nullptr;

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLSurface g_surf = EGL_NO_SURFACE;
static EGLConfig g_eglCfg = nullptr;
static ANativeWindow *g_win = nullptr;
static ImGuiContext *g_imguiCtx = nullptr;
static int g_width = 0;
static int g_height = 0;
static float g_density = 3.0f;
static bool g_loggedFirstFrame = false;

static JNIEnv *acquireEnv(bool &attached) {
    attached = false;
    if (!g_jvm) return nullptr;
    JNIEnv *env = nullptr;
    if (g_jvm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (g_jvm->AttachCurrentThread(&env, nullptr) != JNI_OK) return nullptr;
        attached = true;
    }
    return env;
}

void sendAction(const char *action, const char *arg) {
    if (!g_serviceObj || !g_onActionMid) return;
    bool attached = false;
    JNIEnv *env = acquireEnv(attached);
    if (!env) return;
    jstring jAct = env->NewStringUTF(action ? action : "");
    jstring jArg = env->NewStringUTF(arg ? arg : "");
    env->CallVoidMethod(g_serviceObj, g_onActionMid, jAct, jArg);
    env->DeleteLocalRef(jAct);
    env->DeleteLocalRef(jArg);
    if (attached) g_jvm->DetachCurrentThread();
}

void sendHelperCmd(const char *kind, const std::string &cmd) {
    std::string packed = std::string(kind ? kind : "") + "\n" + cmd;
    sendAction("helper_cmd", packed.c_str());
}

void requestInputDialog(const char *reqId, const char *title, const char *hint,
                        const std::string &initial, bool numeric) {
    if (!g_serviceObj || !g_onInputMid) return;
    bool attached = false;
    JNIEnv *env = acquireEnv(attached);
    if (!env) return;
    jstring jReq = env->NewStringUTF(reqId ? reqId : "");
    jstring jTitle = env->NewStringUTF(title ? title : "");
    jstring jHint = env->NewStringUTF(hint ? hint : "");
    jstring jInit = env->NewStringUTF(initial.c_str());
    env->CallVoidMethod(g_serviceObj, g_onInputMid, jReq, jTitle, jHint, jInit,
                        numeric ? JNI_TRUE : JNI_FALSE);
    env->DeleteLocalRef(jReq);
    env->DeleteLocalRef(jTitle);
    env->DeleteLocalRef(jHint);
    env->DeleteLocalRef(jInit);
    if (attached) g_jvm->DetachCurrentThread();
}

static std::vector<std::string> splitTab(const std::string &line) {
    std::vector<std::string> cols;
    std::stringstream ss(line);
    std::string col;
    while (std::getline(ss, col, '\t')) cols.push_back(col);
    return cols;
}

static void handleIncomingData(const std::string &kind, const std::string &payload) {
    if (kind == "INPUT") {
        size_t tab = payload.find('\t');
        if (tab == std::string::npos) return;
        std::string req = payload.substr(0, tab);
        std::string val = payload.substr(tab + 1);
        if (val.empty()) return;

        if (req == "search_expr") {
            g_ui.searchExpr = val;
        } else if (req == "search_write") {
            g_ui.batchEditVal = val;
            std::string csv;
            for (const auto &r : g_ui.results) {
                if (!r.selected) continue;
                if (!csv.empty()) csv += ",";
                csv += std::to_string(r.index);
            }
            sendHelperCmd("", std::string("WRITE_LIST ") + (csv.empty() ? "all" : csv) + " " + val);
            sendHelperCmd("RESULTS", "RESULTS 0 100");
        } else if (req.rfind("saved_rename_", 0) == 0) {
            std::string id = req.substr(13);
            std::string safe = val;
            for (char &c : safe) if (c == ' ') c = '_';
            sendHelperCmd("", "SAVE_SET " + id + " name " + safe);
            sendHelperCmd("SAVED_LIST", "SAVE_LIST");
        } else if (req.rfind("saved_edit_", 0) == 0) {
            std::string id = req.substr(11);
            sendHelperCmd("", "SAVE_SET " + id + " val " + val);
            sendHelperCmd("SAVED_LIST", "SAVE_LIST");
        } else if (req == "ct_export_path") {
            g_ui.customCtPath = val;
            sendHelperCmd("", "CT_EXPORT " + val);
            sendAction("list_tables");
        } else if (req == "ct_import_path") {
            g_ui.customCtPath = val;
            sendHelperCmd("SAVED_LIST", "CT_IMPORT " + val);
            sendHelperCmd("SAVED_LIST", "SAVE_LIST");
        } else if (req == "hex_addr") {
            g_ui.hexAddr = val;
            sendHelperCmd("HEXDUMP", "HEXDUMP " + val + " 128");
        } else if (req == "mod_so") {
            g_ui.modQuery = val;
            sendHelperCmd("MODBASE", "MODBASE " + val);
        } else if (req == "jump_manual") {
            long long sec = std::strtoll(val.c_str(), nullptr, 10);
            if (sec != 0) {
                if (sec < -31536000LL) sec = -31536000LL;
                if (sec > 31536000LL) sec = 31536000LL;
                g_ui.customJumpSec = static_cast<int>(sec);
            }
        }
        return;
    }

    if (kind == "SEARCH_RES" || kind == "RESULTS" || kind == "CLEAR_RES" || kind == "BISECT" || kind == "UNDO_RES") {
        if (kind == "CLEAR_RES") {
            g_ui.results.clear();
            g_ui.totalResults = 0;
            g_ui.fuzzyPending = false;
            g_ui.encPending = false;
            return;
        }
        if (kind == "UNDO_RES") {
            size_t cpos = payload.find("count=");
            size_t fpos = payload.find("fuzzy=");
            size_t epos = payload.find("enc=");
            if (cpos != std::string::npos) {
                g_ui.totalResults = static_cast<size_t>(std::strtoull(payload.c_str() + cpos + 6, nullptr, 10));
            }
            if (fpos != std::string::npos) {
                g_ui.fuzzyPending = (std::atoi(payload.c_str() + fpos + 6) != 0);
            }
            g_ui.encPending = (epos != std::string::npos && std::atoi(payload.c_str() + epos + 4) != 0);
            if (!g_ui.fuzzyPending && !g_ui.encPending) {
                sendHelperCmd("RESULTS", "RESULTS 0 100");
            } else {
                g_ui.results.clear();
            }
            return;
        }
        if (kind == "SEARCH_RES") {
            if (payload.rfind("OK FUZZY ", 0) == 0) {
                g_ui.totalResults = static_cast<size_t>(std::strtoull(payload.c_str() + 9, nullptr, 10));
                g_ui.fuzzyPending = true;
                g_ui.encPending = false;
                g_ui.results.clear();
                return;
            }
            if (payload.rfind("OK ENC_INIT ", 0) == 0) {
                g_ui.totalResults = static_cast<size_t>(std::strtoull(payload.c_str() + 12, nullptr, 10));
                g_ui.fuzzyPending = false;
                g_ui.encPending = true;
                g_ui.results.clear();
                return;
            }
            if (payload.rfind("OK COUNT ", 0) == 0) {
                g_ui.totalResults = static_cast<size_t>(std::strtoull(payload.c_str() + 9, nullptr, 10));
                g_ui.fuzzyPending = (payload.find("fuzzy=1") != std::string::npos);
                g_ui.encPending = (payload.find("enc=1") != std::string::npos);
                if (!g_ui.fuzzyPending && !g_ui.encPending) {
                    sendHelperCmd("RESULTS", "RESULTS 0 100");
                } else {
                    g_ui.results.clear();
                }
            }
            return;
        }
        if (kind == "RESULTS" || kind == "RESULTS_LIVE") {
            std::istringstream iss(payload);
            std::string line;
            if (std::getline(iss, line) && line.rfind("OK TOTAL ", 0) == 0) {
                std::unordered_set<std::string> prevSelected;
                for (const auto &old : g_ui.results) {
                    if (old.selected) prevSelected.insert(old.addr);
                }
                g_ui.results.clear();
                g_ui.totalResults = static_cast<size_t>(std::strtoull(line.c_str() + 9, nullptr, 10));
                g_ui.fuzzyPending = false;
                g_ui.encPending = false;
                while (std::getline(iss, line)) {
                    auto c = splitTab(line);
                    if (c.size() >= 5) {
                        ResultRow rr;
                        rr.index = static_cast<size_t>(std::strtoull(c[0].c_str(), nullptr, 10));
                        rr.addr = c[1];
                        rr.type = c[2];
                        rr.region = c[3];
                        rr.val = c[4];
                        if (c.size() >= 6) rr.encTag = c[5];
                        if (c.size() >= 7) rr.rawVal = c[6];
                        rr.selected = (prevSelected.count(rr.addr) > 0);
                        g_ui.results.push_back(std::move(rr));
                    }
                }
            }
        }
        return;
    }

    if (kind == "SAVED_LIST") {
        std::istringstream iss(payload);
        std::string line;
        if (std::getline(iss, line) && line.rfind("OK SAVED_LIST", 0) == 0) {
            std::unordered_set<int> prevChecked;
            for (const auto &old : g_ui.saved) {
                if (old.checked) prevChecked.insert(old.id);
            }
            g_ui.saved.clear();
            while (std::getline(iss, line)) {
                auto c = splitTab(line);
                if (c.size() >= 7) {
                    SavedRow sr;
                    sr.id = std::atoi(c[0].c_str());
                    sr.addr = c[1];
                    sr.type = c[2];
                    sr.name = c[3];
                    sr.targetVal = c[4];
                    sr.liveVal = c[5];
                    sr.frozen = (std::atoi(c[6].c_str()) != 0);
                    if (c.size() >= 8) sr.encTag = c[7];
                    sr.checked = (prevChecked.count(sr.id) > 0);
                    g_ui.saved.push_back(std::move(sr));
                }
            }
        }
        return;
    }

    if (kind == "RADAR_INIT") {
        g_ui.radarDiffs.clear();
        g_ui.radarPtrs.clear();
        g_ui.ptrChains.clear();
        if (payload.rfind("OK RADAR_INIT", 0) == 0) {
            g_ui.radarStatus = "已拍攝 ±4KB 快照，請回遊戲讓數值變動後點「偵測變化」";
        } else {
            g_ui.radarStatus = "快照失敗: " + payload;
        }
        return;
    }

    if (kind == "RADAR_DIFF") {
        g_ui.radarDiffs.clear();
        std::istringstream iss(payload);
        std::string line;
        std::getline(iss, line);
        if (line.rfind("OK RADAR_DIFF", 0) != 0) {
            g_ui.radarStatus = "偵測失敗: " + line;
            return;
        }
        while (std::getline(iss, line)) {
            auto c = splitTab(line);
            if (c.size() >= 4) {
                g_ui.radarDiffs.push_back({c[0], c[1], c[2], c[3]});
            }
        }
        if (g_ui.radarDiffs.empty()) {
            g_ui.radarStatus = "±4KB 內尚無數值變化";
        } else {
            g_ui.radarStatus = "偵測到 " + std::to_string(g_ui.radarDiffs.size()) + " 處變化";
        }
        return;
    }

    if (kind == "RADAR_PTRS") {
        g_ui.radarPtrs.clear();
        std::istringstream iss(payload);
        std::string line;
        std::getline(iss, line);
        if (line.rfind("OK RADAR_PTRS", 0) != 0) {
            g_ui.radarStatus = "掃描子指標失敗: " + line;
            return;
        }
        while (std::getline(iss, line)) {
            auto c = splitTab(line);
            if (c.size() >= 5) {
                g_ui.radarPtrs.push_back({c[0], c[1], c[2], c[3], c[4]});
            }
        }
        if (g_ui.radarPtrs.empty()) {
            g_ui.radarStatus = "±512B 內未掃到指向堆積的子指標";
        } else {
            g_ui.radarStatus = "掃描到 " + std::to_string(g_ui.radarPtrs.size()) + " 個子指標";
        }
        return;
    }

    if (kind == "PTR_SCAN" || kind == "PTR_RESCAN") {
        g_ui.ptrChains.clear();
        std::istringstream iss(payload);
        std::string line;
        std::getline(iss, line);
        if (line.rfind("OK PTR_", 0) != 0) {
            g_ui.radarStatus = "基址掃描失敗: " + line;
            return;
        }
        while (std::getline(iss, line)) {
            auto c = splitTab(line);
            if (c.size() >= 2) {
                g_ui.ptrChains.push_back(c[0] + " -> " + c[1]);
            }
        }
        if (g_ui.ptrChains.empty()) {
            g_ui.radarStatus = (kind == "PTR_SCAN")
                                   ? "未找到 1~2 級靜態基址（深層指標建議用電腦 CE）"
                                   : "重開後無存活基址鏈（可能需更深層指標）";
        } else {
            g_ui.radarStatus = ((kind == "PTR_SCAN") ? "找到 " : "複篩剩餘 ") +
                               std::to_string(g_ui.ptrChains.size()) + " 條靜態基址鏈（已存檔可供重開複篩）";
        }
        return;
    }

    if (kind == "HEXDUMP") {
        g_ui.hexLines.clear();
        std::istringstream iss(payload);
        std::string line;
        while (std::getline(iss, line)) g_ui.hexLines.push_back(line);
        return;
    }

    if (kind == "MAPS") {
        g_ui.mapLines.clear();
        std::istringstream iss(payload);
        std::string line;
        while (std::getline(iss, line)) g_ui.mapLines.push_back(line);
        return;
    }

    if (kind == "MODBASE") {
        g_ui.modResult = payload;
        return;
    }

    if (kind == "PS") {
        g_ui.procs.clear();
        std::istringstream iss(payload);
        std::string line;
        std::getline(iss, line);
        while (std::getline(iss, line)) {
            auto c = splitTab(line);
            if (c.size() >= 3) {
                ProcRow pr;
                pr.pid = std::atoi(c[0].c_str());
                pr.uid = std::atoi(c[1].c_str());
                pr.name = c[2];
                g_ui.procs.push_back(std::move(pr));
            }
        }
        return;
    }

    if (kind == "TABLES") {
        g_ui.tableFiles.clear();
        std::istringstream iss(payload);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty()) g_ui.tableFiles.push_back(line);
        }
        return;
    }

    if (kind == "SCRIPT_LOG") {
        g_ui.scriptLogs.clear();
        std::istringstream iss(payload);
        std::string line;
        while (std::getline(iss, line)) g_ui.scriptLogs.push_back(line);
        return;
    }

    if (kind == "CT_IMPORT") {
        sendHelperCmd("SAVED_LIST", "SAVE_LIST");
    }
}

static void applyTheme() {
    ImGui::StyleColorsLight();
    ImGuiStyle &st = ImGui::GetStyle();
    float s = g_density / 2.5f;
    st.WindowRounding = 7.0f * s;
    st.FrameRounding = 5.0f * s;
    st.GrabRounding = 5.0f * s;
    st.WindowBorderSize = 1.5f;
    st.FrameBorderSize = 1.0f;
    st.WindowPadding = ImVec2(9.0f * s, 8.0f * s);
    st.FramePadding = ImVec2(8.0f * s, 9.5f * s);
    st.ItemSpacing = ImVec2(7.0f * s, 7.0f * s);
    st.GrabMinSize = 20.0f * s;
    st.ScrollbarSize = 18.0f * s;

    ImVec4 *c = st.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.96f, 0.97f, 0.99f, 0.88f);
    c[ImGuiCol_Border]           = ImVec4(0.60f, 0.67f, 0.78f, 0.92f);
    c[ImGuiCol_Text]             = ImVec4(0.10f, 0.12f, 0.16f, 1.00f);
    c[ImGuiCol_TextDisabled]     = ImVec4(0.42f, 0.46f, 0.54f, 1.00f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.86f, 0.89f, 0.94f, 0.92f);
    c[ImGuiCol_Button]           = ImVec4(0.85f, 0.89f, 0.95f, 0.95f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.75f, 0.83f, 0.95f, 1.00f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.55f, 0.72f, 0.94f, 1.00f);
    c[ImGuiCol_CheckMark]        = ImVec4(0.10f, 0.45f, 0.85f, 1.00f);
    c[ImGuiCol_SliderGrab]       = ImVec4(0.16f, 0.52f, 0.90f, 1.00f);
    c[ImGuiCol_Separator]        = ImVec4(0.72f, 0.76f, 0.84f, 0.85f);
}

static void loadFonts() {
    ImGuiIO &io = ImGui::GetIO();
    float fontPx = std::max(24.0f, std::min(38.0f, 12.2f * g_density));
    const char *candidates[] = {
        "/system/fonts/SysSans-Hant-Regular.ttf",
        "/system/fonts/NotoSansCJK-Regular.ttc",
        "/system/fonts/Roboto-Regular.ttf",
    };
    bool loaded = false;
    for (const char *path : candidates) {
        FILE *f = std::fopen(path, "rb");
        if (f) {
            std::fclose(f);
            ImFontConfig cfg;
            cfg.OversampleH = 1;
            cfg.OversampleV = 1;
            if (io.Fonts->AddFontFromFileTTF(path, fontPx, &cfg, nullptr)) {
                loaded = true;
                break;
            }
        }
    }
    if (!loaded) io.Fonts->AddFontDefault();
}

static void destroyEgl() {
    if (g_imguiCtx) {
        ImGui::SetCurrentContext(g_imguiCtx);
        ImGui_ImplOpenGL3_Shutdown();
        ImGui::DestroyContext(g_imguiCtx);
        g_imguiCtx = nullptr;
    }
    if (g_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_dpy, g_ctx);
        if (g_surf != EGL_NO_SURFACE) eglDestroySurface(g_dpy, g_surf);
        eglTerminate(g_dpy);
    }
    g_dpy = EGL_NO_DISPLAY;
    g_ctx = EGL_NO_CONTEXT;
    g_surf = EGL_NO_SURFACE;
    g_eglCfg = nullptr;
    if (g_win) {
        ANativeWindow_release(g_win);
        g_win = nullptr;
    }
    g_loggedFirstFrame = false;
}

static void syncEglSurfaceSize(EGLint &outW, EGLint &outH) {
    outW = g_width;
    outH = g_height;
    if (g_dpy == EGL_NO_DISPLAY || g_surf == EGL_NO_SURFACE) return;
    EGLint surfW = 0, surfH = 0;
    eglQuerySurface(g_dpy, g_surf, EGL_WIDTH, &surfW);
    eglQuerySurface(g_dpy, g_surf, EGL_HEIGHT, &surfH);
    if (g_width > 0 && g_height > 0 && g_win != nullptr && g_eglCfg != nullptr &&
        (surfW != g_width || surfH != g_height)) {
        ANativeWindow_setBuffersGeometry(g_win, g_width, g_height, WINDOW_FORMAT_RGBA_8888);
        eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(g_dpy, g_surf);
        g_surf = eglCreateWindowSurface(g_dpy, g_eglCfg, g_win, nullptr);
        if (g_surf == EGL_NO_SURFACE || !eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) {
            g_surf = EGL_NO_SURFACE;
            return;
        }
        eglQuerySurface(g_dpy, g_surf, EGL_WIDTH, &surfW);
        eglQuerySurface(g_dpy, g_surf, EGL_HEIGHT, &surfH);
    }
    if (surfW > 0 && surfH > 0) {
        outW = surfW;
        outH = surfH;
    }
}

static void renderCollapsedMiniBar() {
    ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);

    float s = g_density / 2.5f;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * s, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.95f, 0.96f, 0.99f, 0.92f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.45f, 0.60f, 0.82f, 0.95f));

    ImGui::Begin("##minibar", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
    ImGui::SetWindowFontScale(0.84f);

    float w = io.DisplaySize.x;
    float h = io.DisplaySize.y;
    const ImGuiStyle &style = ImGui::GetStyle();

    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(w, h), IM_COL32(220, 232, 248, 225), 6.0f * s);

    float cy = std::max(0.0f, (h - ImGui::GetTextLineHeight()) * 0.5f);
    ImGui::SetCursorPos(ImVec2(style.WindowPadding.x, cy));
    ImGui::TextColored(ImVec4(0.08f, 0.36f, 0.76f, 1.0f), "> KMem Toolkit");

    ImGui::SetWindowFontScale(1.0f);
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
}

static void renderExpandedPanel() {
    ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);

    ImGui::Begin("##kmem_panel", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const ImGuiStyle &style = ImGui::GetStyle();
    float barH = 24.0f * g_density;
    ImGui::GetWindowDrawList()->AddRectFilled(
            ImVec2(0, 0), ImVec2(io.DisplaySize.x, barH),
            IM_COL32(218, 229, 245, 228));
    ImGui::SetWindowFontScale(0.84f);
    float ty = std::max(0.0f, (barH - ImGui::GetTextLineHeight()) * 0.5f);
    ImGui::SetCursorPos(ImVec2(style.WindowPadding.x, ty));
    ImGui::TextColored(ImVec4(0.08f, 0.38f, 0.76f, 1.0f), "v KMem Toolkit");
    ImGui::SetWindowFontScale(1.0f);
    ImGui::SetCursorPosY(barH + 4.0f);
    ImGui::Separator();

    if (!g_ui.rootOk) {
        ImGui::TextColored(ImVec4(0.78f, 0.16f, 0.16f, 1.0f),
                           "需要 Root：請在 SukiSU 管理器授權\n包名 com.kmem.toolkit");
        if (ImGui::Button("重試檢測 Root##root_retry", ImVec2(-1, 0))) sendAction("retry_root");
        ImGui::End();
        return;
    }

    // 4 main tabs: 搜尋 | 保存 | 執行 | 檢視
    static const char *tabNames[] = {"搜尋", "保存", "執行", "檢視"};
    float tabW = (ImGui::GetContentRegionAvail().x - 3.0f * style.ItemSpacing.x) * 0.25f;
    for (int i = 0; i < 4; ++i) {
        if (i > 0) ImGui::SameLine();
        bool active = (g_ui.activeTab == i);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.48f, 0.84f, 0.96f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        char id[32];
        std::snprintf(id, sizeof(id), "%s##tab_%d", tabNames[i], i);
        if (ImGui::Button(id, ImVec2(tabW, 0))) {
            g_ui.activeTab = i;
            if (i == 1) sendHelperCmd("SAVED_LIST", "SAVE_LIST");
            else if (i == 2) sendAction("list_tables");
            else if (i == 3) sendHelperCmd("PS", "PS");
        }
        if (active) ImGui::PopStyleColor(2);
    }
    ImGui::Separator();

    // Main tab content area reserving bottom status bar + separator height accurately
    float footerH = ImGui::GetTextLineHeight() + style.ItemSpacing.y * 3.0f + 4.0f;
    float bodyH = std::max(80.0f, ImGui::GetContentRegionAvail().y - footerH);
    ImGui::BeginChild("##tab_body", ImVec2(0, bodyH), false);
    if (g_ui.activeTab == 0) renderSearchTab();
    else if (g_ui.activeTab == 1) renderSavedTab();
    else if (g_ui.activeTab == 2) renderExecTab();
    else renderInspectTab();
    ImGui::EndChild();

    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.08f, 0.46f, 0.22f, 1.0f), "%s", g_ui.msg.c_str());
    ImGui::End();

    // Resize corner grip
    ImDrawList *fg = ImGui::GetForegroundDrawList();
    float gsz = 22.0f * (g_density / 2.5f);
    ImVec2 br(io.DisplaySize.x - 2.0f, io.DisplaySize.y - 2.0f);
    fg->AddTriangleFilled(ImVec2(br.x - gsz, br.y), br, ImVec2(br.x, br.y - gsz),
                          IM_COL32(150, 170, 200, 140));
    ImU32 gripCol = IM_COL32(45, 100, 175, 220);
    float d0 = 4.0f * (g_density / 2.5f);
    for (int i = 0; i < 3; ++i) {
        float off = d0 + i * 5.5f * (g_density / 2.5f);
        fg->AddLine(ImVec2(br.x - off, br.y), ImVec2(br.x, br.y - off), gripCol, 2.2f);
    }
}

extern "C" jint JNI_OnLoad(JavaVM *vm, void *) {
    g_jvm = vm;
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void JNICALL
Java_com_kmem_toolkit_OverlayService_nativeInit(JNIEnv *env, jobject thiz,
                                                jobject surface, jint width,
                                                jint height, jfloat density) {
    destroyEgl();

    if (g_serviceObj) env->DeleteGlobalRef(g_serviceObj);
    g_serviceObj = env->NewGlobalRef(thiz);
    jclass cls = env->GetObjectClass(thiz);
    g_onActionMid = env->GetMethodID(cls, "onNativeAction", "(Ljava/lang/String;Ljava/lang/String;)V");
    g_onInputMid = env->GetMethodID(cls, "onNativeRequestInput",
                                    "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Z)V");

    g_width = width;
    g_height = height;
    g_density = density > 0.5f ? density : 3.0f;
    g_win = ANativeWindow_fromSurface(env, surface);
    if (!g_win) return;

    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_dpy == EGL_NO_DISPLAY || !eglInitialize(g_dpy, nullptr, nullptr)) return;

    const EGLint cfgAttribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg;
    EGLint numCfg = 0;
    if (!eglChooseConfig(g_dpy, cfgAttribs, &cfg, 1, &numCfg) || numCfg == 0) return;

    const EGLint ctxAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    g_eglCfg = cfg;
    g_ctx = eglCreateContext(g_dpy, cfg, EGL_NO_CONTEXT, ctxAttribs);
    g_surf = eglCreateWindowSurface(g_dpy, cfg, g_win, nullptr);
    if (g_ctx == EGL_NO_CONTEXT || g_surf == EGL_NO_SURFACE ||
        !eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) {
        return;
    }

    IMGUI_CHECKVERSION();
    g_imguiCtx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_imguiCtx);
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2((float)g_width, (float)g_height);
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);

    applyTheme();
    loadFonts();
    ImGui_ImplOpenGL3_Init("#version 300 es");
}

extern "C" JNIEXPORT void JNICALL
Java_com_kmem_toolkit_OverlayService_nativeResize(JNIEnv *, jobject, jint width, jint height) {
    g_width = width;
    g_height = height;
    if (g_imguiCtx) {
        ImGui::SetCurrentContext(g_imguiCtx);
        ImGui::GetIO().DisplaySize = ImVec2((float)width, (float)height);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_kmem_toolkit_OverlayService_nativeSetCollapsed(JNIEnv *, jobject, jboolean collapsed) {
    g_ui.collapsed = (collapsed == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL
Java_com_kmem_toolkit_OverlayService_nativeTouch(JNIEnv *, jobject, jint action, jfloat x, jfloat y) {
    if (!g_imguiCtx) return;
    ImGui::SetCurrentContext(g_imguiCtx);
    ImGuiIO &io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    if (action == 0) {
        io.AddMousePosEvent(x, y);
        io.AddMouseButtonEvent(0, true);
    } else if (action == 2) {
        io.AddMousePosEvent(x, y);
    } else {
        io.AddMouseButtonEvent(0, false);
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_kmem_toolkit_OverlayService_nativeUpdateSpeedState(
        JNIEnv *env, jobject,
        jboolean rootOk, jboolean helperOk, jboolean lkmLoaded, jboolean enabled, jboolean softOff,
        jint uid, jint pid, jint scaleMilli, jint lastActiveScale, jint boostScaleMilli,
        jboolean boostActive, jboolean boostWinOpen,
        jboolean rt, jboolean sleep, jboolean vct, jboolean paused, jlong totalJumpMs,
        jlong rVdso, jlong rCntvct, jlong rGt, jlong rSleep,
        jstring jPkg, jstring jMsg) {
    g_ui.rootOk = rootOk == JNI_TRUE;
    g_ui.helperOk = helperOk == JNI_TRUE;
    g_ui.lkmLoaded = lkmLoaded == JNI_TRUE;
    g_ui.enabled = enabled == JNI_TRUE;
    g_ui.softOff = softOff == JNI_TRUE;
    g_ui.uid = uid;
    g_ui.pid = pid;
    g_ui.scaleMilli = scaleMilli;
    g_ui.lastActiveScale = lastActiveScale;
    g_ui.boostScaleMilli = boostScaleMilli;
    g_ui.boostActive = boostActive == JNI_TRUE;
    g_ui.boostWinOpen = boostWinOpen == JNI_TRUE;
    g_ui.rt = rt == JNI_TRUE;
    g_ui.sleep = sleep == JNI_TRUE;
    g_ui.vct = vct == JNI_TRUE;
    g_ui.paused = paused == JNI_TRUE;
    g_ui.totalJumpMs = totalJumpMs;
    g_ui.rVdso = rVdso;
    g_ui.rCntvct = rCntvct;
    g_ui.rGt = rGt;
    g_ui.rSleep = rSleep;
    if (!g_ui.sliderDragging && scaleMilli > 0) g_ui.sliderSpeed = scaleMilli / 1000.0f;

    if (jPkg) {
        const char *s = env->GetStringUTFChars(jPkg, nullptr);
        g_ui.pkg = s ? s : "";
        if (s) env->ReleaseStringUTFChars(jPkg, s);
    }
    if (jMsg) {
        const char *s = env->GetStringUTFChars(jMsg, nullptr);
        g_ui.msg = s ? s : "";
        if (s) env->ReleaseStringUTFChars(jMsg, s);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_kmem_toolkit_OverlayService_nativePushData(JNIEnv *env, jobject, jstring jKind, jstring jPayload) {
    std::string kind, payload;
    if (jKind) {
        const char *s = env->GetStringUTFChars(jKind, nullptr);
        if (s) { kind = s; env->ReleaseStringUTFChars(jKind, s); }
    }
    if (jPayload) {
        const char *s = env->GetStringUTFChars(jPayload, nullptr);
        if (s) { payload = s; env->ReleaseStringUTFChars(jPayload, s); }
    }
    handleIncomingData(kind, payload);
}

extern "C" JNIEXPORT void JNICALL
Java_com_kmem_toolkit_OverlayService_nativeRender(JNIEnv *, jobject) {
    if (g_dpy == EGL_NO_DISPLAY || g_surf == EGL_NO_SURFACE || !g_imguiCtx) return;
    eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx);
    EGLint rw = g_width, rh = g_height;
    syncEglSurfaceSize(rw, rh);
    if (g_surf == EGL_NO_SURFACE || rw <= 0 || rh <= 0) return;

    ImGui::SetCurrentContext(g_imguiCtx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)rw, (float)rh);
    io.DeltaTime = 1.0f / 60.0f;

    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();

    if (g_ui.collapsed) renderCollapsedMiniBar();
    else renderExpandedPanel();

    ImGui::Render();
    glViewport(0, 0, rw, rh);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    if (!g_loggedFirstFrame && rw > 4 && rh > 4) {
        unsigned char px[4] = {0, 0, 0, 0};
        glReadPixels(rw / 2, rh / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        LOGI("FirstFrame %dx%d centerRGBA=(%u,%u,%u,%u) glErr=0x%x",
             rw, rh, px[0], px[1], px[2], px[3], glGetError());
        g_loggedFirstFrame = true;
    }
    eglSwapBuffers(g_dpy, g_surf);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_kmem_toolkit_OverlayService_nativeGetLiveRefreshMode(JNIEnv *, jobject) {
    if (g_ui.collapsed || g_ui.pid <= 0) return 0;
    if (g_ui.activeTab == 0 && !g_ui.fuzzyPending && !g_ui.encPending && !g_ui.results.empty()) {
        return 1;
    }
    if (g_ui.activeTab == 1 && !g_ui.saved.empty()) {
        return 2;
    }
    return 0;
}

extern "C" JNIEXPORT void JNICALL
Java_com_kmem_toolkit_OverlayService_nativeDestroy(JNIEnv *env, jobject) {
    destroyEgl();
    if (g_serviceObj) {
        env->DeleteGlobalRef(g_serviceObj);
        g_serviceObj = nullptr;
    }
    g_onActionMid = nullptr;
    g_onInputMid = nullptr;
}
