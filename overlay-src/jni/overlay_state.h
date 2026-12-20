#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct ResultRow {
    size_t index = 0;
    std::string addr;
    std::string type;
    std::string region;
    std::string val;
    std::string encTag;
    std::string rawVal;
    bool selected = false;
};

struct SavedRow {
    int id = 0;
    std::string addr;
    std::string type;
    std::string name;
    std::string targetVal;
    std::string liveVal;
    std::string encTag;
    bool frozen = false;
    bool checked = false;
};

struct RadarDiffRow {
    std::string offset;
    std::string addr;
    std::string i32Change;
    std::string f32Change;
};

struct SubPtrRow {
    std::string offset;
    std::string ptrAddr;
    std::string region;
    std::string i32Preview;
    std::string f32Preview;
};

struct ProcRow {
    int pid = 0;
    int uid = 0;
    std::string name;
};

struct UiState {
    // Speed & core status
    bool rootOk = false;
    bool helperOk = false;
    bool lkmLoaded = false;
    bool enabled = false;
    bool softOff = false;
    int uid = 0;
    int pid = 0;
    int scaleMilli = 1000;
    int lastActiveScale = 2000;
    int boostScaleMilli = 5000;
    bool boostActive = false;
    bool boostWinOpen = false;
    bool rt = false;
    bool sleep = true;
    bool vct = true;
    bool paused = false;
    long long totalJumpMs = 0;
    long long rVdso = 0;
    long long rCntvct = 0;
    long long rGt = 0;
    long long rSleep = 0;
    std::string pkg;
    std::string msg = "初始化中...";

    bool collapsed = false;
    int activeTab = 0; // 0:搜尋 1:保存 2:執行 3:檢視
    float sliderSpeed = 2.0f;
    bool sliderDragging = false;
    int customJumpSec = 60;
    bool uiBoostHeld = false;
    bool undoArmed = false;
    double undoArmTime = 0.0;

    // Search state
    int searchTypeIdx = 2; // 0:B 1:W 2:D 3:F 4:Q 5:E
    bool regA = true;
    bool regCa = true;
    bool regCd = true;
    bool regCb = true;
    bool regJh = false;
    bool regXa = false;
    bool regXs = false;
    bool regOther = false;
    bool encMode = false;
    bool encPending = false;
    std::string searchExpr = "100";
    std::string batchEditVal = "99999";
    size_t totalResults = 0;
    bool fuzzyPending = false;
    std::vector<ResultRow> results;

    // Saved + Radar state
    int freezeIntervalMs = 100;
    std::vector<SavedRow> saved;
    std::string radarCenterAddr;
    std::string radarStatus;
    std::vector<RadarDiffRow> radarDiffs;
    std::vector<SubPtrRow> radarPtrs;
    std::vector<std::string> ptrChains;

    // Tables / Macros
    std::vector<std::string> tableFiles;
    std::string customCtPath = "/data/1/tables/export.ct";
    std::vector<std::string> scriptLogs;

    // Inspect tab state
    std::vector<ProcRow> procs;
    std::string hexAddr = "";
    std::vector<std::string> hexLines;
    std::vector<std::string> mapLines;
    bool mapsRwOnly = true;
    std::string modQuery = "libc.so";
    std::string modResult = "";
};

extern UiState g_ui;

void sendAction(const char *action, const char *arg = "");
void sendHelperCmd(const char *kind, const std::string &cmd);
void requestInputDialog(const char *reqId, const char *title, const char *hint,
                        const std::string &initial, bool numeric);

void renderSearchTab();
void renderSavedTab();
void renderExecTab();
void renderInspectTab();
