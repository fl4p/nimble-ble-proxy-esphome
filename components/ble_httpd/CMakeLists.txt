set(srcs "")
set(priv_inc "")
if(CONFIG_NBP_BLE_HTTPD)
    list(APPEND srcs "ble_httpd.cpp" "dash_auth.cpp" "dash_sm_hook.c")
    # dash_sm_hook.c needs struct ble_l2cap_chan (NimBLE host private).
    list(APPEND priv_inc "${IDF_PATH}/components/bt/host/nimble/nimble/nimble/host/src")
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS
        "."
        "../../include"
    PRIV_INCLUDE_DIRS ${priv_inc}
    REQUIRES
        api_server
        ble_backend
        ble_clone
        bt
        log
        freertos
    PRIV_REQUIRES
        esp_http_server
        esp_timer
        nvs_flash
)

# Pull NimBLE-CPP headers in via the same dep ble_backend uses.
# Only do this when the component has SRCS — with an empty source list
# IDF makes COMPONENT_LIB an INTERFACE library, which rejects PUBLIC.
if(CONFIG_NBP_BLE_HTTPD)
    idf_component_get_property(nimble_lib h2zero__esp-nimble-cpp COMPONENT_LIB)
    if(nimble_lib)
        target_link_libraries(${COMPONENT_LIB} PUBLIC ${nimble_lib})
    endif()

    # Dashboard pairing gate (dash_sm_hook.c): every SM channel's rx goes
    # through the gate, and central-side pairing starts are serialised
    # against it. --wrap only rewrites references between object files, so
    # check_sm_wrap.py reads the map's cross-reference table after the link
    # and fails the build (deleting the ELF) unless ble_hs_conn.c and
    # NimBLE-CPP reach the wrappers and nothing else calls the real ones.
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=ble_sm_create_chan"
        "-Wl,--wrap=ble_gap_security_initiate"
        "-Wl,--wrap=ble_gap_pair_initiate")
    # Keep the wrappers in the link even though only the rewritten NimBLE
    # references point at them.
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,-u,__wrap_ble_sm_create_chan")

    idf_build_get_property(_nbp_py PYTHON)
    set_property(GLOBAL PROPERTY NBP_SM_WRAP_PYTHON "${_nbp_py}")
    set_property(GLOBAL PROPERTY NBP_SM_WRAP_SCRIPT
                 "${CMAKE_CURRENT_LIST_DIR}/check_sm_wrap.py")
    function(nbp_ble_httpd_wrap_check)
        get_property(python GLOBAL PROPERTY NBP_SM_WRAP_PYTHON)
        get_property(script GLOBAL PROPERTY NBP_SM_WRAP_SCRIPT)
        set(elf "${CMAKE_PROJECT_NAME}.elf")
        if(NOT TARGET ${elf})
            message(FATAL_ERROR "ble_httpd: ELF target ${elf} not found for the wrap check")
        endif()
        add_custom_command(TARGET ${elf} POST_BUILD
            COMMAND ${python} ${script}
                    "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.map"
                    "${CMAKE_BINARY_DIR}/${elf}"
            COMMENT "ble_httpd: checking the NimBLE SM wraps"
            VERBATIM)
    endfunction()
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL nbp_ble_httpd_wrap_check)
endif()
