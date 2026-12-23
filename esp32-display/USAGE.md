# 使用說明：IITC 地圖顯示在 ESP32 觸控螢幕

讓 IITC 畫面上的 Portal、Link、Field 同步顯示在 7 吋觸控螢幕上，也可以直接在螢幕上拖曳、縮放、點 Portal 看資料。

這份說明假設板子已經燒好韌體。編譯和燒錄的方式請看 [README.md](README.md)。

## 需要準備

- 燒好韌體的 Waveshare ESP32-S3-Touch-LCD-7，接上 USB 電源。
- 一台跑 IITC 的電腦或 Android 手機，跟板子**連在同一個 Wi-Fi**。
- plugin 檔案 `esp32-display.user.js`。在專案根目錄執行下面的指令產生：

  ```sh
  mkdir -p build/local/plugins
  python3 build_plugin.py --out-dir build/local/plugins local plugins/esp32-display.js
  ```

  檔案會在 `build/local/plugins/esp32-display.user.js`。

## 1. 確認板子的網址

### 第一次使用：設定 Wi-Fi

板子還沒有設定 Wi-Fi，或存的網路連不上時，開機後會自動顯示 **Wi-Fi** 畫面：

1. 畫面會列出附近的網路，右邊顯示要不要密碼（Password／Open）和訊號強度。清單不完整時按 **Scan** 重新掃描。
2. 點要連的網路。需要密碼的網路會出現螢幕鍵盤，輸入密碼後按 **Connect**（勾選 **Show** 可以看到輸入的密碼）。
3. 連上後畫面會顯示 `Connected to ...`，接著自動關掉。板子會記住這個網路，下次開機自動連線。

要連的網路是**隱藏網路**（不廣播名稱，清單裡看不到）時，按清單最後的 **Other network (hidden)...**，
輸入網路名稱和密碼後按 **Connect**；開放網路的密碼留空。在名稱欄按鍵盤的 ↵ 會跳到密碼欄。

密碼錯誤或找不到網路時，畫面上方會顯示原因，可以重新選擇。輸錯的密碼不會被記住，板子會換回原本存著的網路。

之後想換網路，點螢幕**左上角的 Wi-Fi 圖示和網址**，就會打開同一個畫面。

想讓板子忘記目前的網路（例如板子要送人、或那個網路不用了）：在 Wi-Fi 畫面按最上面的 **Forget**，再按一次 **Forget** 確認。
板子會馬上斷線，之後不會自己連回去，重開機也一樣，要重新選一個網路。

### 板子的網址

板子連上 Wi-Fi 後，螢幕左上角會顯示它的網址，例如 `https://192.168.88.123`。後面的步驟都會用到這個網址。

- 一直顯示 `connecting...`：還在連線，請確認板子離基地台不會太遠。
- 顯示 `Wi-Fi: cannot connect (tap here)` 或 `Wi-Fi not set (tap here)`：點一下左上角，重新選擇網路。

## 2. 安裝 plugin

依你跑 IITC 的方式，選一種安裝。

### IITC Button（瀏覽器擴充功能）

1. 按瀏覽器工具列上的 IITC Button 圖示，再按 **Settings**。
2. 在 **External plugins** 選 **Add external plugin**。
3. 選 `esp32-display.user.js`，然後打開它。

### Tampermonkey／Violentmonkey

1. 在 `build/local/plugins` 資料夾開一個本機伺服器：

   ```sh
   cd build/local/plugins && python3 -m http.server 8000 --bind 127.0.0.1
   ```

2. 用**同一台電腦**的瀏覽器打開 `http://localhost:8000/esp32-display.user.js`，Tampermonkey 會顯示安裝頁，按 **安裝**。
3. 裝好後，在終端機按 Ctrl+C 關掉伺服器。

也可以在 Tampermonkey 的控制台按 **新增腳本**，把整個檔案內容貼進去存檔。

### IITC Mobile（Android）

1. 把 `esp32-display.user.js` 複製到手機。
2. 在 IITC Mobile 進入 **Settings → Plugins**，按右上角的 **+**，選這個檔案。

### 更新 plugin

拿到新版的 `esp32-display.user.js` 時，照同樣的方式再裝一次就會覆蓋舊版，之後重新整理 IITC。

## 3. 接受板子的憑證（只要做一次）

板子用自簽的 HTTPS 憑證，瀏覽器第一次連線時會擋下來，要先手動接受一次：

1. 在**跑 IITC 的同一個瀏覽器**打開板子的網址，例如 `https://192.168.88.123/`。
2. 出現「你的連線不是私人連線」之類的警告時，按 **進階** → **繼續前往**。
3. 看到黃字標題「IITC display」和「這個瀏覽器已經接受顯示器的憑證」的頁面就完成了，這個分頁可以關掉。

IITC Mobile 沒有這一步，第一次送資料時會跳出「SSL Certificate Error」，按 **continue**。

> 為什麼一定要用 HTTPS：`intel.ingress.com` 是 HTTPS 網頁，瀏覽器不准它把資料送到 `http://` 的網址。

## 4. 在 IITC 裡設定

1. 打開或重新整理 `intel.ingress.com`。
2. 在 IITC 工具列按 **ESP32 display**，會打開設定視窗。
3. **Device address** 填入板子的網址，例如 `https://192.168.88.123`。
4. 勾選 **Send after every map refresh**。
5. 按 **OK**。

如果 Chrome 問要不要允許這個網站存取區域網路上的裝置，請按 **允許**。

設定視窗的按鈕：

| 按鈕 | 用途 |
|---|---|
| **Open device** | 在新分頁打開板子的網址，用來接受憑證 |
| **Send now** | 馬上把目前的地圖送到板子 |
| **OK** | 關閉視窗，設定會自動儲存 |

視窗下方的 **Status** 會顯示上一次傳送的結果，例如 `sent 320 portals, 659 links, 254 fields`。

## 5. 開始使用

設定好之後，**移動 IITC 的地圖，等 IITC 載入完成**，板子會自動換到同一個範圍。

- 板子顯示的是 IITC 畫面範圍再往外多 20% 的 Portal、Link、Field。
- 在 IITC 點選一個 Portal，板子會打開這個 Portal 的資訊面板，並顯示 Mod 和共振器。
- 在板子上拖曳或縮放之後，只要 IITC 的畫面沒有移動，板子就會停在你調整後的位置；IITC 一移動，板子就跟著換過去。

## 板子上的操作

| 操作 | 效果 |
|---|---|
| 拖曳 | 平移地圖 |
| 左下 `+`／`−` | 放大／縮小，每次 2 倍 |
| 左下 `⌂` | 回到 IITC 目前的畫面範圍 |
| 縮小 | z15 以下 Portal 圓點變小，z13 以下只顯示 L5 以上的 Portal，畫面不會擠成一片 |
| 點 Portal | 右側打開資訊面板：名稱、等級、陣營、血量、共振器。IITC 也會跟著選取這個 Portal，約 1 秒內抓到詳細資料後，面板會多顯示 Mod 和共振器 |
| 關掉面板、點空白處 | 取消選取，IITC 也跟著取消 |

點的 Portal 如果在 IITC 畫面外（在板子上拖遠了），IITC 會移過去；板子的畫面和縮放維持不變，新資料送到後直接補上。

反過來也一樣：在 IITC 點別的 Portal，板子會跟著選取並打開面板；在 IITC 關掉 Portal 資訊，板子的面板也會關掉。

畫面上看得到：

- **上方狀態列**：板子網址、各陣營的 Portal 數（R 反抗軍、E 啟蒙軍、M Machina）、Link 和 Field 數、IITC 的縮放等級、資料多久前更新。
- **Portal**：藍色是反抗軍、綠色是啟蒙軍、紅色是 Machina、橘色是中立，圓點越大等級越高。
- **Portal 名稱**：縮放到 16 以上才顯示；名稱擠在一起時只留一部分，選取中的和等級高的優先。
- **右下角**：底圖的出處。打開 Portal 資訊面板時會移到面板左邊。

## 底圖

板子會自己透過 Wi-Fi 下載底圖。

- IITC 用 CartoDB、OpenStreetMap 這類一般底圖時，板子顯示同一個底圖。
- IITC 用 Google 或 Bing 底圖時，板子改用深色的 **CartoDB Dark Matter**。
- CartoDB 無法使用時（例如 CARTO 金鑰的每月額度用完），板子自動改用 **Esri 深灰底圖**。
  想用回 CartoDB，可以到 IITC 的 **API keys** 頁面填自己的 CARTO 金鑰，再重開板子。
- 拖到新的區域時，底圖要幾秒下載，會先顯示黑色，下載好就自動補上。

## 常見問題

**移動 IITC 地圖，板子沒有跟著換過去**

1. 打開 IITC 的 **ESP32 display** 視窗，確認網址正確，**Send after every map refresh** 有勾選。
2. 看 **Status** 的訊息：
   - `failed: Failed to fetch` 或 `timeout`：通常是還沒接受憑證，回到第 3 步再做一次；也確認電腦和板子在同一個 Wi-Fi。
   - `failed: HTTP 400 ...`：板子收到的資料有問題，把完整訊息記下來回報。
3. 按 **Send now** 試試看。手動送可以、自動送不行的話，請更新到最新版的 plugin（0.2.1 以後）。

**板子的網址變了**

路由器可能分配了新的 IP。看板子左上角的新網址，在 IITC 的設定視窗改掉，並重新接受一次憑證（第 3 步）。

**Portal 名稱的中文顯示成方框**

板子裡沒有中文字型，要另外燒錄，方法見 README 的「顯示中文 Portal 名稱」。

**拖到 IITC 範圍外是空白的**

板子只有 IITC 送來的資料，沒辦法自己向 Intel 要資料。拖到範圍外時底圖還會顯示，但沒有 Portal、Link、Field。把 IITC 的地圖移過去就會補上。

**畫面上的資料是舊的**

狀態列最右邊顯示資料多久前更新。IITC 只在地圖重新整理後才會送資料，移動一下 IITC 的地圖，或按 **Send now**。
