# IITC display：Waveshare ESP32-S3-Touch-LCD-7

把 IITC 目前畫面上的 Portal、Link、Field 顯示在 Waveshare **ESP32-S3-Touch-LCD-7**
（ESP32-S3N16R8：16 MB Flash、8 MB PSRAM，7 吋 800×480 觸控螢幕）上。

安裝 plugin 和日常使用的步驟請看 **[USAGE.md](USAGE.md)**；這份 README 是給要編譯、修改韌體的人看的。

## 架構

IITC 是在 `intel.ingress.com` 網頁裡執行的 userscript，需要 Google 登入和完整的瀏覽器，沒辦法直接在 ESP32 上執行。
所以分成兩部分：

```
┌──────────────── 電腦／手機 ────────────────┐         區網 HTTPS          ┌──── ESP32-S3-Touch-LCD-7 ────┐
│ intel.ingress.com + IITC                    │  POST /api/map    (JSON)    │ esp_https_server              │
│   └ plugin「ESP32 display」                 │ ──────────────────────────▶ │   → 串流解析進 PSRAM           │
│     (plugins/esp32-display.js)              │  POST /api/portal (JSON)    │   → LVGL 9 地圖、觸控、資訊面板 │
│                                             │ ◀────────────────────────── │                               │
│                                             │  GET /api/selection（每秒） │   板子上點的 Portal            │
└─────────────────────────────────────────────┘                             └───────────────────────────────┘
```

- 登入、向 Intel 伺服器要資料都由原本的 IITC 處理，板子不碰 Ingress 帳號。
- IITC 每次重新整理地圖後，plugin 把可視範圍（外加 20%）的 Portal、Link、Field 送到板子。
- 在 IITC 點選 Portal 後，plugin 送出詳細資料（Mod、共振器、擁有者），板子自動打開資訊面板。
- 底圖：plugin 一起送出 IITC 目前底圖的圖磚網址，板子自己透過 Wi-Fi 下載圖磚（見下面的「底圖」）。
- 地圖資料（`main/model.c`）用自己寫的串流解析器，直接從原文讀進地圖結構：用 cJSON 先建整棵樹的話，
  Link／Field 多的地圖（約 200 KB）要 1 MB 以上的 PSRAM，會配置失敗。Portal 詳細資料很小，仍然用 cJSON。
  原文不先整份讀進記憶體：server 直接把 socket 的資料交給解析器，解析器只用一塊 4 KB 的窗口，邊收邊解析；
  plugin 0.4.1 起先送 `counts`，Portal、Link、Field 的陣列一次配好剛好的大小；舊版 plugin 沒送時陣列從 64 筆開始加倍，
  最後再縮回實際筆數。所以 `view` 要在 `portals`、`links`、`fields` 前面（plugin 就是這個順序）。
  收地圖時 PSRAM 只要放舊地圖和新地圖。為了讓 PSRAM 少碎一點：圖磚像素（16 × 128 KB）、拖曳快取、RES／ENL 的 field 圖層
  開機就配好；Portal 名稱集中放在 16 KB 的字串區，不是每個名稱一個小配置。
  陣列要一整塊連續的空間（3000 個 Portal 約 228 KB），還是放不下時，板子先釋放圖磚快取的像素再試一次，底圖之後重新下載（約 2 秒）。
  協定上限 3000 Portal／3000 Link／2000 Field（約 740 KB）實測連送多次都收得下，解析約 1.8 秒（含接收）。

板級程式（`main/board.c`：RGB 時序、CH422G、GT911、防閃爍設定）取自
Waveshare 官方的 [waveshareteam/ESP32-S3-Touch-LCD-7](https://github.com/waveshareteam/ESP32-S3-Touch-LCD-7)。

## 板子上的操作

- 拖曳：平移地圖
- 左下 `+`／`−`：縮放（每次 2 倍，圖磚才能 1:1 顯示）；`⌂`：回到 IITC 的畫面範圍
- 縮放到 16 以上（同 IITC 的 portal-names plugin）時，Portal 下方顯示名稱；名稱重疊時先留選取中的和等級高的
- 縮小時 Portal 不會擠成一片：z15 圓點縮小（L1 半徑 2 到 L8 半徑 6，z16 以上是 3 到 9），z14 以下只剩 2–3 像素；
  z13 以下只畫 L5 以上（跟 Intel 地圖一樣先藏低等級），沒有等級的 placeholder Portal 在 z15 以下不畫。
  高等級畫在低等級上面；沒畫出來的 Portal 點不到，選取中的 Portal 一律畫
- 點 Portal：右側顯示等級、陣營、血量、共振器數量，IITC 也跟著選取這個 Portal（plugin 0.3.0 以後），
  IITC 抓到詳細資料後送回板子，面板會多顯示 Mod 和共振器；在 IITC 選取或關掉 Portal 資訊，板子也跟著（plugin 0.3.1 以後）
- 上方狀態列：IP、各陣營 Portal 數、Link／Field 數、IITC 縮放等級、資料多久前更新
- 點狀態列左邊（Wi-Fi 和網址）：打開 Wi-Fi 設定畫面，見下面的「Wi-Fi 設定」

## Wi-Fi 設定

- 開機時先連 NVS 裡存的網路；NVS 沒有時用 menuconfig 填的預設值（可以留空）。
- 沒有任何網路、或存的網路連續 4 次連不上時，自動打開 **Wi-Fi 畫面**：列出附近的網路（中文 SSID 用 TrueType 字型顯示，
  同名的只留訊號最強的），點一個、用螢幕鍵盤輸入密碼後連線。**連上才把帳密存進 NVS**，連不上就換回原本存著的網路。
- 自動打開的畫面不會暫停背景重試（每 15 秒試一次存著的網路），連回去就自己關掉，例如路由器重開時；
  使用者一按掃描或選網路，就暫停重試（連線中沒辦法掃描），直到關掉畫面。
- 隱藏網路（不廣播名稱，掃描不到）：按清單最後的 **Other network (hidden)...**，手動輸入名稱和密碼（開放網路密碼留空）。
- 清單最上面顯示存著的網路和 **Forget** 按鈕（存著的網路不在附近時也忘得掉），確認後從 NVS 清掉並斷線。
  NVS 會留一個空的 SSID，所以重開機後也不會退回 menuconfig 的預設網路。
- 密碼存在 NVS，沒有加密（沒開 NVS encryption）。

IITC 只是定時重新整理、畫面位置沒變時，會保留在板子上拖曳和縮放後的檢視；IITC 移動地圖後，板子跟著換到新的範圍。

## 編譯與燒錄

需要 ESP-IDF 5.3 或 5.4（`main/idf_component.yml` 會自動下載 LVGL 9.2、esp_lvgl_port、GT911、mDNS）。

```sh
cd esp32-display
idf.py set-target esp32s3
idf.py menuconfig        # 選填：IITC display → 預設的 Wi-Fi SSID、密碼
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

請使用授權允許散佈和嵌入的字型（例如 SIL OFL 授權的字型）。

實測可用：Google Fonts 的 Noto Sans TC（`ofl/notosanstc/NotoSansTC[wght].ttf`，SIL OFL）。
它是可變字型，預設字重是最細的 Thin，Tiny TTF 只畫預設字重；先用 fontTools 轉成 Medium 並拿掉用不到的表格（11.9 MB → 7.0 MB）：

```sh
pip install fonttools
python - <<'PY'
from fontTools.ttLib import TTFont
from fontTools.varLib import instancer
f = instancer.instantiateVariableFont(TTFont("NotoSansTC[wght].ttf"), {"wght": 500})
for t in ["GSUB", "GPOS", "BASE", "GDEF", "vhea", "vmtx", "STAT", "gasp", "prep", "HVAR", "avar", "fvar", "gvar"]:
    if t in f: del f[t]
f.save("NotoSansTC-Medium.ttf")
PY
python -m esptool --chip esp32s3 write_flash 0x310000 NotoSansTC-Medium.ttf
```

`idf.py flash` 只寫程式，不會蓋掉字型。字級在 `menuconfig → IITC display → Font size` 設定。
沒燒字型時，名稱中的中文會顯示成方框，其他功能照常。

## 在 IITC 裡設定

詳細步驟（各種安裝方式、常見問題）見 [USAGE.md](USAGE.md)，這裡只列重點。

1. 安裝 `ESP32 display` plugin。只建置這一個 plugin 不需要 `npm install`：
   `python3 build_plugin.py --out-dir build/local/plugins local plugins/esp32-display.js`（在專案根目錄執行，
   要先建立 `build/local/plugins`），產生 `build/local/plugins/esp32-display.user.js`。
   IITC 正式版沒有 `IITC.hooks`，plugin 要 0.2.1 以後才會自動傳送。
2. 板子連上 Wi-Fi 後，畫面上方會顯示 `https://<IP>`。
3. **在跑 IITC 的同一個瀏覽器** 開一次 `https://<IP>/`，接受自簽憑證的警告（Chrome：進階 → 繼續前往）。
   IITC Mobile 會在第一次送資料時跳出「SSL Certificate Error」，按 continue。
4. 在 IITC 工具列按 **ESP32 display**，填入 `https://<IP>`，勾選「Send after every map refresh」。
5. 移動 IITC 的地圖，板子就會顯示同一個範圍。

> `intel.ingress.com` 是 https 頁面，瀏覽器不准它送資料到 `http://`，所以一定要走 https。
> Chrome 的「區域網路存取」保護可能會詢問是否允許這個網站存取區網裝置，請按允許。

## 底圖

- IITC 用一般的圖磚底圖（CartoDB、OpenStreetMap 等）時，板子顯示同一個底圖。
- IITC 用 Google 底圖（或 Bing 這類由程式產生網址的底圖）時，板子改用 **CartoDB Dark Matter**，
  網址取自 IITC 自己的 CartoDB 圖層，所以會帶上 IITC「API keys」頁面設定的 CARTO 金鑰。
- 底圖回 HTTP 錯誤時（例如 CARTO 金鑰的每月額度用完時回 429），板子整張地圖改用
  **Esri World Dark Gray Base**（不需要金鑰），直到 plugin 送來不同的底圖或重開機。
- 圖磚是 256×256 的 PNG 或 JPEG，下載後解碼成 RGB565，快取 16 張在 PSRAM。一個畫面約 12 張。
- 兩個下載任務同時下載，各自沿用同一條連線（keep-alive）。Esri 會保留連線；CDN 有快取的圖磚每張約 0.1 秒，
  沒去過的地點 Esri 要當場產生，每張 0.3–0.5 秒。換到新地點時載滿 12 張：去過的約 1.1 秒（一條連線時 1.5 秒），
  沒去過的約 3.2 秒（一條連線時 5.4 秒）。CartoDB 每次回應都關閉連線，每張都要重新做 TLS 握手，大約 0.6 秒。
- 下載失敗的圖磚 10 秒後重試；畫面靜止時也會每 3 秒檢查一次還缺哪些圖磚，不會一直留著黑塊。
- 縮放超過底圖的最大等級時（Esri 只到 z16），用最大等級的圖磚放大顯示，會比較模糊。
- 右下角顯示底圖出處，這是 CARTO、OpenStreetMap、Esri 的使用條件。資訊面板打開時，出處移到面板左邊，不會被蓋住
  （`panel_set_visible`；寬度限制在面板和左下縮放按鈕之間，太長時換行）。

## 傳輸協定（v1）

`POST /api/map`，`Content-Type: text/plain`，內容是 JSON：

```json
{
  "v": 1,
  "view": { "lat": 25033964, "lng": 121564468, "zoom": 16, "n": 0, "s": 0, "e": 0, "w": 0 },
  "counts": { "portals": 400, "links": 500, "fields": 190 },
  "selected": "guid 或空字串",
  "portals": [[latE6, lngE6, team, level, health, resCount, "title", "guid"]],
  "links":   [[oLatE6, oLngE6, dLatE6, dLngE6, team]],
  "fields":  [[lat1E6, lng1E6, lat2E6, lng2E6, lat3E6, lng3E6, team]]
}
```

`counts` 是選填欄位（plugin 0.4.1 起），只用來一次配好陣列；數字不對也照樣解析。

`tiles` 是選填欄位（plugin 0.2.0 起）：

```json
"tiles": {
  "url": "https://a.basemaps.cartocdn.com/dark_all/{z}/{x}/{y}.png?key=...", "min": 0, "max": 18,
  "attr": "(c) OpenStreetMap contributors, (c) CartoDB",
  "fallback": { "url": "https://server.arcgisonline.com/.../tile/{z}/{y}/{x}", "min": 0, "max": 16, "attr": "..." }
}
```

網址裡板子只代換 `{z}` `{x}` `{y}` `{-y}` `{r}`，其他參數（子網域、`{theme}`、金鑰）plugin 已經先換好。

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

`GET /api/status` 回傳收到的次數、距上次更新的毫秒數、剩餘記憶體和圖磚數（快取中、成功、失敗），
以及圖磚的平均／最長下載時間、平均解碼時間和開過幾條連線（`downloadAvgMs`、`downloadMaxMs`、`decodeAvgMs`、`connects`）。

`GET /api/selection` 回傳板子上最新一次點選 Portal 的事件：`{"boot": 3895884737, "seq": 2, "guid": "...", "latE6": 24830000, "lngE6": 121010000}`。
每點一個 Portal（或關掉面板、點空白處取消選取，這時 `guid` 是空字串）`seq` 加一；IITC 送過來的選取不算事件，避免來回觸發。
`boot` 是開機時的亂數，板子重開後 `seq` 從 0 算起。plugin 每秒輪詢一次（分頁在背景時不問），
只對第一次回應之後的新事件呼叫 `window.renderPortalDetails(guid)`，所以打開 IITC 或板子重開都不會改掉 IITC 目前的選取。
點的 Portal 不在 IITC 目前的畫面裡時（在板子上拖遠了），plugin（0.4.0 以後）先用 `latE6`／`lngE6` 把 IITC 平移過去、縮放不變；
IITC 重新整理後送來的新地圖以這個 Portal 為中心。板子認得這張地圖（點選後 20 秒內、IITC 選的是剛點的 Portal、
而且它正好在新地圖中心），就不重設檢視：保留板子的縮放，Portal 留在原本在螢幕上的位置，畫面看起來不動。
這是 GET、沒有自訂 header，不需要 CORS 預檢；瀏覽器會沿用同一條 HTTPS 連線。

`POST /api/selection`：`{"v": 1, "guid": "..."}`，IITC 選取了別的 Portal 或關掉 Portal 資訊（`guid` 空字串）時，
plugin（0.3.1 以後）從 `portalSelected` hook 送過來，板子跟著選取、打開或關掉面板。這不算板子的事件，不會再回傳給 IITC；
板子已經選著同一個 Portal 時什麼都不做，所以從板子點選後 IITC 回傳的那一次不會重畫。

`GET /api/screenshot` 回傳目前畫面的 800×480 BMP，大約 750 KB（除錯用）。

`GET /api/bench` 模擬拖曳，回傳每幀完整重畫、畫拖曳快取、用快取拖曳的毫秒數，以及各圖層花的時間：`cacheLayersMs` 是整張畫進快取一次，`stripLayersMs` 是補畫 10 條 4 像素寬的直條（除錯用，量測時畫面會停幾秒）。

`GET /api/perf?n=120` 回傳最近 n 秒（最多 120）每秒一筆的效能紀錄，可以先在板子上操作，事後再讀：

| 欄位 | 意思 |
|---|---|
| `cpu` | 兩顆核心的使用率 %（LVGL 畫圖在 Core 1，Wi-Fi、HTTP、圖磚下載在 Core 0） |
| `pressed`、`moves` | 這一秒有沒有手指按著地圖、收到幾次手指移動 |
| `frames`、`frameAvgMs`、`frameMaxMs` | 這一秒重畫了幾次、平均和最長每次幾毫秒 |
| `reads`、`touched`、`readGapMs` | 觸控讀了幾次、其中幾次有手指、兩次讀取最長隔幾毫秒 |
| `scrolls`、`scrollMs` | 拖曳時平移快取的次數和總時間 |
| `freeInternal`、`minInternal`、`freePsram` | 剩餘內部 RAM、內部 RAM 歷史最低值、剩餘 PSRAM |
| `top` | 最忙的 4 個任務：名稱、佔一顆核心的 %、核心 |

`GET /api/status` 另外有 `largestPsram`（PSRAM 最大的連續區塊，看碎片用）、`uptimeS`（開機秒數）和 `resetReason`（ESP-IDF 的 `esp_reset_reason_t`，1 是上電或燒錄），用來看有沒有當機重開。

## 繪圖與效能

- **拖曳快取**：整張地圖先畫成一張 800×440 的圖（PSRAM），拖曳時把它貼上畫面，只補畫新露出來的那一條。
  快取是環形的，平移時只移動起點、不搬資料；每次手指移動就把新的窄條畫進快取，所以拖得再遠，每幀的工作量也只跟這次移動的距離有關。
- 拖曳中補畫的窄條不畫 Portal 名稱（窄條邊上會被切到）；停止 0.8 秒後整張重畫快取，名稱就會補上。
- 拖曳中才下載好的圖磚，會直接補畫進快取裡那一格，不用等放開手指。
- **Field 和 Link** 自己光柵化成每個陣營一張 A8 圖（掃描線填三角形、Wu 反鋸齒線），再自己混進 RGB565 緩衝區；
  **不縮放的圖磚**和**快取貼上畫面**也是自己逐列複製。交給 LVGL 畫時，不管裁切範圍多小，它都會處理整張圖，一條窄條就要幾十毫秒。
- LVGL 的記憶體配置改成優先用 PSRAM（`main/lv_mem_psram.c`），中文名稱的字形快取才不會吃光內部 RAM。
- 內部 RAM 很少（LCD bounce buffer 約 74 KB、Wi-Fi 約 70 KB）：HTTP／HTTPS server 的任務 stack 放 PSRAM（`task_caps`，省約 20 KB），
  Wi-Fi 靜態 RX 緩衝區從 16 減到 10（省約 10 KB，收地圖速度不變）。開機後內部 RAM 約 75 KB，壓力測試下最低約 58 KB。
- **Portal 圓點**也自己畫：每種半徑先算好一張反鋸齒的透明度遮罩（50% 底色＋不透明外框，同 LVGL 的樣子），直接混進緩衝區。
  交給 LVGL 時每個圓點都是一個繪圖工作，還要和前面所有工作檢查重疊；縮小到 z15 時畫面上有上千個 Portal，
  一次重畫要好幾秒（3000 個密集的 Portal 畫了幾十秒還沒畫完），自己畫只要約 0.1 秒。
  縮小時圓點變小、z13 以下只畫 L5 以上之後，3000 個 Portal 重畫快取 z15 約 150 ms、z14 約 120 ms、z13 約 100 ms。
- **放大的圖磚**：整數倍放大（z17 用 z16 的圖磚放大 2 倍等）也自己貼。交給 LVGL 縮放時，一幀要 3 秒以上。
- **Field 光柵化**：每個三角形每一列只記起點和終點，最後逐列累加，不管三角形多大，每列都只寫兩個位元組；
  整個範圍都在三角形裡的 Field 不畫，只把那個陣營的層數加一。左右拖曳時補畫的是又窄又高的直條（4×440），
  這時改成 x、y 對調、一欄一欄畫，一條從 170 ms 降到 15 ms。
- 實測（約 800 個 Portal、850 條 Link、570 個 Field，z16）：拖曳時每秒處理 4–9 次手指移動，每幀 50–75 ms；靜止後整張重畫快取約 0.25 秒。
  z17 以上的真實拖曳每幀 53–68 ms，跟 z16 差不多。

## 限制

- 板子只顯示 IITC 送來的資料，不能自己向 Intel 要資料；在板子上平移到 IITC 範圍外，只有底圖，沒有 Portal、Link、Field。
- Google 底圖沒辦法在板子上顯示（只能透過 Google Maps 的 JavaScript API 使用），改用 CartoDB Dark Matter。
- 跨換日線（經度 ±180°）的 Link／Field 不處理。
- Wi-Fi 只支援 WPA／WPA2／WPA3 個人版和開放網路，不支援企業版（802.1X）。螢幕鍵盤只能輸入英數和符號，中文名稱的隱藏網路沒辦法手動輸入。
