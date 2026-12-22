<div align="center">

# IITC × Waveshare 7 吋觸控螢幕

把 IITC 的 Ingress 地圖同步顯示在 Waveshare **ESP32-S3-Touch-LCD-7** 上

</div>

---

這個 repo fork 自 **[IITC-CE/ingress-intel-total-conversion](https://github.com/IITC-CE/ingress-intel-total-conversion)**（IITC Community Edition）。
主要的修改是讓 IITC 可以搭配 **Waveshare ESP32-S3-Touch-LCD-7**（7 吋 800×480 觸控螢幕）使用：
IITC 畫面上的 Portal、Link、Field 會即時送到螢幕上，可以直接在螢幕上拖曳、縮放、點 Portal 看資料。

> 這是個人的非官方 fork，與 IITC-CE 團隊和 Niantic 都沒有關係。IITC 本身的問題請到 [IITC-CE](https://github.com/IITC-CE/ingress-intel-total-conversion/issues) 回報。

## 運作方式

```
┌──────── 電腦／手機 ────────┐       區網 HTTPS        ┌── ESP32-S3-Touch-LCD-7 ──┐
│ intel.ingress.com + IITC   │  ───────────────────▶   │ 地圖、Portal 名稱、觸控    │
│   └ plugin「ESP32 display」 │  Portal／Link／Field     │ 自己下載底圖圖磚           │
└────────────────────────────┘                         └──────────────────────────┘
```

- 登入和向 Intel 要資料都由原本的 IITC 處理，板子不碰 Ingress 帳號。
- IITC 每次重新整理地圖後，plugin 把畫面範圍內的資料送到板子；在 IITC 點選 Portal，板子會打開它的資訊面板。
- 板子透過 Wi-Fi 自己下載底圖：和 IITC 用同一個底圖，IITC 用 Google 底圖時改用 CartoDB Dark Matter，CartoDB 不能用時改用 Esri 深灰底圖。

## 跟原本的 IITC-CE 相比，新增了什麼

| 位置 | 內容 |
|---|---|
| [`esp32-display/`](esp32-display/) | 板子的韌體（ESP-IDF 5.3 + LVGL 9.2）：顯示地圖和底圖、中文 Portal 名稱、拖曳縮放、Portal 資訊面板 |
| [`plugins/esp32-display.js`](plugins/esp32-display.js) | IITC plugin「ESP32 display」：把地圖資料送到板子 |

IITC 本身的其他程式碼沒有修改，跟上游一致。

## 開始使用

- **安裝 plugin、設定和日常使用**：看 [esp32-display/USAGE.md](esp32-display/USAGE.md)。
- **編譯、燒錄韌體，傳輸協定和技術細節**：看 [esp32-display/README.md](esp32-display/README.md)。

需要的硬體：

- Waveshare ESP32-S3-Touch-LCD-7（ESP32-S3N16R8：16 MB Flash、8 MB PSRAM）
- 一台可以跑 IITC 的電腦或 Android 手機，和板子連在同一個 Wi-Fi

## 致謝與授權

- **IITC**：[IITC-CE](https://github.com/IITC-CE/ingress-intel-total-conversion)，延續自原本的 [iitc-project](https://github.com/iitc-project/ingress-intel-total-conversion)。
  IITC 的安裝、文件和最新消息請看 [iitc.app](https://iitc.app/)。
- **板子的驅動程式**（螢幕時序、觸控、IO 擴充）：來自 Waveshare 官方的 [waveshareteam/ESP32-S3-Touch-LCD-7](https://github.com/waveshareteam/ESP32-S3-Touch-LCD-7)。
- 授權沿用 IITC 的 [ISC License](LICENSE)，其他相關說明見 [ATTRIBUTION.md](ATTRIBUTION.md)。
