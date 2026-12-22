# IITC display：Waveshare ESP32-S3-Touch-LCD-7

把 IITC 目前畫面上的 Portal、Link、Field 顯示在 Waveshare **ESP32-S3-Touch-LCD-7**
（ESP32-S3N16R8：16 MB Flash、8 MB PSRAM，7 吋 800×480 觸控螢幕）上。

## 架構

IITC 是在 `intel.ingress.com` 網頁裡執行的 userscript，需要 Google 登入和完整的瀏覽器，沒辦法直接在 ESP32 上執行。
所以分成兩部分：

```
┌──────────────── 電腦／手機 ────────────────┐         區網 HTTPS          ┌──── ESP32-S3-Touch-LCD-7 ────┐
│ intel.ingress.com + IITC                    │  POST /api/map    (JSON)    │ esp_https_server              │
│   └ plugin「ESP32 display」                 │ ──────────────────────────▶ │   → cJSON 解析（PSRAM）        │
│     (plugins/esp32-display.js)              │  POST /api/portal (JSON)    │   → LVGL 9 地圖、觸控、資訊面板 │
└─────────────────────────────────────────────┘                             └───────────────────────────────┘
```

- 登入、向 Intel 伺服器要資料都由原本的 IITC 處理，板子不碰 Ingress 帳號。
- IITC 每次重新整理地圖後，plugin 把可視範圍（外加 20%）的 Portal、Link、Field 送到板子。
- 在 IITC 點選 Portal 後，plugin 送出詳細資料（Mod、共振器、擁有者），板子自動打開資訊面板。

板級程式（`main/board.c`：RGB 時序、CH422G、GT911、防閃爍設定）取自
[rk1029/diguaqiu-esp32-all](https://github.com/rk1029/diguaqiu-esp32-all)。

## 板子上的操作

- 拖曳：平移地圖
- 右下 `+`／`−`：縮放；`⌂`：回到 IITC 的畫面範圍
- 點 Portal：右側顯示等級、陣營、血量、共振器數量；在 IITC 選過的 Portal 會多顯示 Mod 和共振器
- 上方狀態列：IP、各陣營 Portal 數、Link／Field 數、IITC 縮放等級、資料多久前更新

IITC 只是定時重新整理、畫面位置沒變時，會保留在板子上拖曳和縮放後的檢視；IITC 移動地圖後，板子跟著換到新的範圍。

## 編譯與燒錄

需要 ESP-IDF 5.3 或 5.4（`main/idf_component.yml` 會自動下載 LVGL 9.2、esp_lvgl_port、GT911、mDNS）。

```sh
cd esp32-display
idf.py set-target esp32s3
idf.py menuconfig        # IITC display → Wi-Fi SSID、密碼
idf.py build flash monitor
```

第一次建置時，`main/CMakeLists.txt` 會用 `openssl` 產生自簽憑證到 `main/certs/`（不提交到 git）。
Windows 上找不到 openssl 時，會再到 Git for Windows 的安裝目錄找。

### 顯示中文 Portal 名稱（建議）

內建字型 Montserrat 沒有中文。可以把一個 **TrueType 外框**（`.ttf`，不是 CFF 外框的 `.otf`）的字型燒進 `font` 分割區
（0x310000 起，最大 12.9 MB），板子開機時用 LVGL Tiny TTF 載入：

```sh
python -m esptool --chip esp32s3 write_flash 0x310000 你的字型.ttf
```

請使用授權允許散佈和嵌入的字型（例如 SIL OFL 授權的字型）。字級在 `menuconfig → IITC display → Font size` 設定。
沒燒字型時，名稱中的中文會顯示成方框，其他功能照常。

## 在 IITC 裡設定

1. 安裝 `ESP32 display` plugin（`plugins/esp32-display.js`，用 `./build.py local` 建置後在 `build/local/plugins/` 裡）。
2. 板子連上 Wi-Fi 後，畫面上方會顯示 `https://<IP>`。
3. **在跑 IITC 的同一個瀏覽器** 開一次 `https://<IP>/`，接受自簽憑證的警告（Chrome：進階 → 繼續前往）。
   IITC Mobile 會在第一次送資料時跳出「SSL Certificate Error」，按 continue。
4. 在 IITC 工具列按 **ESP32 display**，填入 `https://<IP>`，勾選「Send after every map refresh」。
5. 移動 IITC 的地圖，板子就會顯示同一個範圍。

> `intel.ingress.com` 是 https 頁面，瀏覽器不准它送資料到 `http://`，所以一定要走 https。
> Chrome 的「區域網路存取」保護可能會詢問是否允許這個網站存取區網裝置，請按允許。

## 傳輸協定（v1）

`POST /api/map`，`Content-Type: text/plain`，內容是 JSON：

```json
{
  "v": 1,
  "view": { "lat": 25033964, "lng": 121564468, "zoom": 16, "n": 0, "s": 0, "e": 0, "w": 0 },
  "selected": "guid 或空字串",
  "portals": [[latE6, lngE6, team, level, health, resCount, "title", "guid"]],
  "links":   [[oLatE6, oLngE6, dLatE6, dLngE6, team]],
  "fields":  [[lat1E6, lng1E6, lat2E6, lng2E6, lat3E6, lng3E6, team]]
}
```

`team` 同 IITC：0 中立、1 反抗軍、2 啟蒙軍、3 Machina。上限：Portal 3000、Link 3000、Field 2000，body 最大 1 MB。

`POST /api/portal`：

```json
{
  "v": 1, "guid": "...", "title": "...", "team": 2, "level": 7, "health": 85, "resCount": 8,
  "owner": "agent", "latE6": 25033964, "lngE6": 121564468,
  "mods": [["Portal Shield", "VERY_RARE", "agent"], null],
  "resonators": [[8, 6000, "agent"], null]
}
```

`GET /api/status` 回傳收到的次數、距上次更新的毫秒數和剩餘記憶體。

## 限制

- 板子只顯示 IITC 送來的資料，不能自己向 Intel 要資料；在板子上平移到 IITC 範圍外會是空白。
- 不畫底圖（地圖圖磚），只畫 Portal、Link、Field。
- 跨換日線（經度 ±180°）的 Link／Field 不處理。
- Wi-Fi 帳密在編譯時設定（menuconfig）。
