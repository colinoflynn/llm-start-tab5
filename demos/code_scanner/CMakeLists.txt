# Code scanner demo: QR codes and shop barcodes from the camera.
#
# The decoding library is zxing-cpp (Apache-2.0, https://github.com/zxing-cpp/zxing-cpp).
# It is not in the ESP Component Registry, so this file downloads one fixed
# release (checked by its SHA-256, so every build gets exactly the same code)
# into the build folder on the first build, applies two small fixes, and
# compiles only the parts we need (readers for 1D barcodes and QR codes).
# Its licence text is in third_party/zxing-cpp-LICENSE.txt.
#
# Offline build: download the tarball yourself and pass
#   -DZXING_CPP_TARBALL=/path/to/zxing-cpp-3.2.0.tar.gz
idf_component_register(
    SRCS "code_scanner.c" "scan_decode.cpp" "scan_content.c" "scan_lookup.c"
    INCLUDE_DIRS "."
    REQUIRES tab5_core tab5_wifi tab5_net tab5_camera tab5_audio
    PRIV_REQUIRES esp_timer esp_driver_jpeg esp_mm
    LDFRAGMENTS "linker.lf"
    WHOLE_ARCHIVE
)

set(ZXING_VERSION 3.2.0)
set(ZXING_SHA256 0cf0921252cfdff4efacdeb2825429db3ca92b3aa5876c757c7495bb312768b6)
set(ZXING_ROOT "${CMAKE_BINARY_DIR}/zxing-cpp-${ZXING_VERSION}")

if(NOT EXISTS "${ZXING_ROOT}/.tab5-patched")
    if(DEFINED ZXING_CPP_TARBALL)
        set(_zx_tar "${ZXING_CPP_TARBALL}")
    else()
        set(_zx_tar "${CMAKE_BINARY_DIR}/zxing-cpp-${ZXING_VERSION}.tar.gz")
        if(NOT EXISTS "${_zx_tar}")
            message(STATUS "code_scanner: downloading zxing-cpp ${ZXING_VERSION}")
            file(DOWNLOAD "https://github.com/zxing-cpp/zxing-cpp/archive/refs/tags/v${ZXING_VERSION}.tar.gz"
                 "${_zx_tar}" EXPECTED_HASH SHA256=${ZXING_SHA256} STATUS _zx_st TLS_VERIFY ON)
            list(GET _zx_st 0 _zx_code)
            if(NOT _zx_code EQUAL 0)
                file(REMOVE "${_zx_tar}")
                message(FATAL_ERROR "code_scanner: could not download zxing-cpp (${_zx_st}). "
                        "Internet needed on the first build, or pass -DZXING_CPP_TARBALL=<file>.")
            endif()
        endif()
    endif()
    file(SHA256 "${_zx_tar}" _zx_have)
    if(NOT _zx_have STREQUAL ZXING_SHA256)
        message(FATAL_ERROR "code_scanner: ${_zx_tar} is not zxing-cpp ${ZXING_VERSION} (SHA-256 differs)")
    endif()
    file(REMOVE_RECURSE "${ZXING_ROOT}")
    file(ARCHIVE_EXTRACT INPUT "${_zx_tar}" DESTINATION "${CMAKE_BINARY_DIR}"
         PATTERNS "zxing-cpp-${ZXING_VERSION}/core" "zxing-cpp-${ZXING_VERSION}/LICENSE")
    # Fix 1: on RISC-V uint32_t is 'unsigned long', which makes this call ambiguous for GCC 14.
    set(_f "${ZXING_ROOT}/core/src/oned/ODDXFilmEdgeReader.cpp")
    file(READ "${_f}" _src)
    string(REPLACE "dataBits.appendBits(next.index() % 2 == 0 ? 0xFFFFFFFF : 0x0, modules);"
                   "dataBits.appendBits(uint32_t(next.index() % 2 == 0 ? 0xFFFFFFFF : 0x0), modules);" _src "${_src}")
    file(WRITE "${_f}" "${_src}")
    file(TOUCH "${ZXING_ROOT}/.tab5-patched")
endif()

# Only what a camera scanner needs: readers (no writers), 1D + QR.
set(BUILD_SHARED_LIBS OFF)
set(ZXING_READERS ON CACHE BOOL "" FORCE)
set(ZXING_WRITERS OFF CACHE STRING "" FORCE)
set(ZXING_ENABLE_1D ON CACHE BOOL "" FORCE)
set(ZXING_ENABLE_QRCODE ON CACHE BOOL "" FORCE)
set(ZXING_ENABLE_AZTEC OFF CACHE BOOL "" FORCE)
set(ZXING_ENABLE_DATAMATRIX OFF CACHE BOOL "" FORCE)
set(ZXING_ENABLE_MAXICODE OFF CACHE BOOL "" FORCE)
set(ZXING_ENABLE_PDF417 OFF CACHE BOOL "" FORCE)
set(ZXING_ENABLE_UNICODE OFF CACHE BOOL "" FORCE)
set(ZXING_USE_BUNDLED_ZINT OFF CACHE BOOL "" FORCE)
set(ZXING_C_API OFF CACHE BOOL "" FORCE)
# Fix 2: zxing's install()/export rules fail inside an ESP-IDF build; firmware is never "installed".
macro(install)
endmacro()
add_subdirectory("${ZXING_ROOT}/core" zxing-core EXCLUDE_FROM_ALL)
# Fix 3: zxing turns on -fPIC, which with thread_local needs __tls_get_addr (absent on ESP32).
set_target_properties(ZXing PROPERTIES POSITION_INDEPENDENT_CODE OFF)
target_compile_options(ZXing PRIVATE -O2 -Wno-error)
# Fix 4 (memory): zxing makes many small short-lived allocations. Through the normal
# malloc they land in internal RAM (blocks < 16 KB do), which Wi-Fi needs: with the
# scanner running, Wi-Fi packets were dropped for lack of internal RAM. So a copy of
# the zxing library is made with its operator new/delete renamed to functions in
# scan_decode.cpp that use PSRAM, and the demo links that copy.
set(_zx_psram "${CMAKE_CURRENT_BINARY_DIR}/libZXing_psram.a")
add_custom_command(OUTPUT "${_zx_psram}"
    COMMAND ${CMAKE_OBJCOPY} --redefine-sym _Znwj=scan_zx_new --redefine-sym _Znaj=scan_zx_new_array
            --redefine-sym _ZdlPvj=scan_zx_delete_sized --redefine-sym _ZdaPv=scan_zx_delete_array
            --redefine-sym _ZdlPv=scan_zx_delete $<TARGET_FILE:ZXing> "${_zx_psram}"
    DEPENDS ZXing VERBATIM)
add_custom_target(code_scanner_zxing_psram DEPENDS "${_zx_psram}")
add_dependencies(${COMPONENT_LIB} code_scanner_zxing_psram)
target_include_directories(${COMPONENT_LIB} PRIVATE $<TARGET_PROPERTY:ZXing,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_definitions(${COMPONENT_LIB} PRIVATE $<TARGET_PROPERTY:ZXing,INTERFACE_COMPILE_DEFINITIONS>)
# Linked as an imported library target so that the linker-script generator sees it
# and linker.lf can move its static tables to PSRAM.
add_library(code_scanner_zxing STATIC IMPORTED GLOBAL)
set_target_properties(code_scanner_zxing PROPERTIES IMPORTED_LOCATION "${_zx_psram}")
add_dependencies(code_scanner_zxing code_scanner_zxing_psram)
target_link_libraries(${COMPONENT_LIB} PRIVATE code_scanner_zxing)
