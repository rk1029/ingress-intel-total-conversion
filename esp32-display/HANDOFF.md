# 交接：IITC → Waveshare ESP32-S3-Touch-LCD-7

日期：2026-12-22
狀態：**韌體已編譯成功，plugin 已寫完；兩邊都還沒在實機或瀏覽器上測過。**

使用方式和傳輸協定在 [README.md](README.md)，這份只記錄接手需要知道的事。

## 1. 目標與架構決定

原本的要求是「把 IITC porting 到 ESP32-S3-Touch-LCD-7（ESP32-S3N16R8）」。
IITC 是在 `intel.ingress.com` 頁面裡執行的 JS userscript，需要 Google 登入、cookie/CSRF、Leaflet 和完整的瀏覽器，ESP32 無法直接執行。
使用者在下列三個方案中選了 **A**：

| 方案 | 說明 | 結果 |
|---|---|---|
| **A. PC／手機轉送** | IITC plugin 把畫面資料用 JSON 推到板子，板子只負責顯示 | ✅ 採用 |
| B. ESP32 直接連 Intel | 板子帶 sessionid/csrftoken 呼叫 getEntities | ❌ 違反 Niantic ToS、帳號風險高、cookie 會過期 |
| C. 純畫面鏡像 | 板子只顯示 PC 端擷取的 JPEG | ❌ 不算真正的 port |

框架選 **ESP-IDF + LVGL 9**，與 Waveshare 官方範例 [waveshareteam/ESP32-S3-Touch-LCD-7](https://github.com/waveshareteam/ESP32-S3-Touch-LCD-7)（`ESP-IDF/09_lvgl_v9_demo`）相同。

```
IITC（瀏覽器／IITC Mobile）
  └ plugins/esp32-display.js ──HTTPS POST /api/map, /api/portal──▶ ESP32：esp_https_server → cJSON → LVGL
```

## 2. 檔案

| 檔案 | 內容 |
|---|---|
| `plugins/esp32-display.js` | IITC plugin：設定對話框（裝置位址存 localStorage）；`mapDataRefreshEnd` 後 1 秒送地圖，`portalDetailsUpdated` 時送 Portal 詳細資料 |
| `esp32-display/main/board.c/.h` | 來自 Waveshare 官方範例：I2C、CH422G、ST7262 RGB 時序、GT911、esp_lvgl_port（direct mode + bounce buffer，LVGL 和 LCD 中斷都在 Core 1） |
| `main/main.c` | 開機順序：NVS → board → 字型 → UI → Wi-Fi（拿 LVGL 鎖，避免寫 Flash 時讀字型）→ 背光 → server |
| `main/wifi.c` | STA 連線，帳密存 NVS（沒有時用 Kconfig 的預設值）；掃描、連到指定網路（連上才存）、忘記網路（NVS 留空的 SSID，不再退回 Kconfig 預設值）、連不上時每 15 秒重試；mDNS `iitc-display.local` |
| `main/ui_wifi.c/.h` | Wi-Fi 畫面（`lv_layer_top` 上的全螢幕物件，關掉就刪掉）：網路清單、螢幕鍵盤輸入密碼、隱藏網路手動輸入名稱、忘記網路、連線結果。沒有網路或連不上時由 `ui.c` 的狀態計時器自動打開，點狀態列左邊也能打開 |
| `main/server.c` | HTTPS 443 + HTTP 80，CORS 和 `Access-Control-Allow-Private-Network`；body 讀進 PSRAM（上限 1 MB），原文或解析配置失敗時先 `ui_free_tile_memory()` 釋放圖磚像素再重試一次；在 Core 0 執行 |
| `main/model.c/.h` | 地圖用自己寫的串流解析器直接讀進 model（cJSON 的樹太大，見下面）；Portal 詳細資料用 cJSON（hook 到 PSRAM）。座標在解析時就投影成「相對 IITC 中心的像素」，用 float 存 |
| `main/geo.c/.h` | Web Mercator；Cohen–Sutherland 裁線、Sutherland–Hodgman 裁三角形（避免 LVGL 整數座標溢位） |
| `main/ui.c/.h` | 狀態列、地圖（`LV_EVENT_DRAW_MAIN` 自己畫）、縮放按鈕、Portal 資訊面板；拖曳快取、Field／Link 光柵化、效能測試 |
| `main/tiles.c/.h` | 底圖圖磚下載（兩個任務、各一條保留的連線）、解碼、LRU 快取（16 張，PSRAM）；主要來源失敗時改用備用來源 |
| `main/perf.c/.h` | 每秒一筆的效能紀錄（CPU、任務、重畫、觸控讀取、記憶體），保留 120 秒，給 `GET /api/perf` |
| `main/lv_mem_psram.c` | LVGL 的記憶體配置（`LV_USE_CUSTOM_MALLOC`）：優先 PSRAM |
| `main/font.c/.h` | 從 `font` 分割區 mmap .ttf，用 LVGL Tiny TTF 載入；沒有字型時退回 Montserrat |
| `main/CMakeLists.txt` | 第一次建置時用 openssl 產生自簽憑證到 `main/certs/`（已 gitignore） |
| `partitions.csv` | nvs、phy、factory 3 MB、font 0x310000 起 12.9 MB |
| `sdkconfig.defaults` | CPU、Flash、PSRAM（Octal 80 MHz、XIP）、cache、FreeRTOS 1000 Hz 和 LVGL 基本設定同 Waveshare 官方範例 `09_lvgl_v9_demo`；Flash 改 16 MB，另外加上 Wi-Fi／mbedTLS 緩衝放 PSRAM、HTTPS server、LVGL 配置放 PSRAM、Tiny TTF、PNG／JPEG 解碼、效能取樣 |

## 3. 驗證過的

- `idf.py build`（ESP-IDF **v5.4.2**，`C:\Espressif\esp-idf-v5.4.2`）成功，app 大小 0x13af20（約 1.26 MB），分割區剩 59%。
- `main/` 沒有編譯錯誤。
- LVGL 9.2 API 已對照 managed_components 的標頭檔：9.2 **沒有** `lv_label_set_recolor`，所以狀態列改用多個各自上色的 label；`lv_draw_triangle_dsc_t` 的欄位是 `bg_color`、`bg_opa`、`p[3]`。

## 4. 還沒驗證的（接手先做）

1. **燒到實機**：螢幕、觸控、Wi-Fi、HTTPS 握手。`idf.py menuconfig` 填 Wi-Fi 後執行 `idf.py flash monitor`。
2. **plugin lint**：這台電腦沒有 Node.js，`npx eslint plugins/esp32-display.js` 沒跑過。只依 `.prettierrc`（printWidth 160）手動對齊過格式。
3. **plugin 實際送資料**：確認 Chrome 接受自簽憑證之後 `fetch` 能成功；也要確認 Chrome「Local Network Access」權限提示的行為。IITC Mobile 的 `IITC_WebViewClient.onReceivedSslError` 會跳出對話框，理論上按 continue 就能用。
4. **效能**：大量 Link／Field（數千個）時，拖曳的幀率和 JSON 解析時間。server log 有 `map parsed in N ms`。
5. **記憶體**：開機 log 會印出內部 RAM 和 PSRAM 剩餘量；HTTPS 握手時注意內部 RAM。`GET /api/status` 也看得到。
6. **Tiny TTF**：用 OFL 授權的 TrueType 中文字型測試，例如有 glyf 外框的字型。CFF 的 .otf 不支援，`font.c` 會檢查並拒絕。

## 5. 已知問題與風險

- **自簽憑證的使用體驗**：每個瀏覽器都要先打開一次 `https://<IP>/` 接受憑證。另一個做法是讓板子用使用者自己的 CA 簽發的憑證。
- **Chrome 的區網存取限制**仍在演進：目前送 `text/plain` 避開預檢，server 也回應 OPTIONS 和 `Access-Control-Allow-Private-Network`。
- 不處理跨換日線的 Link／Field。
- Wi-Fi 掃描結果在系統事件任務裡整理，那個任務的 stack 只有約 2.3 KB，大一點的暫存要放靜態區（實測放 stack 會當機重開）。
- `httpd` 預設最多 8 個 URI handler，超過的會默默註冊失敗（已改成 12）。
- 在板子上點 Portal 不會回傳給 IITC，資料只有 IITC → 板子單向。
- CartoDB 每次回應都回 `Connection: close`，每張圖磚都要重新做 TLS 握手，一張約 0.6 秒；Esri 會保留連線，一張約 0.15 秒。
  開 `CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS` 加速會和 `MBEDTLS_DYNAMIC_BUFFER` 衝突，關連線時弄壞 heap（實測），所以沒開。
- IITC 內建的 CARTO 金鑰會用完每月額度（2026-12 實測回 429），這時板子自動改用 Esri 深灰底圖。

## 6. 可能的下一步

- 板子 → IITC 雙向：plugin 輪詢 `GET /api/events`，在板子上點 Portal 時，IITC 跟著選取。
- 圖磚下載：已經是兩條連線同時下載。試過預抓畫面外圍一圈（存壓縮原檔、拖過去只要解碼），實測沒有變快
  （瓶頸在送地圖＋重畫，或 Esri 產生新圖磚），反而多佔約 380 KB PSRAM、內部 RAM 最低掉到 20 KB，所以拿掉了。
  第三條連線每條約多用 6–10 KB 內部 RAM，目前最低只剩約 30 KB，不建議。

## 6.5 後續已完成（2026-12-22，在 macOS + ESP-IDF v5.3 上）

- 燒到實機：螢幕、觸控、Wi-Fi、HTTPS 都正常；plugin 從 IITC 實際送資料成功。
- `GET /api/screenshot`：回傳畫面的 BMP，不用看實機也能確認畫面。
- 底圖：`main/tiles.c` 下載、解碼（LVGL 內附的 lodepng、TJpgDec）、快取圖磚；縮放改成 2 的次方，圖磚 1:1 顯示。
  注意 LVGL 改過的 lodepng 輸出的是 `lv_draw_buf_t`，不是一般的像素陣列。
- 中文 Portal 名稱：Noto Sans TC 轉成 Medium 靜態字型燒到 `font` 分割區（步驟見 README）；縮放 16 以上時地圖上顯示名稱。
- 拖曳效能（細節見 README「繪圖與效能」）。量測時學到的：
  - LVGL 9.2 軟體繪圖畫大三角形、長斜線，以及有裁切的大張圖時，會處理整個外框或整張圖，不管裁切範圍多小。
    所以 Field／Link、不縮放的圖磚、快取貼上畫面都改成自己寫緩衝區；寫之前要先 `layer_flush()`，把已經排好的 LVGL 工作做完，順序才對。
  - 拖曳快取一開始不更新，窄條會隨拖曳距離越變越寬，越拖越慢；改成每次移動都把窄條畫進快取（環形，不搬資料）。
  - `memmove` 遇到重疊的區域時，在 PSRAM 上非常慢。
  - 圖磚下載任務不能拿 LVGL 的鎖（重畫要好幾秒時會逾時，之後就不再要求新圖磚），改成設旗標、由 UI 的計時器處理。
  - 地圖不能用 cJSON 解析：每個數字一個節點，200 KB 的地圖要 1.3 MB 以上，收到新地圖時舊地圖和圖磚快取還在，
    實測配置失敗後回「invalid JSON」，IITC 移到 Link／Field 多的地方時板子就不更新。
  - plugin 要相容沒有 `IITC.hooks` 的 IITC 正式版（退回 `window.addHook`），不然只能手動送。
  - z17 以上 Esri 沒有圖磚，要把 z16 的圖磚放大：LVGL 的縮放很慢（一幀 3 秒），所以整數倍放大也自己貼（`blit_tile_scaled`）。
  - 左右拖曳時補畫的是 4×440 的直條，三角形一列一列畫要算 440 列；所以直條改成 x、y 對調一欄一欄畫（`field_layer_build` 的 `tr`），一條從 170 ms 降到 15 ms。
  - 用 `GET /api/perf` 看真實拖曳時的數字，比 `GET /api/bench` 的模擬可靠（模擬每幀只拖 4 像素）。

## 7. 建置環境備註

- 這台機器（D: 槽、Windows）完整建置 **大約 90 分鐘**，其中大部分是 LVGL 和 mbedTLS。之後只改 `main/` 的話很快。
- `idf_component.yml` 限制 `idf >=5.3,<6.0`。IDF 6 拿掉了內建的 `json` 元件，要改用 `espressif/cjson`。
- `sdkconfig`、`build/`、`managed_components/`、`main/certs/` 都沒有提交。`sdkconfig` 裡會有 Wi-Fi 密碼。

## 8. 版本

依 `CLAUDE.md` 的規則，新 plugin 從 `0.1.0` 開始，有 changelog。core 和 mobile 沒有修改，所以不需要升版。
