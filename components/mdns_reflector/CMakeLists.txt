set(srcs "")
if(CONFIG_NBP_MDNS_REFLECTOR)
    list(APPEND srcs "mdns_reflector.cpp" "mdnsr_core.cpp")
endif()

# Gate off: INTERFACE library, main REQUIREs it unconditionally.
idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS
        "."
        "../../include"
    REQUIRES
        esp_http_server
        esp_netif
        esp_timer
        lwip
        mdns
        nvs_flash
        log
)
