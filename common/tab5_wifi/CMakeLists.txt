idf_component_register(
    SRCS "src/wifi.c" "src/wifi_ui.c"
    INCLUDE_DIRS "include"
    REQUIRES tab5_core esp_netif esp_event lvgl__lvgl
    PRIV_REQUIRES esp_wifi esp_http_client esp-tls mbedtls nvs_flash lwip espressif__m5stack_tab5
)

# Credentials file: <repo>/wifi_secrets.h, or the file named by the environment
# variable TAB5_WIFI_SECRETS (handy to keep the password outside the repo).
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    set(_secrets "$ENV{TAB5_WIFI_SECRETS}")
    if(NOT _secrets)
        get_filename_component(_repo "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
        # GLOB + CONFIGURE_DEPENDS: creating the file later is noticed by the next build
        file(GLOB _secrets CONFIGURE_DEPENDS "${_repo}/wifi_secrets.h")
    endif()
    if(_secrets AND EXISTS "${_secrets}")
        message(STATUS "tab5_wifi: Wi-Fi credentials from ${_secrets}")
        target_compile_definitions(${COMPONENT_LIB} PRIVATE TAB5_WIFI_SECRETS_FILE="${_secrets}")
    endif()
endif()
