#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register UPnP Device Description, SCPD XML & SOAP control endpoints on httpd */
esp_err_t vocat_upnp_register_http(httpd_handle_t server);

/* Start SSDP UDP multicast (239.255.255.250:1900) discovery & periodic NOTIFY */
esp_err_t vocat_upnp_start_ssdp(void);

#ifdef __cplusplus
}
#endif
