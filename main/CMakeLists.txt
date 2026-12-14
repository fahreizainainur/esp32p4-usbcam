idf_component_register(
    SRCS "test_usbcam_main.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_timer
        esp_http_server
        esp_wifi
        esp_wifi_remote
        esp_hosted
        esp_netif
        esp_event
        nvs_flash
        log
        freertos
        usb_host_uvc
)
