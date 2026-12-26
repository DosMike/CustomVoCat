#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VOCAT_NET_OFFLINE = 0,
    VOCAT_NET_AP_SETUP,   /* Captive Portal SoftAP active (192.168.4.1) */
    VOCAT_NET_CONNECTING,
    VOCAT_NET_CONNECTED,  /* Wi-Fi STA or QEMU OpenETH has IP */
} vocat_net_state_t;

bool              vocat_net_is_qemu(void);
esp_err_t         vocat_net_init(void);
vocat_net_state_t vocat_net_get_state(void);
void              vocat_net_get_ip(char *buf, size_t len);
void              vocat_net_get_ssid(char *buf, size_t len);
int               vocat_net_get_rssi(void);
bool              vocat_net_is_ap_active(void);
bool              vocat_net_wait_connected(uint32_t timeout_ms);

/* After confirmed Wi-Fi STA connection, shut down SoftAP & Captive DNS asynchronously
 * so VoCat runs purely in WIFI_MODE_STA (Web UI + MCP reachable on the configured Wi-Fi). */
void              vocat_net_finish_ap_handoff_async(uint32_t delay_ms);

/* Clear saved Wi-Fi credentials and return to VoCat-Setup SoftAP Captive Portal */
esp_err_t         vocat_net_reset_wifi_to_ap(void);

typedef struct {
    bool     ok;
    bool     simulated;
    uint8_t  reason_code;
    int      rssi;
    char     ip[32];
    char     message[96];
} vocat_wifi_test_result_t;

/* Scans nearby Wi-Fi networks and writes JSON array into dst */
esp_err_t         vocat_net_scan_json(char *dst, size_t max_len);

/* Live-tests Wi-Fi credentials (keeps SoftAP alive, rolls back STA on failure) */
esp_err_t         vocat_net_test_wifi(const char *ssid, const char *pass,
                                      uint32_t timeout_ms, vocat_wifi_test_result_t *out);

#ifdef __cplusplus
}
#endif
