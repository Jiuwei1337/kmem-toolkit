# KMem Toolkit

Android ARM64 (GKI 5.10+) 混合分層內核記憶體偵錯、變速與 Cheat Engine 7.6 協議整合工具箱。

> **免責聲明**：本專案僅供 Android 系統研究、安全測試、應用程式除錯與逆向工程學習使用。請勿將本工具用於任何違反法令、服務條款或侵害他人權益之用途。

## 核心架構

採用「不常駐、按需載入／卸載」的混合分層設計：

- **內核薄驅動 (`driver/kmem_drv.c` -> `/dev/kmem_drv`)**
  - 跨進程記憶體讀寫（`access_process_vm` + `FOLL_FORCE`），支援 `rw-p` 與 `r-xp`/`r--p` 唯讀頁與程式碼段直接修改。
  - 支援 ARM64 TBI 頂部標籤自動清除與單次最高 1024 筆 `KMEM_IOC_BATCH_RW` 批次讀寫。
  - 無 `ptrace` ARM64 硬體觀察點與執行斷點（`perf_event_create_kernel_counter` + 512 筆無鎖環形緩衝 + `irq_work` 喚醒 + 單步安全恢復），不觸發 `TracerPid` 且不暫停目標進程。
  - 適配 GKI 5.10 嚴格 `CONFIG_CFI_CLANG=y` 環境。
- **用戶態高速掃描引擎 (`common/`, `engine/`, `cli/`)**
  - `/proc/<pid>/pagemap` 有效頁過濾，跳過未提交零頁。
  - 2~6 核並行分段掃描、類型模板特化與 ARM64 NEON (`vceqq_u8/u16/u32/u64`) 向量加速。
  - 涵蓋 `A` / `Ca` / `Cd` / `Cb` / `Jh` / `Xa` / `Xs` / `O` 記憶體分區。
  - **加密值搜尋**：支援單步 `valX<off>` 與兩步推導 (`ENC_INIT` / `ENC_REFINE`)，同步保留明文與加密命中（常數 XOR、Unity `ObscuredInt`/`ObscuredFloat` 相鄰或輪換金鑰 XOR、線性變換 `a*v+b`），保存／修改／凍結自動重加密。
  - **指標與基址掃描**：支援 ±4KB 記憶體雷達、32/64 位元子指標檢視、1~2 級靜態基址掃描與跨重啟複篩 (`PTR_SCAN` / `PTR_RESCAN`)。
  - **統一撤回引擎 (`UNDO`)**：最多 12 步歷史，涵蓋寫入還原、候選列表還原與模糊位圖還原。
- **原生 Cheat Engine 7.5/7.6 協議伺服器 (`ceserver/`)**
  - 透過 `kmem_helper --ceserver` 提供二進位 TCP 協議服務，支援 zlib 壓縮讀取、`VQE_PAGEDONLY` 空頁過濾、模組／執行緒枚舉、`CMD_AOBSCAN`、`CMD_SPEEDHACK_SETSPEED` 與完整硬體觀察點除錯迴圈。
- **按 UID 變速內核模組 (`speed/uid_speed.c`)**
  - 按 UID 時間虛擬化 LKM，支援 `0.001x ~ 10000.0x` (`1 ~ 10000000 milli`) 與負時間跳轉。
- **Android 懸浮窗前端 (`overlay-src/`)**
  - `com.kmem.toolkit`（ImGui + OpenGL ES 3 + Java OverlayService），啟動自動載入驅動、退出自動安全 `rmmod` 卸載，支援即時數值刷新、加密搜尋開關、基址掃描、變速與撤回操作。
- **PC 一鍵連線啟動器 (`pc/`)**
  - `Start-KMemCE.bat` / `Start-KMemCE.ps1`：自動偵測 ADB 裝置、推送並按需載入驅動、建立 `adb forward tcp:52736`，按 `Ctrl+C` 後自動停止服務並 `rmmod` 卸載清理。

## 目錄結構

```text
kmem-toolkit/
├── driver/        # ARM64 GKI 5.10 內核讀寫與硬體觀察點驅動 (kmem_drv)
├── speed/         # 按 UID 時間虛擬化變速 LKM (uid_speed)
├── common/        # 記憶體後端抽象、pagemap 切片、批次讀寫與加密規格
├── engine/        # 多執行緒 + NEON 掃描器、模糊搜尋、鎖定器與基址掃描
├── ceserver/      # Cheat Engine 7.5/7.6 二進位 TCP 協議伺服器
├── script/        # .ct 地址表匯入/匯出與 .kmem 批次巨集解析
├── cli/           # kmem_helper 互動式 CLI / --pipe / --ceserver 與測試目標
├── overlay-src/   # Android ImGui 懸浮窗 App 原始碼與建置腳本
└── pc/            # Windows PC 端一鍵 ADB + CE 連線啟動腳本
```

## 建置方式

### 1. 內核模組 (`driver/` & `speed/`)
需要對應目標裝置的 Android GKI 內核標頭／建置樹（可透過 `KDIR` 指定）：
```bash
make -C driver KDIR=/path/to/android-kernel-dir
make -C speed  KDIR=/path/to/android-kernel-dir
```

### 2. 用戶態引擎 (`cli/`)
需要 Android NDK (`aarch64-linux-android34-clang++`)：
```bash
make -C cli
```

### 3. Android 懸浮窗 APK (`overlay-src/`)
需要 Android NDK、Android SDK Build-Tools 34、JDK 8+ 與 Dear ImGui 原始碼，可依環境調整 `overlay-src/build_apk.sh` 內的工具鏈路徑後執行：
```bash
bash overlay-src/build_apk.sh
```

> 預編譯版本（`KMemToolkit.apk`、`kmem_helper`、`kmem_drv.ko`、`uid_speed.ko`）請於 [GitHub Releases](../../releases) 下載。注意 `.ko` 模組與目標裝置內核版本（`vermagic`）相依，不同內核請自行重新編譯。

## PC 端 Cheat Engine 7.6 連線方式

1. 手機開啟 Root ADB（例如 SukiSU / Magisk Root ADB）並連接 USB 或無線 ADB。
2. 在 Windows 執行 `pc\Start-KMemCE.bat`（可附加 `-LaunchCE` 自動啟動 Cheat Engine，或以 `-AdbPath` / `-CePath` 指定路徑）。
3. 在 Cheat Engine 點擊「選擇進程」→「Network」→ Host 填 `127.0.0.1`、Port 填 `52736` → Connect。
4. 使用完畢於終端機按 `Ctrl+C`，腳本將自動停服、重置變速、卸載 `kmem_drv` 並清除埠轉發。

## 授權條款

本專案採用 [GNU General Public License v2.0 (GPL-2.0)](LICENSE) 授權。
