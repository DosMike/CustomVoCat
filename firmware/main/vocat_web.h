#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Start unified HTTP server (Web Config UI, REST APIs, MCP /mcp, UPnP AV /upnp/) */
esp_err_t vocat_web_start(void);

#ifdef __cplusplus
}
#endif
