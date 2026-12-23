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
  └ plugins/esp32-display.js ──HTTPS POST /api/map, /api/portal──▶ ESP32：esp_https_server → 解析進 PSRAM → LVGL
                             ◀──GET /api/selection（每秒輪詢）──── 板子上點的 Portal
```

## 2. 檔案

| 檔案 | 內容 |
|---|---|
| `plugins/esp32-display.js` | IITC plugin：設定對話框（裝置位址存 localStorage）；`mapDataRefreshEnd` 後 1 秒送地圖，`portalDetailsUpdated` 時送 Portal 詳細資料 |
| `esp32-display/main/board.c/.h` | 來自 Waveshare 官方範例：I2C、CH422G、ST7262 RGB 時序、GT911、esp_lvgl_port（direct mode + bounce buffer，LVGL 和 LCD 中斷都在 Core 1） |
| `main/main.c` | 開機順序：NVS → board → 字型 → UI → Wi-Fi（拿 LVGL 鎖，避免寫 Flash 時讀字型）→ 背光 → server |
| `main/wifi.c` | STA 連線，帳密存 NVS（沒有時用 Kconfig 的預設值）；掃描、連到指定網路（連上才存）、忘記網路（NVS 留空的 SSID，不再退回 Kconfig 預設值）、連不上時每 15 秒重試；mDNS `iitc-display.local` |
| `main/ui_wifi.c/.h` | Wi-Fi 畫面（`lv_layer_top` 上的全螢幕物件，關掉就刪掉）：網路清單、螢幕鍵盤輸入密碼、隱藏網路手動輸入名稱、忘記網路、連線結果。沒有網路或連不上時由 `ui.c` 的狀態計時器自動打開，點狀態列左邊也能打開 |
| `main/server.c` | HTTPS 443 + HTTP 80，CORS 和 `Access-Control-Allow-Private-Network`；地圖的 body 直接從 socket 交給 `model_parse_map_stream`（上限 1 MB，不先讀進記憶體），解析失敗時把剩下的 body 讀掉；其他小的 body 讀進 PSRAM。在 Core 0 執行 |
| `main/model.c/.h` | 地圖用自己寫的串流解析器邊收邊讀進 model（4 KB 窗口，陣列加倍成長，配置失敗時叫 `ui_free_tile_memory()` 再試一次；cJSON 的樹太大，見下面）；Portal 詳細資料用 cJSON（hook 到 PSRAM）。座標在解析時就投影成「相對 IITC 中心的像素」，用 float 存 |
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

都在實機（Waveshare ESP32-S3-Touch-LCD-7，N16R8）上用 ESP-IDF **v5.3.6**（macOS）驗證過：

- 建置、燒錄；螢幕、GT911 觸控、8 MB PSRAM、Wi-Fi、HTTPS（握手約 0.27 秒）。
- plugin 0.4.1 從 IITC 自動送資料（IITC 正式版沒有 `IITC.hooks`，退回 `window.addHook`）；Chrome 接受自簽憑證後 `fetch` 正常。
  0.4.1 多送的 `counts` 板子照常收（使用者更新後，真實地圖持續送到，最大連續區塊約 640 KB）。
- 選取雙向同步：板子上點 Portal 或關掉面板，IITC 跟著選取或取消；IITC 選取或關掉 Portal 資訊，板子也跟著；
  板子點的 Portal 在 IITC 畫面外時 IITC 移過去（plugin 0.4.0），板子保留自己的縮放。都是使用者實測。
- 底圖：Esri 深灰底圖（CARTO 額度用完時自動改用）、z17 以上放大 z16 的圖磚；兩條連線同時下載。
- 中文 Portal 名稱（Noto Sans TC Medium 燒在 `font` 分割區），縮放 16 以上地圖上顯示名稱。
- 效能：真實拖曳每幀約 50–75 ms；協定上限的地圖（3000／3000／2000，約 740 KB）收得下、畫得出來。
- 記憶體：開機後內部 RAM 約 75 KB；大地圖、HTTPS、圖磚下載、截圖同時進行時最低約 58 KB。PSRAM 剩約 1 MB 以上（看地圖大小）。
- Wi-Fi 設定畫面：用暫時的測試介面驗證過掃描清單、輸入密碼、忘記網路、隱藏網路的版面，以及密碼錯誤後自動換回原本的網路。
- plugin 通過 ESLint：`npm install` 後執行 `npx eslint plugins/esp32-display.js`，沒有錯誤也沒有警告。
- ESP-IDF v5.5.7 也編譯、燒錄、測試過（功能和速度相同），之後退回 v5.3.6；內部 RAM 的比較見第 6 節第 4 項。

## 4. 還沒驗證的

1. **Wi-Fi 畫面的手指操作**：掃描、選網路、輸入密碼、忘記網路，都還沒有人在螢幕上實際點過。
2. **連上真的隱藏網路**：手動輸入名稱的流程只確認過版面。
3. **忘記網路後重開機**：應該停在 Wi-Fi 畫面、不退回 menuconfig 的預設網路，沒有實際測過。
4. **IITC Mobile**：只在桌機瀏覽器（Tampermonkey）用過；IITC Mobile 的 SSL 錯誤對話框按 continue 後能不能送、
   選取同步的輪詢在手機上正不正常，都還沒試。
5. **縮小時的 Portal 大小和等級門檻**：只用 3000 個隨機 Portal 的測試資料截圖看過（z15／z14／z13），
   真實資料縮小後圓點會不會太小、z13 以下藏掉 L1–L4 合不合用，還沒請使用者看過。

## 5. 已知問題與風險

- **自簽憑證的使用體驗**：每個瀏覽器都要先打開一次 `https://<IP>/` 接受憑證。另一個做法是讓板子用使用者自己的 CA 簽發的憑證。
- **Chrome 的區網存取限制**仍在演進：目前送 `text/plain` 避開預檢，server 也回應 OPTIONS 和 `Access-Control-Allow-Private-Network`。
- 不處理跨換日線的 Link／Field。
- Wi-Fi 掃描結果在系統事件任務裡整理，那個任務的 stack 只有約 2.3 KB，大一點的暫存要放靜態區（實測放 stack 會當機重開）。
- `httpd` 預設最多 8 個 URI handler，超過的會默默註冊失敗（已改成 12）。
- 板子上點 Portal 靠 plugin 每秒輪詢 `GET /api/selection`，所以 IITC 最多晚約 1 秒才選取；IITC 的分頁在背景時不輪詢。
  板子點的 Portal 如果不在 IITC 目前的畫面裡（在板子上拖遠了），IITC 會平移過去（plugin 0.4.0）；
  新地圖送到後板子保留自己的檢視（`view_follow_tap`），條件是點選後 20 秒內、`selected` 是剛點的 Portal、且它在新地圖中心 2 像素內。
- 2026-12-23 測試時看到一次原因不明的重開：`resetReason` 是 1（上電），不是當機（當機會是 4），可能是 USB 線或電源；之後沒再發生。
- CartoDB 每次回應都回 `Connection: close`，每張圖磚都要重新做 TLS 握手，一張約 0.6 秒；Esri 會保留連線，一張約 0.15 秒。
  開 `CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS` 加速會和 `MBEDTLS_DYNAMIC_BUFFER` 衝突，關連線時弄壞 heap（實測），所以沒開。
- IITC 內建的 CARTO 金鑰會用完每月額度（2026-12 實測回 429），這時板子自動改用 Esri 深灰底圖。

## 6. 可能的下一步

依建議的先後排列：

1. **實機確認 Wi-Fi 畫面還沒測到的部分**：用手指操作掃描、選網路、輸入密碼；連一個真的隱藏網路；
   「忘記這個網路」後重開機，確認不會退回 menuconfig 的預設網路。這幾項只用暫時的測試介面和截圖驗證過。
2. **IITC Mobile 實測**：送地圖、接受自簽憑證，以及每秒輪詢 `GET /api/selection` 在手機上的耗電和背景行為，都只在桌機 Tampermonkey 上試過。
3. **企業版 Wi-Fi（WPA2-Enterprise）**：還不支援，要輸入帳號、密碼，可能還要 CA 憑證。
4. **升級 ESP-IDF 5.5（選做）**：server stack 移到 PSRAM、Wi-Fi 靜態 RX 緩衝區減少之後，v5.5.7 開機後內部 RAM 約 71 KB
   （v5.3.6 約 76 KB），同樣的壓力測試最低約 22 KB（以前 11 KB；v5.3.6 是 58 KB）。還差的部分：v5.5 的圖磚下載（HTTPS client）
   每次下載會多用內部 RAM（載入圖磚後空閒從 71 掉到 58 KB），開機後的最低值也比 v5.3.6 低。另外 v5.5 的 `minInternal` 在 `app_main`
   開始前就比空閒少約 32 KB，開機時的最低值不能直接拿來比。要升級的話，先查 HTTPS client 在 v5.5 把什麼放進內部 RAM。
   v5.5.7 測完已經從這台 Mac 刪掉（約 2 GB；硬碟只剩約 16 GB），要再測得重新安裝。測的時候用另一個建置資料夾和 sdkconfig
   （`idf.py -B <dir> -D SDKCONFIG=<dir>/sdkconfig`），結束後把 `dependencies.lock` 還原成 5.3.6 的版本（它會被改寫成 5.5.7）。

暫時不做（使用者決定先跳過）：

- **螢幕鍵盤輸入中文**：鍵盤只能輸入英數，所以中文名稱的隱藏網路沒辦法手動輸入；要做得加注音或拼音輸入法和對應的字型。

不建議再做的（已經實測過）：

- **預抓畫面外圍的圖磚**（存壓縮原檔、拖過去只要解碼）：實測沒有變快，瓶頸在送地圖＋重畫，或 Esri 產生新圖磚；
  反而多佔約 380 KB PSRAM，內部 RAM 最低掉到 20 KB。
- **第三條圖磚下載連線**：實測沒有比兩條快多少；每條約多用 6–10 KB 內部 RAM。
- **TLS session ticket 加速圖磚下載**：見上面「已知問題與風險」，會弄壞 heap。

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
  - 圖磚只在重畫時才會要求下載：下載失敗或拖曳時被丟掉的請求，畫面靜止後就沒人再要，那一格一直是黑的。
    現在 UI 的計時器在畫面靜止時每 3 秒把還缺的圖磚再要一次（`request_missing_tiles`）。
  - 圖磚下載任務不能拿 LVGL 的鎖（重畫要好幾秒時會逾時，之後就不再要求新圖磚），改成設旗標、由 UI 的計時器處理。
  - 地圖不能用 cJSON 解析：每個數字一個節點，200 KB 的地圖要 1.3 MB 以上，收到新地圖時舊地圖和圖磚快取還在，
    實測配置失敗後回「invalid JSON」，IITC 移到 Link／Field 多的地方時板子就不更新。
  - plugin 要相容沒有 `IITC.hooks` 的 IITC 正式版（退回 `window.addHook`），不然只能手動送。
  - z17 以上 Esri 沒有圖磚，要把 z16 的圖磚放大：LVGL 的縮放很慢（一幀 3 秒），所以整數倍放大也自己貼（`blit_tile_scaled`）。
  - 左右拖曳時補畫的是 4×440 的直條，三角形一列一列畫要算 440 列；所以直條改成 x、y 對調一欄一欄畫（`field_layer_build` 的 `tr`），一條從 170 ms 降到 15 ms。
  - 用 `GET /api/perf` 看真實拖曳時的數字，比 `GET /api/bench` 的模擬可靠（模擬每幀只拖 4 像素）。

## 6.6 後續已完成（2026-12-23）

- 板子上設定 Wi-Fi：掃描、選網路、螢幕鍵盤輸入密碼、忘記網路、手動輸入隱藏網路（`main/ui_wifi.c`）。
- z15 縮小時 Portal 圓點改成自己畫（預先算好的反鋸齒遮罩），3000 個 Portal 重畫快取從畫不完降到約 0.2 秒。
- 超大地圖：原文或解析時 PSRAM 不夠，先釋放圖磚快取的像素再重試；協定上限（約 740 KB）實測收得下。
- 收地圖改成從 socket 邊收邊解析（`model_parse_map_stream`），不再需要整份原文的連續緩衝區（上限 1 MB）；
  740 KB 的地圖解析約 1.8 秒，跟以前差不多。格式錯誤（`view` 在陣列後面、截斷、版本不對）都回 400，同一條連線的下一個請求正常。
- 圖磚改成兩條連線同時下載：換到新地點載滿 12 張，沒去過的地點 5.4 → 3.2 秒，去過的 1.5 → 1.1 秒；拖曳手感不受影響。
- 下載失敗或拖曳時被丟掉的圖磚，畫面靜止時每 3 秒重新要求，不會一直留著黑塊。
- plugin 跑 ESLint，修正唯一一處 Prettier 排版問題。
- 板子上點 Portal，IITC 跟著選取（plugin 0.3.0，輪詢 `GET /api/selection`）；IITC 選取或關掉 Portal 資訊，
  板子也跟著（plugin 0.3.1，`portalSelected` hook → `POST /api/selection`）。
- 資訊面板在詳細資料送到前，依 plugin 最近 6 秒內有沒有輪詢 `GET /api/selection`，
  顯示「Loading mods and resonators from IITC...」或提示打開 IITC 和 plugin 0.3.0 以上。
- 板子點的 Portal 在 IITC 畫面外時，IITC 平移過去（plugin 0.4.0；`GET /api/selection` 多回傳 `latE6`／`lngE6`）；
  新地圖送到後板子保留自己的縮放和位置，不跳回 IITC 的範圍（`ui.c` 的 `view_follow_tap`，只改韌體）。
- 縮小時 Portal 不再擠成一片：依縮放等級決定圓點大小（`portal_radius`），z13 以下只畫 L5 以上（`portal_visible`），
  高等級畫在上面。3000 個密集 Portal 重畫快取 z15 從約 196 ms 降到約 150 ms。
- 資訊面板打開時，底圖出處移到面板左邊（`panel_set_visible`）；截圖確認過，也順便截到 IITC 沒在輪詢時的「Open IITC…」提示。
- 減少 PSRAM 碎片：圖磚像素（16 × 128 KB）在 `tiles_init`、拖曳快取和 RES／ENL 的 field 圖層在 `ui_create` 就配好；
  Portal 名稱改放 16 KB 的字串區（`store_title`）；plugin 0.4.1 先送 `counts`，陣列一次配好（`grow_array` 的 hint）。
  `/api/status` 多了 `largestPsram`。實測連續送大地圖（207 KB 和 462／622／740 KB 輪流）：改之前 12 次後最大連續區塊
  一路掉到 228 KB（剛好是 3000 個 Portal 陣列的大小，下一次就要釋放圖磚）；改之後 24 次都沒有釋放圖磚，
  最低約 244–280 KB，送一份小地圖後會回到約 960 KB。舊地圖和新地圖同時存在時剩約 800 KB，碎片沒辦法完全消除，
  所以「釋放圖磚再試一次」保留著。
- 內部 RAM：HTTP／HTTPS server 的任務 stack 改放 PSRAM（`httpd_config_t.task_caps`，各 10 KB），Wi-Fi 靜態 RX 緩衝區 16 → 10、
  BA 視窗 16 → 8（`sdkconfig.defaults`）。v5.3.6 開機後內部 RAM 從約 36 KB 回到約 75 KB；收 740 KB 地圖仍約 1.2–1.3 秒，
  HTTPS 握手約 0.29 秒。地圖解析和 TLS 握手在 PSRAM stack 上跑，速度沒有變慢。

## 7. 建置環境備註

- 目前在 macOS 上建置，ESP-IDF **v5.3.6** 裝在 `~/esp/esp-idf-v5.3`：
  `source ~/esp/esp-idf-v5.3/export.sh && idf.py -p /dev/cu.wchusbserial5C372496931 build flash`（序列埠名稱依機器不同）。
  只改 `main/` 時，編譯加燒錄大約 1–2 分鐘；完整重建大部分時間花在 LVGL 和 mbedTLS。
  早期在 Windows（D: 槽）上完整建置要約 90 分鐘。
- `idf_component.yml` 限制 `idf >=5.3,<6.0`。IDF 6 拿掉了內建的 `json` 元件（Portal 詳細資料和 `POST /api/selection` 還在用 cJSON），要改用 `espressif/cjson`。
- `sdkconfig`、`build/`、`managed_components/`、`main/certs/` 都沒有提交。`sdkconfig` 裡會有 Wi-Fi 密碼。
- plugin：`python3 build_plugin.py --out-dir build/local/plugins local plugins/esp32-display.js`（在專案根目錄執行），
  再用 `python3 -m http.server 8000 --bind 127.0.0.1` 從 `build/local/plugins` 提供給 Tampermonkey 安裝。
  ESLint：`npm install` 後執行 `npx eslint plugins/esp32-display.js`。

## 8. 版本

- plugin 照 `CLAUDE.md` 的規則升版並寫 changelog：修正升 patch，新功能升 minor。目前是 **0.4.1**
  （0.1.0 初版 → 0.2.0 底圖 → 0.2.1 沒有 `IITC.hooks` 的 IITC → 0.3.0 板子點選 → IITC → 0.3.1 IITC 選取／關閉 → 板子
  → 0.4.0 板子點的 Portal 在 IITC 畫面外時移過去 → 0.4.1 先送 `counts` 讓板子一次配好陣列）。
- 使用者已經裝過的版本，Tampermonkey 只在版本號變大時才會更新，所以每次要讓使用者重裝都要升版。
- 韌體沒有版本號；協定版本是 `v: 1`（`MODEL_PROTOCOL_VERSION`），格式不相容時才要改。
- core 和 mobile 沒有修改，所以不需要升版。
