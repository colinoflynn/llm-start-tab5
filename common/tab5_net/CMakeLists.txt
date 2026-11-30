# Small network helpers shared by the network demos (weather, web_remote,
# status_board): HTTP requests with JSON, picking a field out of JSON, and a
# tiny web server. Uses the IDF components esp_http_client, esp_http_server
# and json (cJSON); Wi-Fi itself comes from tab5_wifi.
idf_component_register(
    SRCS "src/net.c"
    INCLUDE_DIRS "include"
    REQUIRES json esp_http_server esp_http_client
    PRIV_REQUIRES tab5_core tab5_wifi mbedtls esp_wifi esp_timer
)
