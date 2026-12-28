idf_component_register(
    SRCS
        "main.c"
        "hal_esp_vocat.c"
        "vocat_config.c"
        "vocat_diag.c"
        "vocat_net.c"
        "vocat_display.c"
        "vocat_qr.c"
        "vocat_audio.c"
        "vocat_wakeword.c"
        "vocat_battery.c"
        "vocat_time.c"
        "vocat_realtime.c"
        "vocat_upnp.c"
        "vocat_web.c"
    INCLUDE_DIRS "." "third_party" "../../hal/include"
    REQUIRES
        esp_vocat
        esp-sr
        esp_websocket_client
        mdns
        nvs_flash
        esp_wifi
        esp_eth
        esp_netif
        esp_event
        esp_http_server
        esp_http_client
        esp-tls
        json
        mbedtls
        spiffs
        esp_lcd
        esp_lcd_touch
        esp_driver_touch_sens
        esp_timer
        lwip
)

# Use direct ST77916 + CST816S BSP APIs with our PSRAM 360x360 renderer & stb_image presenter.
target_compile_definitions(${COMPONENT_LIB} PRIVATE BSP_CONFIG_NO_GRAPHIC_LIB=1)
