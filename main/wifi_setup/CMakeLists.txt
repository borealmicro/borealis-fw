idf_component_register(SRCS "wifi_setup.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES wifi_provisioning esp_wifi esp_netif esp_event esp_timer nvs_flash
                                     borealis_ctrl status_display)
