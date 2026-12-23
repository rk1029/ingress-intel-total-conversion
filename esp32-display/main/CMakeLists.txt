# HTTPS 用的自簽憑證：第一次建置時用 openssl 產生，放在 main/certs/（已列入 .gitignore）。
set(CERT_DIR "${CMAKE_CURRENT_LIST_DIR}/certs")
set(CERT_FILE "${CERT_DIR}/servercert.pem")
set(KEY_FILE "${CERT_DIR}/prvtkey.pem")
if(NOT EXISTS "${CERT_FILE}" OR NOT EXISTS "${KEY_FILE}")
    find_program(OPENSSL_EXE openssl
        HINTS "C:/Program Files/Git/usr/bin" "C:/Program Files/Git/mingw64/bin")
    if(NOT OPENSSL_EXE)
        message(FATAL_ERROR "找不到 openssl，無法產生 HTTPS 憑證。請安裝 openssl（Git for Windows 內附），"
                            "或自己把 servercert.pem 和 prvtkey.pem 放到 ${CERT_DIR}")
    endif()
    file(MAKE_DIRECTORY "${CERT_DIR}")
    execute_process(
        COMMAND "${OPENSSL_EXE}" req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes
                -days 3650 -subj "/CN=iitc-display"
                -addext "subjectAltName=DNS:iitc-display.local"
                -keyout "${KEY_FILE}" -out "${CERT_FILE}"
        RESULT_VARIABLE OPENSSL_RESULT)
    if(NOT OPENSSL_RESULT EQUAL 0)
        message(FATAL_ERROR "openssl 產生憑證失敗（${OPENSSL_RESULT}）")
    endif()
    message(STATUS "已產生自簽憑證：${CERT_FILE}")
endif()

idf_component_register(
    SRCS "main.c" "board.c" "wifi.c" "server.c" "model.c" "font.c" "ui.c" "ui_wifi.c" "geo.c" "tiles.c" "lv_mem_psram.c" "perf.c"
    INCLUDE_DIRS "."
    REQUIRES esp_https_server esp_http_server esp_wifi esp_netif nvs_flash json esp_partition esp_timer esp_lcd driver esp_http_client mbedtls
    EMBED_TXTFILES "certs/servercert.pem" "certs/prvtkey.pem")

# lv_mem_psram.c 只被 LVGL 呼叫：強迫連結器把它拉進來，不然會用不到而被丟掉（undefined reference）
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u lv_malloc_core")
