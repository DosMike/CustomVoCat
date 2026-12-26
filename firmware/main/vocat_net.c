#include "vocat_net.h"
#include "vocat_config.h"
#include "vocat_diag.h"
#include "vocat_display.h"

#include <stdio.h>
#include <string.h>

#include "esp_eth.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "mdns.h"

static const char *TAG = "vocat_net";

/* QEMU ESP32-S3 writes ASCII "QEMU" (0x51454D55) to APB_CTRL + 0x3F8 */
#define QEMU_ORIGIN_REG_ADDR 0x600263F8U
#define QEMU_ORIGIN_MAGIC    0x51454D55U

#define NET_CONNECTED_BIT BIT0
#define NET_FAILED_BIT    BIT1
#define NET_TEST_OK_BIT   BIT2
#define NET_TEST_FAIL_BIT BIT3

static EventGroupHandle_t s_net_eg = NULL;
static SemaphoreHandle_t  s_test_mux = NULL;
static vocat_net_state_t  s_state = VOCAT_NET_OFFLINE;
static char               s_ip_str[32] = "0.0.0.0";
static int                s_retry_cnt = 0;
static bool               s_ap_running = false;
static bool               s_sntp_started = false;
static bool               s_mdns_started = false;
static volatile bool      s_testing_wifi = false;
static volatile uint8_t   s_test_last_reason = 0;

bool vocat_net_is_qemu(void)
{
    volatile uint32_t *reg = (volatile uint32_t *)QEMU_ORIGIN_REG_ADDR;
    return (*reg == QEMU_ORIGIN_MAGIC);
}

static void start_mdns_and_sntp(void)
{
    if (!s_mdns_started) {
        vocat_config_t *cfg = malloc(sizeof(vocat_config_t));
        if (cfg) vocat_config_get(cfg);
        if (mdns_init() == ESP_OK) {
            mdns_hostname_set("vocat");
            mdns_instance_name_set((cfg && cfg->device_name[0]) ? cfg->device_name : "CustomVoCat");
            mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
            s_mdns_started = true;
            ESP_LOGI(TAG, "mDNS started: http://vocat.local/");
        }
        free(cfg);
    }
    if (!s_sntp_started) {
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "pool.ntp.org");
        esp_sntp_init();
        s_sntp_started = true;
    }
}

/* Minimal Captive Portal DNS responder (replies 192.168.4.1 to all A queries while in AP mode) */
static void captive_dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[256];
    while (s_ap_running) {
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&src, &slen);
        if (len < 12) continue;

        /* Flip QR=1 (response), AA=1, ANCOUNT=1 */
        buf[2] = 0x84;
        buf[3] = 0x00;
        buf[6] = 0x00;
        buf[7] = 0x01;
        /* Append compressed pointer answer: 0xC00C -> A IN TTL=60 IP=192.168.4.1 */
        const uint8_t ans[16] = {
            0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x3C, 0x00, 0x04,
            192, 168, 4, 1
        };
        memcpy(buf + len, ans, sizeof(ans));
        sendto(sock, buf, len + sizeof(ans), 0, (struct sockaddr *)&src, slen);
    }
    close(sock);
    vTaskDelete(NULL);
}

static void start_softap_portal(void)
{
    if (s_ap_running) return;
    s_ap_running = true;
    s_state = VOCAT_NET_AP_SETUP;
    strlcpy(s_ip_str, "192.168.4.1", sizeof(s_ip_str));

    wifi_config_t ap_cfg = {0};
    strlcpy((char *)ap_cfg.ap.ssid, "VoCat-Setup", sizeof(ap_cfg.ap.ssid));
    ap_cfg.ap.ssid_len = strlen("VoCat-Setup");
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.channel = 1;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    xTaskCreate(captive_dns_task, "captive_dns", 3072, NULL, 3, NULL);
    vocat_display_set_mood(VOCAT_UI_AP_SETUP, "SSID: VoCat-Setup");
    ESP_LOGW(TAG, "Captive Portal SoftAP started: SSID='VoCat-Setup' -> http://192.168.4.1/");
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    if (id == IP_EVENT_STA_GOT_IP || id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        bool was_ap = (s_state == VOCAT_NET_AP_SETUP);
        s_state = VOCAT_NET_CONNECTED;
        s_retry_cnt = 0;
        if (was_ap) {
            vocat_display_set_mood(VOCAT_UI_IDLE, "");
        }
        vocat_diag_clear_error("WIFI");
        {
            char lmsg[96];
            snprintf(lmsg, sizeof(lmsg), "Netzwerk verbunden (IP %s)", s_ip_str);
            vocat_diag_log(VOCAT_DIAG_INFO, "WIFI", "GOT_IP", lmsg);
        }
        ESP_LOGI(TAG, "Network connected! IP: %s", s_ip_str);
        start_mdns_and_sntp();
        xEventGroupSetBits(s_net_eg, NET_CONNECTED_BIT | (s_testing_wifi ? NET_TEST_OK_BIT : 0));
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    if (id == WIFI_EVENT_STA_START) {
        if (s_testing_wifi) return;
        vocat_config_t *cfg = malloc(sizeof(vocat_config_t));
        if (cfg) {
            vocat_config_get(cfg);
            if (cfg->wifi_ssid[0]) {
                s_state = VOCAT_NET_CONNECTING;
                esp_wifi_connect();
            }
            free(cfg);
        }
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)data;
        uint8_t reason = disc ? disc->reason : 0;
        if (s_testing_wifi) {
            /* Ignore our own intentional disconnect during setup */
            if (reason == WIFI_REASON_ASSOC_LEAVE) return;
            s_test_last_reason = reason;
            ESP_LOGW(TAG, "Wi-Fi test disconnected (reason=%u)", (unsigned)reason);
            xEventGroupSetBits(s_net_eg, NET_TEST_FAIL_BIT);
            return;
        }
        if (s_retry_cnt < 5) {
            s_retry_cnt++;
            s_state = VOCAT_NET_CONNECTING;
            ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u), retrying (%d/5)...", (unsigned)reason, s_retry_cnt);
            esp_wifi_connect();
        } else {
            char wmsg[140];
            const char *why = (reason == WIFI_REASON_AUTH_FAIL || reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                               reason == WIFI_REASON_HANDSHAKE_TIMEOUT || reason == WIFI_REASON_MIC_FAILURE)
                              ? "Passwort falsch / Auth-Fehler"
                              : (reason == WIFI_REASON_NO_AP_FOUND ? "WLAN nicht gefunden" : "Verbindung getrennt");
            snprintf(wmsg, sizeof(wmsg), "WLAN fehlgeschlagen (%s, Code %u) -> Setup-AP VoCat-Setup aktiv.",
                     why, (unsigned)reason);
            vocat_diag_report_error("WIFI", "WIFI_FAILED", "WLAN FEHLER", wmsg, false, 0);
            ESP_LOGW(TAG, "Wi-Fi failed after 5 retries -> starting Captive Portal SoftAP");
            xEventGroupSetBits(s_net_eg, NET_FAILED_BIT);
            start_softap_portal();
        }
    }
}

static esp_err_t init_qemu_openeth(void)
{
#if CONFIG_ETH_USE_OPENETH
    ESP_LOGI(TAG, "QEMU detected! Initializing OpenCores Ethernet (open_eth)...");
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *eth_netif = esp_netif_new(&netif_cfg);

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.autonego_timeout_ms = 100;

    esp_eth_mac_t *mac = esp_eth_mac_new_openeth(&mac_cfg);
    esp_eth_phy_t *phy = esp_eth_phy_new_dp83848(&phy_cfg);
    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);

    esp_eth_handle_t eth_handle = NULL;
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_cfg, &eth_handle));
    ESP_ERROR_CHECK(esp_netif_attach(eth_netif, esp_eth_new_netif_glue(eth_handle)));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &on_ip_event, NULL));
    s_state = VOCAT_NET_CONNECTING;
    ESP_ERROR_CHECK(esp_eth_start(eth_handle));
    return ESP_OK;
#else
    ESP_LOGW(TAG, "QEMU detected, but CONFIG_ETH_USE_OPENETH is disabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t vocat_net_init(void)
{
    s_net_eg = xEventGroupCreate();
    s_test_mux = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    if (vocat_net_is_qemu()) {
        return init_qemu_openeth();
    }

    /* Real ESP-VoCat Hardware: Wi-Fi STA with SoftAP Captive Portal fallback */
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &on_ip_event, NULL));

    vocat_config_t cfg;
    vocat_config_get(&cfg);

    if (cfg.wifi_ssid[0] == '\0') {
        ESP_LOGW(TAG, "No Wi-Fi SSID configured -> launching Captive Portal");
        start_softap_portal();
        return ESP_OK;
    }

    wifi_config_t sta_cfg = {0};
    strlcpy((char *)sta_cfg.sta.ssid, cfg.wifi_ssid, sizeof(sta_cfg.sta.ssid));
    strlcpy((char *)sta_cfg.sta.password, cfg.wifi_pass, sizeof(sta_cfg.sta.password));
    sta_cfg.sta.threshold.authmode = cfg.wifi_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    return ESP_OK;
}

vocat_net_state_t vocat_net_get_state(void)
{
    return s_state;
}

void vocat_net_get_ip(char *buf, size_t len)
{
    if (buf && len > 0) {
        strlcpy(buf, s_ip_str, len);
    }
}

void vocat_net_get_ssid(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    buf[0] = '\0';
    if (vocat_net_is_qemu()) {
        vocat_config_t cfg;
        vocat_config_get(&cfg);
        strlcpy(buf, cfg.wifi_ssid[0] ? cfg.wifi_ssid : "QEMU-OpenETH", len);
        return;
    }
    if (s_state == VOCAT_NET_CONNECTED) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK && ap.ssid[0]) {
            strlcpy(buf, (const char *)ap.ssid, len);
            return;
        }
    }
    if (s_state == VOCAT_NET_AP_SETUP) {
        strlcpy(buf, "VoCat-Setup (AP)", len);
        return;
    }
    vocat_config_t cfg;
    vocat_config_get(&cfg);
    strlcpy(buf, cfg.wifi_ssid, len);
}

bool vocat_net_is_ap_active(void)
{
    return s_ap_running;
}

static void sta_handoff_task(void *arg)
{
    uint32_t delay_ms = (uint32_t)(uintptr_t)arg;
    if (delay_ms > 0) {
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
    if (!vocat_net_is_qemu() && s_state == VOCAT_NET_CONNECTED) {
        if (s_ap_running) {
            s_ap_running = false;
            vTaskDelay(pdMS_TO_TICKS(600)); /* Let captive_dns_task exit cleanly */
        }
        wifi_mode_t mode = WIFI_MODE_STA;
        if (esp_wifi_get_mode(&mode) == ESP_OK && mode != WIFI_MODE_STA) {
            ESP_LOGI(TAG, "Switching Wi-Fi completely to WIFI_MODE_STA (shutting down VoCat-Setup AP)...");
            esp_wifi_set_mode(WIFI_MODE_STA);
        }
        start_mdns_and_sntp();
        vocat_display_set_mood(VOCAT_UI_IDLE, "");
        char lmsg[128];
        snprintf(lmsg, sizeof(lmsg), "Setup-AP beendet — VoCat & Web-UI laufen jetzt im WLAN unter http://%s/", s_ip_str);
        vocat_diag_log(VOCAT_DIAG_INFO, "WIFI", "STA_ONLY", lmsg);
        ESP_LOGI(TAG, "%s", lmsg);
    }
    vTaskDelete(NULL);
}

void vocat_net_finish_ap_handoff_async(uint32_t delay_ms)
{
    if (vocat_net_is_qemu()) return;
    xTaskCreate(sta_handoff_task, "sta_handoff", 3072, (void *)(uintptr_t)delay_ms, 4, NULL);
}

esp_err_t vocat_net_reset_wifi_to_ap(void)
{
    vocat_config_t *cfg = malloc(sizeof(vocat_config_t));
    if (!cfg) return ESP_ERR_NO_MEM;
    vocat_config_get(cfg);
    cfg->wifi_ssid[0] = '\0';
    cfg->wifi_pass[0] = '\0';
    vocat_config_save(cfg);
    free(cfg);

    vocat_diag_log(VOCAT_DIAG_WARN, "WIFI", "WIFI_RESET", "WLAN-Daten zurückgesetzt -> Setup-AP VoCat-Setup aktiv");
    if (vocat_net_is_qemu()) {
        s_state = VOCAT_NET_AP_SETUP;
        vocat_display_set_mood(VOCAT_UI_AP_SETUP, "SSID: VoCat-Setup");
        ESP_LOGW(TAG, "QEMU Wi-Fi reset -> displaying Captive Portal QR screen");
        return ESP_OK;
    }

    s_retry_cnt = 5;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(150));
    wifi_config_t empty_sta = {0};
    esp_wifi_set_config(WIFI_IF_STA, &empty_sta);
    s_ap_running = false;
    vTaskDelay(pdMS_TO_TICKS(150));
    start_softap_portal();
    return ESP_OK;
}

int vocat_net_get_rssi(void)
{
    if (vocat_net_is_qemu() || s_state != VOCAT_NET_CONNECTED) {
        return 0;
    }
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        return ap.rssi;
    }
    return 0;
}

bool vocat_net_wait_connected(uint32_t timeout_ms)
{
    if (!s_net_eg) return false;
    EventBits_t bits = xEventGroupWaitBits(s_net_eg, NET_CONNECTED_BIT, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    return (bits & NET_CONNECTED_BIT) != 0;
}

esp_err_t vocat_net_scan_json(char *dst, size_t max_len)
{
    if (!dst || max_len < 4) return ESP_ERR_INVALID_ARG;
    if (vocat_net_is_qemu()) {
        snprintf(dst, max_len, "[{\"ssid\":\"QEMU-OpenETH\",\"rssi\":-30,\"auth\":0}]");
        return ESP_OK;
    }

    wifi_scan_config_t scfg = { .show_hidden = false };
    if (esp_wifi_scan_start(&scfg, true) != ESP_OK) {
        snprintf(dst, max_len, "[]");
        return ESP_FAIL;
    }

    uint16_t count = 16;
    wifi_ap_record_t recs[16];
    esp_wifi_scan_get_ap_records(&count, recs);

    size_t pos = 0;
    pos += snprintf(dst + pos, max_len - pos, "[");
    for (uint16_t i = 0; i < count && pos + 80 < max_len; ++i) {
        pos += snprintf(dst + pos, max_len - pos,
                        "%s{\"ssid\":\"%.32s\",\"rssi\":%d,\"auth\":%d}",
                        i ? "," : "", (const char *)recs[i].ssid, recs[i].rssi, (int)recs[i].authmode);
    }
    snprintf(dst + pos, max_len - pos, "]");
    return ESP_OK;
}

static const char *wifi_reason_to_msg(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
        return "WLAN-Netzwerk (SSID) nicht gefunden";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AKMP_INVALID:
    case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:
        return "Falsches WLAN-Passwort (Authentifizierung fehlgeschlagen)";
    case 0:
        return "Verbindungs-Timeout (keine IP vom Router erhalten)";
    default:
        return "WLAN-Verbindung fehlgeschlagen";
    }
}

esp_err_t vocat_net_test_wifi(const char *ssid, const char *pass,
                              uint32_t timeout_ms, vocat_wifi_test_result_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));

    size_t ssid_len = ssid ? strlen(ssid) : 0;
    size_t pass_len = pass ? strlen(pass) : 0;

    if (ssid_len == 0 || ssid_len > 32) {
        snprintf(out->message, sizeof(out->message), "SSID fehlt oder zu lang (1-32 Zeichen)");
        return ESP_ERR_INVALID_ARG;
    }
    if (pass_len > 0 && (pass_len < 8 || pass_len > 63)) {
        snprintf(out->message, sizeof(out->message), "WPA2-Passwort muss leer (offen) oder 8-63 Zeichen lang sein");
        return ESP_ERR_INVALID_ARG;
    }

    if (vocat_net_is_qemu()) {
        out->ok = true;
        out->simulated = true;
        strlcpy(out->ip, s_ip_str, sizeof(out->ip));
        snprintf(out->message, sizeof(out->message),
                 "QEMU-Modus: Zugangsdaten-Format OK (echter WLAN-Test auf ESP32-S3)");
        return ESP_OK;
    }

    if (!s_test_mux || xSemaphoreTake(s_test_mux, pdMS_TO_TICKS(1000)) != pdTRUE) {
        snprintf(out->message, sizeof(out->message), "WLAN-Test laeuft bereits");
        return ESP_ERR_INVALID_STATE;
    }

    if (timeout_ms < 4000) timeout_ms = 4000;
    if (timeout_ms > 20000) timeout_ms = 20000;

    wifi_mode_t prev_mode = WIFI_MODE_STA;
    wifi_config_t prev_sta_cfg = {0};
    esp_wifi_get_mode(&prev_mode);
    esp_wifi_get_config(WIFI_IF_STA, &prev_sta_cfg);
    vocat_net_state_t prev_state = s_state;
    char prev_ip[32];
    strlcpy(prev_ip, s_ip_str, sizeof(prev_ip));

    /* Ensure STA interface is enabled without dropping SoftAP if in setup mode */
    if (prev_mode == WIFI_MODE_AP) {
        esp_wifi_set_mode(WIFI_MODE_APSTA);
    }

    /* Detach current STA cleanly before enabling test trap */
    s_testing_wifi = true;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));

    s_test_last_reason = 0;
    xEventGroupClearBits(s_net_eg, NET_TEST_OK_BIT | NET_TEST_FAIL_BIT);

    wifi_config_t cand_cfg = {0};
    strlcpy((char *)cand_cfg.sta.ssid, ssid, sizeof(cand_cfg.sta.ssid));
    if (pass_len > 0) {
        strlcpy((char *)cand_cfg.sta.password, pass, sizeof(cand_cfg.sta.password));
        cand_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        cand_cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }

    ESP_LOGI(TAG, "Testing Wi-Fi credentials for SSID='%s' (timeout=%lu ms)...",
             ssid, (unsigned long)timeout_ms);
    esp_err_t cerr = esp_wifi_set_config(WIFI_IF_STA, &cand_cfg);
    if (cerr == ESP_OK) {
        cerr = esp_wifi_connect();
    }

    EventBits_t bits = 0;
    if (cerr == ESP_OK) {
        bits = xEventGroupWaitBits(s_net_eg, NET_TEST_OK_BIT | NET_TEST_FAIL_BIT,
                                   pdTRUE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    }

    if ((bits & NET_TEST_OK_BIT) != 0) {
        out->ok = true;
        out->rssi = vocat_net_get_rssi();
        strlcpy(out->ip, s_ip_str, sizeof(out->ip));
        snprintf(out->message, sizeof(out->message), "Verbunden mit '%s'! IP: %s", ssid, out->ip);
        s_testing_wifi = false;
        xSemaphoreGive(s_test_mux);
        return ESP_OK;
    }

    /* Failed -> Safe Rollback to previous STA config / AP portal */
    uint8_t reason = s_test_last_reason;
    out->ok = false;
    out->reason_code = reason;
    if (reason != 0 && strcmp(wifi_reason_to_msg(reason), "WLAN-Verbindung fehlgeschlagen") == 0) {
        snprintf(out->message, sizeof(out->message), "WLAN-Verbindung fehlgeschlagen (Code %u)", (unsigned)reason);
    } else {
        snprintf(out->message, sizeof(out->message), "%s", wifi_reason_to_msg(reason));
    }
    ESP_LOGW(TAG, "Wi-Fi test failed for '%s': %s (reason=%u) -> rolling back",
             ssid, out->message, (unsigned)reason);

    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_wifi_set_config(WIFI_IF_STA, &prev_sta_cfg);
    if (prev_mode == WIFI_MODE_AP) {
        esp_wifi_set_mode(prev_mode);
    }
    s_state = prev_state;
    strlcpy(s_ip_str, prev_ip, sizeof(s_ip_str));
    s_testing_wifi = false;
    if (prev_sta_cfg.sta.ssid[0] != '\0') {
        s_retry_cnt = 0;
        esp_wifi_connect();
    }

    xSemaphoreGive(s_test_mux);
    return ESP_FAIL;
}
