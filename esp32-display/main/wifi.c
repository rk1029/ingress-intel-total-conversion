#include "wifi.h"

#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "mdns.h"
#include "sdkconfig.h"

static const char *TAG = "wifi";

static volatile wifi_state_t s_state = WIFI_NOT_CONFIGURED;
static char s_ip[16];

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        /* 斷線（或密碼錯、找不到 AP）就一直重試；驅動自己會隔一段時間再掃描 */
        s_state = WIFI_CONNECTING;
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_state = WIFI_CONNECTED;
        ESP_LOGI(TAG, "connected, IP %s", s_ip);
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

    if (strlen(CONFIG_IITC_WIFI_SSID) == 0) {
        ESP_LOGW(TAG, "no Wi-Fi SSID set: run idf.py menuconfig -> IITC display");
        s_state = WIFI_NOT_CONFIGURED;
        return;
    }

    wifi_config_t wc = {0};
    strncpy((char *)wc.sta.ssid, CONFIG_IITC_WIFI_SSID, sizeof(wc.sta.ssid));
    strncpy((char *)wc.sta.password, CONFIG_IITC_WIFI_PASSWORD, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = strlen(CONFIG_IITC_WIFI_PASSWORD) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    /* 省電模式會讓 HTTP 收資料變慢好幾倍；這塊板子插電用，不省 */
    esp_wifi_set_ps(WIFI_PS_NONE);
    s_state = WIFI_CONNECTING;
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
