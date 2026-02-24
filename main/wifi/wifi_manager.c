#include "wifi_manager.h"
#include "mimi_config.h"

#include <string.h>
#include <inttypes.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "nvs.h"

static const char *TAG = "wifi";

static EventGroupHandle_t s_wifi_event_group;
static int s_retry_count = 0;
static volatile bool s_stop_retry = false;
static char s_ip_str[16] = "0.0.0.0";
static bool s_connected = false;

static const char *wifi_reason_to_str(wifi_err_reason_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE: return "AUTH_EXPIRE";
    case WIFI_REASON_AUTH_FAIL: return "AUTH_FAIL";
    case WIFI_REASON_ASSOC_EXPIRE: return "ASSOC_EXPIRE";
    case WIFI_REASON_ASSOC_FAIL: return "ASSOC_FAIL";
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "HANDSHAKE_TIMEOUT";
    case WIFI_REASON_NO_AP_FOUND: return "NO_AP_FOUND";
    case WIFI_REASON_BEACON_TIMEOUT: return "BEACON_TIMEOUT";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "4WAY_HANDSHAKE_TIMEOUT";
    case WIFI_REASON_MIC_FAILURE: return "MIC_FAILURE";
    case WIFI_REASON_CONNECTION_FAIL: return "CONNECTION_FAIL";
    default: return "UNKNOWN";
    }
}

static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connected = false;
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        if (disc) {
            ESP_LOGW(TAG, "Disconnected (reason=%d:%s)", disc->reason, wifi_reason_to_str(disc->reason));
        }
        if (s_stop_retry) {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        } else if (s_retry_count < MIMI_WIFI_MAX_RETRY) {
            /* Exponential backoff: 1s, 2s, 4s, 8s, ... capped at 30s */
            uint32_t delay_ms = MIMI_WIFI_RETRY_BASE_MS << s_retry_count;
            if (delay_ms > MIMI_WIFI_RETRY_MAX_MS) {
                delay_ms = MIMI_WIFI_RETRY_MAX_MS;
            }
            ESP_LOGW(TAG, "Disconnected, retry %d/%d in %" PRIu32 "ms",
                     s_retry_count + 1, MIMI_WIFI_MAX_RETRY, delay_ms);
            vTaskDelay(pdMS_TO_TICKS(delay_ms));
            esp_wifi_connect();
            s_retry_count++;
        } else {
            ESP_LOGE(TAG, "Failed to connect after %d retries", MIMI_WIFI_MAX_RETRY);
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Connected! IP: %s", s_ip_str);
        s_retry_count = 0;
        s_connected = true;

        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

esp_err_t wifi_manager_init(void)
{
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    ESP_LOGI(TAG, "WiFi manager initialized");
    return ESP_OK;
}

/* Build-time network list (filtered to non-empty entries at startup) */
static const struct { const char *ssid; const char *pass; } s_build_networks[] = {
    {MIMI_SECRET_WIFI_SSID,  MIMI_SECRET_WIFI_PASS},
    {MIMI_SECRET_WIFI_SSID2, MIMI_SECRET_WIFI_PASS2},
    {MIMI_SECRET_WIFI_SSID3, MIMI_SECRET_WIFI_PASS3},
    {MIMI_SECRET_WIFI_SSID4, MIMI_SECRET_WIFI_PASS4},
};

esp_err_t wifi_manager_start(void)
{
    typedef struct { char ssid[32]; char pass[64]; } wifi_cred_t;
    wifi_cred_t nets[MIMI_WIFI_MAX_NETWORKS];
    int net_count = 0;

    /* NVS networks take highest priority */
    nvs_handle_t nvs;
    if (nvs_open(MIMI_NVS_WIFI, NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t count = 0;
        if (nvs_get_u8(nvs, MIMI_NVS_KEY_NET_COUNT, &count) == ESP_OK && count > 0) {
            for (uint8_t i = 0; i < count && net_count < MIMI_WIFI_MAX_NETWORKS; i++) {
                char key[12];
                snprintf(key, sizeof(key), "ssid_%d", i);
                size_t len = sizeof(nets[net_count].ssid);
                if (nvs_get_str(nvs, key, nets[net_count].ssid, &len) == ESP_OK
                        && nets[net_count].ssid[0] != '\0') {
                    snprintf(key, sizeof(key), "pass_%d", i);
                    len = sizeof(nets[net_count].pass);
                    nets[net_count].pass[0] = '\0';
                    nvs_get_str(nvs, key, nets[net_count].pass, &len);
                    net_count++;
                }
            }
        } else {
            /* Backward compat: single ssid/password keys */
            size_t len = sizeof(nets[0].ssid);
            if (nvs_get_str(nvs, MIMI_NVS_KEY_SSID, nets[0].ssid, &len) == ESP_OK
                    && nets[0].ssid[0] != '\0') {
                len = sizeof(nets[0].pass);
                nets[0].pass[0] = '\0';
                nvs_get_str(nvs, MIMI_NVS_KEY_PASS, nets[0].pass, &len);
                net_count = 1;
            }
        }
        nvs_close(nvs);
    }

    /* Append non-empty build-time networks */
    for (int i = 0; i < (int)(sizeof(s_build_networks) / sizeof(s_build_networks[0]))
                    && net_count < MIMI_WIFI_MAX_NETWORKS; i++) {
        if (s_build_networks[i].ssid[0] != '\0') {
            strncpy(nets[net_count].ssid, s_build_networks[i].ssid,
                    sizeof(nets[net_count].ssid) - 1);
            nets[net_count].ssid[sizeof(nets[net_count].ssid) - 1] = '\0';
            strncpy(nets[net_count].pass, s_build_networks[i].pass,
                    sizeof(nets[net_count].pass) - 1);
            nets[net_count].pass[sizeof(nets[net_count].pass) - 1] = '\0';
            net_count++;
        }
    }

    if (net_count == 0) {
        ESP_LOGW(TAG, "No WiFi credentials. Use CLI: set_wifi <SSID> <PASS>");
        return ESP_ERR_NOT_FOUND;
    }

    bool wifi_started = false;

    for (int i = 0; i < net_count; i++) {
        /* Stop any retries left over from the previous network.
         * 200 ms gives the WiFi event task time to finish any in-flight
         * DISCONNECTED handler before we reconfigure the interface. */
        if (i > 0) {
            s_stop_retry = true;
            vTaskDelay(pdMS_TO_TICKS(200));
            s_stop_retry = false;
        }

        s_retry_count = 0;
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

        wifi_config_t wifi_cfg = {0};
        strncpy((char *)wifi_cfg.sta.ssid,     nets[i].ssid, sizeof(wifi_cfg.sta.ssid) - 1);
        strncpy((char *)wifi_cfg.sta.password, nets[i].pass, sizeof(wifi_cfg.sta.password) - 1);

        ESP_LOGI(TAG, "Trying network %d/%d: SSID=%s", i + 1, net_count, nets[i].ssid);
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));

        if (!wifi_started) {
            ESP_ERROR_CHECK(esp_wifi_start()); /* triggers STA_START → esp_wifi_connect() */
            wifi_started = true;
        } else {
            esp_wifi_connect();
        }

        EventBits_t bits = xEventGroupWaitBits(
            s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdFALSE, pdFALSE, pdMS_TO_TICKS(MIMI_WIFI_NETWORK_TIMEOUT_MS));

        if (bits & WIFI_CONNECTED_BIT) {
            return ESP_OK;
        }

        if (i + 1 < net_count) {
            ESP_LOGW(TAG, "Network %d (%s) failed, trying next...", i + 1, nets[i].ssid);
        }
    }

    s_stop_retry = true; /* suppress any further background retries */
    ESP_LOGE(TAG, "All %d WiFi network(s) failed", net_count);
    xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
    return ESP_FAIL;
}

esp_err_t wifi_manager_wait_connected(uint32_t timeout_ms)
{
    TickType_t ticks = (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE, pdFALSE, ticks);

    if (bits & WIFI_CONNECTED_BIT) {
        return ESP_OK;
    }
    return ESP_ERR_TIMEOUT;
}

bool wifi_manager_is_connected(void)
{
    return s_connected;
}

const char *wifi_manager_get_ip(void)
{
    return s_ip_str;
}

esp_err_t wifi_manager_set_credentials(const char *ssid, const char *password)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(MIMI_NVS_WIFI, NVS_READWRITE, &nvs));
    ESP_ERROR_CHECK(nvs_set_str(nvs, "ssid_0", ssid));
    ESP_ERROR_CHECK(nvs_set_str(nvs, "pass_0", password));
    ESP_ERROR_CHECK(nvs_set_u8(nvs, MIMI_NVS_KEY_NET_COUNT, 1));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);
    ESP_LOGI(TAG, "WiFi credentials saved for SSID: %s", ssid);
    return ESP_OK;
}

esp_err_t wifi_manager_add_network(const char *ssid, const char *password)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(MIMI_NVS_WIFI, NVS_READWRITE, &nvs));

    uint8_t count = 0;
    nvs_get_u8(nvs, MIMI_NVS_KEY_NET_COUNT, &count); /* ignore error – key may not exist */

    if (count >= MIMI_WIFI_MAX_NETWORKS) {
        nvs_close(nvs);
        ESP_LOGE(TAG, "Cannot add network: limit of %d reached", MIMI_WIFI_MAX_NETWORKS);
        return ESP_ERR_NO_MEM;
    }

    char key[12];
    snprintf(key, sizeof(key), "ssid_%d", count);
    ESP_ERROR_CHECK(nvs_set_str(nvs, key, ssid));
    snprintf(key, sizeof(key), "pass_%d", count);
    ESP_ERROR_CHECK(nvs_set_str(nvs, key, password));
    count++;
    ESP_ERROR_CHECK(nvs_set_u8(nvs, MIMI_NVS_KEY_NET_COUNT, count));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);

    ESP_LOGI(TAG, "Network %d added: SSID=%s", count, ssid);
    return ESP_OK;
}

esp_err_t wifi_manager_remove_network(int index)
{
    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open(MIMI_NVS_WIFI, NVS_READWRITE, &nvs));

    uint8_t count = 0;
    if (nvs_get_u8(nvs, MIMI_NVS_KEY_NET_COUNT, &count) != ESP_OK || index < 0 || index >= count) {
        nvs_close(nvs);
        return ESP_ERR_NOT_FOUND;
    }

    /* Shift all entries above index down by one */
    for (int i = index; i < count - 1; i++) {
        char src_key[12], dst_key[12];
        char buf[65]; /* 64 chars max + NUL */
        size_t len;

        snprintf(src_key, sizeof(src_key), "ssid_%d", i + 1);
        snprintf(dst_key, sizeof(dst_key), "ssid_%d", i);
        len = sizeof(buf);
        buf[0] = '\0';
        nvs_get_str(nvs, src_key, buf, &len);
        nvs_set_str(nvs, dst_key, buf);

        snprintf(src_key, sizeof(src_key), "pass_%d", i + 1);
        snprintf(dst_key, sizeof(dst_key), "pass_%d", i);
        len = sizeof(buf);
        buf[0] = '\0';
        nvs_get_str(nvs, src_key, buf, &len);
        nvs_set_str(nvs, dst_key, buf);
    }

    /* Erase the now-duplicate last slot */
    char key[12];
    snprintf(key, sizeof(key), "ssid_%d", count - 1);
    nvs_erase_key(nvs, key);
    snprintf(key, sizeof(key), "pass_%d", count - 1);
    nvs_erase_key(nvs, key);

    count--;
    ESP_ERROR_CHECK(nvs_set_u8(nvs, MIMI_NVS_KEY_NET_COUNT, count));
    ESP_ERROR_CHECK(nvs_commit(nvs));
    nvs_close(nvs);

    ESP_LOGI(TAG, "Network %d removed (%d remaining)", index, count);
    return ESP_OK;
}

int wifi_manager_get_network_count(void)
{
    nvs_handle_t nvs;
    if (nvs_open(MIMI_NVS_WIFI, NVS_READONLY, &nvs) != ESP_OK) {
        return 0;
    }
    uint8_t count = 0;
    nvs_get_u8(nvs, MIMI_NVS_KEY_NET_COUNT, &count);
    nvs_close(nvs);
    return (int)count;
}

esp_err_t wifi_manager_get_network(int index,
                                   char *ssid, size_t ssid_len,
                                   char *pass, size_t pass_len)
{
    nvs_handle_t nvs;
    if (nvs_open(MIMI_NVS_WIFI, NVS_READONLY, &nvs) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t count = 0;
    nvs_get_u8(nvs, MIMI_NVS_KEY_NET_COUNT, &count);
    if (index < 0 || index >= count) {
        nvs_close(nvs);
        return ESP_ERR_NOT_FOUND;
    }

    char key[12];
    esp_err_t err = ESP_OK;

    if (ssid && ssid_len > 0) {
        snprintf(key, sizeof(key), "ssid_%d", index);
        err = nvs_get_str(nvs, key, ssid, &ssid_len);
    }
    if (err == ESP_OK && pass && pass_len > 0) {
        snprintf(key, sizeof(key), "pass_%d", index);
        nvs_get_str(nvs, key, pass, &pass_len);
    }

    nvs_close(nvs);
    return err;
}

EventGroupHandle_t wifi_manager_get_event_group(void)
{
    return s_wifi_event_group;
}

void wifi_manager_scan_and_print(void)
{
    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
    };

    ESP_LOGI(TAG, "Scanning nearby APs...");

    /* Pause auto-connect to allow scan */
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));

    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true /* block */);
    if (err == ESP_ERR_WIFI_STATE) {
        /* Try a quick stop/start cycle and scan again */
        esp_wifi_stop();
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_wifi_start();
        vTaskDelay(pdMS_TO_TICKS(200));
        err = esp_wifi_scan_start(&scan_cfg, true /* block */);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Scan failed: %s", esp_err_to_name(err));
        esp_wifi_connect();
        return;
    }

    uint16_t ap_count = 0;
    esp_wifi_scan_get_ap_num(&ap_count);
    if (ap_count == 0) {
        ESP_LOGW(TAG, "No APs found");
        esp_wifi_connect();
        return;
    }

    wifi_ap_record_t *ap_list = calloc(ap_count, sizeof(wifi_ap_record_t));
    if (!ap_list) {
        ESP_LOGE(TAG, "Out of memory for AP list");
        return;
    }

    uint16_t ap_max = ap_count;
    if (esp_wifi_scan_get_ap_records(&ap_max, ap_list) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get AP records");
        free(ap_list);
        esp_wifi_connect();
        return;
    }

    ESP_LOGI(TAG, "Found %u APs:", ap_max);
    for (uint16_t i = 0; i < ap_max; i++) {
        const wifi_ap_record_t *ap = &ap_list[i];
        ESP_LOGI(TAG, "  [%u] SSID=%s RSSI=%d CH=%d Auth=%d",
                 i + 1, (const char *)ap->ssid, ap->rssi, ap->primary, ap->authmode);
    }

    free(ap_list);
    esp_wifi_connect();
}
