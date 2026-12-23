#include "wifi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "mdns.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "wifi";

#define NVS_NS        "wifi"
#define FAIL_RETRIES  4          /* 連續失敗幾次算連不上（畫面會跳出 Wi-Fi 設定） */
#define RETRY_US      (15 * 1000 * 1000)   /* 連不上之後，背景每隔多久再試一次 */
#define MAX_SCAN      32
#define MAX_APS       24

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile wifi_state_t s_state = WIFI_STARTING;
static char s_ip[16];
static char s_ssid[33];
static char s_pass[65];
static bool s_has_creds;
static bool s_save_on_connect;   /* 使用者在畫面上選的網路：連上才存 */
static bool s_user_attempt;      /* 使用者剛按了連線：暫停時也要重試到成功或失敗 */
static bool s_switching;         /* 換網路：等舊連線斷掉再連新的 */
static bool s_paused;
static bool s_scanning;
static bool s_scan_done;
static int s_fails;
static int s_reason;
static wifi_ap_t s_aps[MAX_APS];
static int s_ap_count;
static esp_timer_handle_t s_retry_timer;

static void apply_config(void)
{
    wifi_config_t wc = {0};
    memcpy(wc.sta.ssid, s_ssid, strnlen(s_ssid, sizeof(wc.sta.ssid)));
    memcpy(wc.sta.password, s_pass, strnlen(s_pass, sizeof(wc.sta.password)));
    /* 門檻用 WPA：比較舊的 WPA 網路也連得上，WPA2／WPA3 也都高於這個門檻 */
    wc.sta.threshold.authmode = s_pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    esp_wifi_set_config(WIFI_IF_STA, &wc);
}

static void load_credentials(void)
{
    nvs_handle_t h;
    bool in_nvs = false;   /* NVS 有 ssid 這個值（忘記網路後是空字串）：就不用 menuconfig 的預設值 */
    s_has_creds = false;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t n1 = sizeof(s_ssid), n2 = sizeof(s_pass);
        if (nvs_get_str(h, "ssid", s_ssid, &n1) == ESP_OK) {
            in_nvs = true;
            if (s_ssid[0]) {
                if (nvs_get_str(h, "pass", s_pass, &n2) != ESP_OK) s_pass[0] = '\0';
                s_has_creds = true;
                ESP_LOGI(TAG, "saved network: %s", s_ssid);
            }
        }
        nvs_close(h);
    }
    if (!in_nvs && CONFIG_IITC_WIFI_SSID[0]) {
        strlcpy(s_ssid, CONFIG_IITC_WIFI_SSID, sizeof(s_ssid));
        strlcpy(s_pass, CONFIG_IITC_WIFI_PASSWORD, sizeof(s_pass));
        s_has_creds = true;
        ESP_LOGI(TAG, "network from menuconfig: %s", s_ssid);
    }
}

static void save_credentials(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "ssid", s_ssid);
    nvs_set_str(h, "pass", s_pass);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "saved network %s", s_ssid);
}

static void connect_now(void)
{
    s_state = WIFI_CONNECTING;
    if (esp_wifi_connect() != ESP_OK) s_state = WIFI_FAILED;
}

/* 連不上之後的定時重試（esp_timer 任務） */
static void retry_cb(void *arg)
{
    (void)arg;
    if (s_state != WIFI_FAILED || !s_has_creds) return;
    if (s_paused || s_scanning) {
        esp_timer_start_once(s_retry_timer, RETRY_US);   /* 正在掃描或使用者在設定：晚點再試 */
        return;
    }
    s_fails = 0;
    connect_now();
}

static int ap_cmp(const void *a, const void *b)
{
    return ((const wifi_ap_t *)b)->rssi - ((const wifi_ap_t *)a)->rssi;
}

static void scan_done(void)
{
    uint16_t n = MAX_SCAN;
    wifi_ap_record_t *recs = heap_caps_calloc(MAX_SCAN, sizeof(*recs), MALLOC_CAP_SPIRAM);
    /* 在系統事件任務裡執行，它的 stack 很小（約 2.3 KB）：暫存放靜態區，不放 stack */
    static wifi_ap_t aps[MAX_APS];
    int count = 0;
    if (recs && esp_wifi_scan_get_ap_records(&n, recs) == ESP_OK) {
        for (int i = 0; i < n; i++) {
            const char *ssid = (const char *)recs[i].ssid;
            if (!ssid[0]) continue;   /* 隱藏網路 */
            int j = 0;
            while (j < count && strcmp(aps[j].ssid, ssid) != 0) j++;
            if (j < count) {
                if (recs[i].rssi > aps[j].rssi) aps[j].rssi = recs[i].rssi;
                continue;
            }
            if (count == MAX_APS) continue;
            strlcpy(aps[count].ssid, ssid, sizeof(aps[count].ssid));
            aps[count].rssi = recs[i].rssi;
            aps[count].secure = recs[i].authmode != WIFI_AUTH_OPEN;
            count++;
        }
        qsort(aps, count, sizeof(aps[0]), ap_cmp);
    } else {
        esp_wifi_clear_ap_list();
    }
    free(recs);
    portENTER_CRITICAL(&s_lock);
    memcpy(s_aps, aps, sizeof(aps[0]) * count);
    s_ap_count = count;
    s_scanning = false;
    s_scan_done = true;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "scan: %d networks", count);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_has_creds && !s_paused) connect_now();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *ev = data;
        if (s_switching) {
            /* 換網路：舊的斷了，連新的 */
            s_switching = false;
            s_fails = 0;
            apply_config();
            connect_now();
            return;
        }
        if (!s_has_creds && !s_user_attempt) {
            /* 忘記網路後斷線：不重試 */
            s_state = WIFI_NOT_CONFIGURED;
            return;
        }
        if (s_state == WIFI_CONNECTED) s_fails = 0;   /* 本來連著，斷線了：重新算 */
        s_reason = ev->reason;
        s_fails++;
        ESP_LOGW(TAG, "disconnected from %s, reason %d (%d)", s_ssid, ev->reason, s_fails);
        if (s_scanning || (s_paused && !s_user_attempt)) {
            s_state = s_has_creds ? WIFI_FAILED : WIFI_NOT_CONFIGURED;
            return;
        }
        if (s_fails < FAIL_RETRIES) {
            connect_now();
            return;
        }
        s_state = WIFI_FAILED;
        if (s_user_attempt) {
            /* 使用者選的網路連不上：不存，換回原本存著的網路（如果有） */
            s_user_attempt = false;
            s_save_on_connect = false;
            load_credentials();
            if (!s_has_creds) {
                s_state = WIFI_NOT_CONFIGURED;
                return;
            }
            apply_config();
        }
        esp_timer_stop(s_retry_timer);
        esp_timer_start_once(s_retry_timer, RETRY_US);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        scan_done();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_fails = 0;
        s_reason = 0;
        s_user_attempt = false;
        if (s_save_on_connect) {
            s_save_on_connect = false;
            s_has_creds = true;
            save_credentials();
        }
        s_state = WIFI_CONNECTED;
        ESP_LOGI(TAG, "connected to %s, IP %s", s_ssid, s_ip);
    }
}

static void mdns_start(void)
{
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed");
        return;
    }
    mdns_hostname_set(CONFIG_IITC_HOSTNAME);
    mdns_instance_name_set("IITC display");
    mdns_service_add(NULL, "_https", "_tcp", 443, NULL, 0);
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
}

void wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(netif, CONFIG_IITC_HOSTNAME);

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL));
    const esp_timer_create_args_t targs = {.callback = retry_cb, .name = "wifi_retry"};
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_retry_timer));

    /* 帳密由這個模組管理（NVS），不用驅動自己存的那一份 */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    load_credentials();
    if (s_has_creds) {
        apply_config();
        s_state = WIFI_CONNECTING;
    } else {
        ESP_LOGW(TAG, "no Wi-Fi network saved: choose one on the screen");
        s_state = WIFI_NOT_CONFIGURED;
    }
    /* 省電模式會讓 HTTP 收資料變慢好幾倍；這塊板子插電用，不省 */
    esp_wifi_set_ps(WIFI_PS_NONE);
    /* 沒有帳密也要啟動，才能掃描 */
    ESP_ERROR_CHECK(esp_wifi_start());
    mdns_start();
}

wifi_state_t wifi_status(char *ip_out, size_t len)
{
    const wifi_state_t st = s_state;
    if (ip_out && len) {
        snprintf(ip_out, len, "%s", st == WIFI_CONNECTED ? s_ip : "");
    }
    return st;
}

void wifi_get_ssid(char *out, size_t len)
{
    portENTER_CRITICAL(&s_lock);
    strlcpy(out, s_has_creds || s_user_attempt ? s_ssid : "", len);
    portEXIT_CRITICAL(&s_lock);
}

int wifi_last_reason(void)
{
    return s_reason;
}

bool wifi_scan_start(void)
{
    if (s_scanning) return true;
    if (s_state == WIFI_CONNECTING) {
        /* 連線中不能掃描：先停下來（畫面打開時不自動重試） */
        esp_wifi_disconnect();
        s_state = s_has_creds ? WIFI_FAILED : WIFI_NOT_CONFIGURED;
    }
    portENTER_CRITICAL(&s_lock);
    s_scanning = true;
    s_scan_done = false;
    portEXIT_CRITICAL(&s_lock);
    const esp_err_t err = esp_wifi_scan_start(NULL, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan start failed: %s", esp_err_to_name(err));
        portENTER_CRITICAL(&s_lock);
        s_scanning = false;
        s_scan_done = true;
        portEXIT_CRITICAL(&s_lock);
        return false;
    }
    return true;
}

int wifi_scan_get(wifi_ap_t *out, int max, bool *done)
{
    portENTER_CRITICAL(&s_lock);
    const int n = s_ap_count < max ? s_ap_count : max;
    memcpy(out, s_aps, sizeof(s_aps[0]) * n);
    if (done) *done = s_scan_done;
    portEXIT_CRITICAL(&s_lock);
    return n;
}

void wifi_connect_to(const char *ssid, const char *pass)
{
    esp_timer_stop(s_retry_timer);
    const wifi_state_t st = s_state;
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    strlcpy(s_pass, pass, sizeof(s_pass));
    portEXIT_CRITICAL(&s_lock);
    s_save_on_connect = true;
    s_user_attempt = true;
    s_fails = 0;
    s_reason = 0;
    if (st == WIFI_CONNECTED || st == WIFI_CONNECTING) {
        s_switching = true;
        s_state = WIFI_CONNECTING;
        if (esp_wifi_disconnect() == ESP_OK) return;
        s_switching = false;
    }
    apply_config();
    connect_now();
}

void wifi_forget(void)
{
    esp_timer_stop(s_retry_timer);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        /* 留一個空的 ssid（不是刪掉）：重開機後也不會退回 menuconfig 的預設網路 */
        nvs_set_str(h, "ssid", "");
        nvs_erase_key(h, "pass");
        nvs_commit(h);
        nvs_close(h);
    }
    const wifi_state_t st = s_state;
    ESP_LOGI(TAG, "forgot network %s", s_ssid);
    portENTER_CRITICAL(&s_lock);
    s_ssid[0] = '\0';
    s_pass[0] = '\0';
    s_has_creds = false;
    s_user_attempt = false;
    s_save_on_connect = false;
    s_switching = false;
    portEXIT_CRITICAL(&s_lock);
    s_fails = 0;
    s_reason = 0;
    s_state = WIFI_NOT_CONFIGURED;
    if (st == WIFI_CONNECTED || st == WIFI_CONNECTING) esp_wifi_disconnect();
}

void wifi_set_paused(bool paused)
{
    s_paused = paused;
    if (!paused && s_has_creds && s_state == WIFI_FAILED && !s_user_attempt) {
        s_fails = 0;
        connect_now();
    }
}
