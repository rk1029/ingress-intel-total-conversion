#pragma once

/*
 * 接收 IITC plugin 資料的 HTTP（80）與 HTTPS（443）server。
 *   POST /api/map     地圖（portal、link、field）
 *   POST /api/portal  選取中的 Portal 詳細資料
 *   GET  /api/status  狀態 JSON
 *   GET  /            說明頁：在瀏覽器開一次、接受自簽憑證後，IITC 才送得進來
 * intel.ingress.com 是 https 頁面，瀏覽器不准它送到 http，所以實際上走 443；80 只給除錯用。
 */
#ifdef __cplusplus
extern "C" {
#endif

/** Wi-Fi 啟動之後呼叫。 */
void server_start(void);

#ifdef __cplusplus
}
#endif
