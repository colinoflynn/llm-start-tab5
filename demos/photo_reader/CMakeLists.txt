# Photo Reader demo (ESP-IDF component). WHOLE_ARCHIVE: the demo registers itself.
idf_component_register(
    SRCS "photo_reader.c" "pr_settings.c" "pr_http.c" "pr_claude.c" "pr_helper.c" "pr_source.c"
    REQUIRES tab5_core tab5_wifi tab5_camera esp_http_client esp-tls mbedtls json nvs_flash
    EMBED_FILES "sample_label.jpg"
    WHOLE_ARCHIVE
)

# Your API key, kept out of git: photo_reader_secrets.h in this folder (copy
# photo_reader_secrets.h.example), or a file named by the environment variable
# PHOTO_READER_SECRETS at build time. A key saved on the Tab5 (set_key.py) wins.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    set(_secrets "$ENV{PHOTO_READER_SECRETS}")
    if(NOT _secrets)
        file(GLOB _secrets CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/photo_reader_secrets.h")
    endif()
    if(_secrets AND EXISTS "${_secrets}")
        message(STATUS "photo_reader: settings from ${_secrets}")
        target_compile_definitions(${COMPONENT_LIB} PRIVATE PR_SECRETS_FILE="${_secrets}")
    endif()
endif()
