set(priv_req mbedtls lwip esp_timer)
set(priv_inc_dir "src/util" "src/port/esp32")
set(requires http_parser esp_event)

idf_component_register(SRCS "src/httpd_main.c"
                            "src/httpd_parse.c"
                            "src/httpd_sess.c"
                            "src/httpd_txrx.c"
                            "src/httpd_uri.c"
                            "src/httpd_ws.c"
                            ${HTTPD_CRYPTO_SRC}
                            "src/util/ctrl_sock.c"
                    INCLUDE_DIRS "include"
                    PRIV_INCLUDE_DIRS ${priv_inc_dir}
                    REQUIRES ${requires}
                    PRIV_REQUIRES ${priv_req})

# Arctic: guard against building this v6.1 copy against a different IDF. The
# include checks at configure time; the target re-runs the same check before
# this component compiles on every build, so a build directory configured
# before IDF's files changed (an in-place IDF update, a new espressif/idf
# image over an old build dir) can't compile against stale sources either.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include(${CMAKE_CURRENT_LIST_DIR}/idf_esp_http_server_guard.cmake)
    add_custom_target(arctic_esp_http_server_guard
        COMMAND ${CMAKE_COMMAND} -DIDF_PATH=${IDF_PATH}
                -P ${CMAKE_CURRENT_LIST_DIR}/idf_esp_http_server_guard.cmake
        COMMENT "Checking IDF's esp_http_server against the v6.1 copy it overrides"
        VERBATIM)
    add_dependencies(${COMPONENT_LIB} arctic_esp_http_server_guard)
endif()
