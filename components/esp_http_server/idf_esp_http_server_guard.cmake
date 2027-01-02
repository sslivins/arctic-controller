# Fails the build if IDF's own esp_http_server isn't the v6.1 copy this override
# was taken from, so a newer IDF (or a floating espressif/idf:v6.1 image) can't
# silently build against stale sources. See README.md.
#
# The check covers IDF's whole component tree except test_apps/ (which this
# override doesn't copy): sources, headers, CMakeLists.txt and Kconfig. Paths
# are relative and sorted, and line endings are normalised, so the hash
# matches on any checkout. A missing or empty tree fails too. Each manifest
# line is `path:sha256`, where the hash is of the file's hex dump after
# CRLF -> LF (CMake can't hash a normalised binary string directly); the
# pinned hash is the SHA-256 of the whole manifest text.
#
# `cmake -DIDF_PATH=<idf> -DARCTIC_PRINT_HASH=1 -P idf_esp_http_server_guard.cmake`
# prints the hash and the per-file manifest. ARCTIC_PRINT_HASH is honoured only
# in that script mode: when a build includes this file the check always runs,
# and the build-time target in CMakeLists.txt runs it with -P but never passes
# the flag, so it checks too.
set(ARCTIC_ESP_HTTP_SERVER_BASE_SHA256
    "68b89fce3527c942644b4db5f75afc97f7a63be4385185163b9b4e5ea5295be7")

function(arctic_idf_esp_http_server_manifest out_manifest out_count)
    set(root "${IDF_PATH}/components/esp_http_server")
    set(manifest "")
    set(count 0)
    if(IS_DIRECTORY "${root}")
        file(GLOB_RECURSE files RELATIVE "${root}" "${root}/*")
        list(FILTER files EXCLUDE REGEX "^test_apps/")
        list(FILTER files EXCLUDE REGEX "(^|/)__pycache__/")
        list(SORT files)
        foreach(f IN LISTS files)
            file(READ "${root}/${f}" content HEX)
            string(REPLACE "0d0a" "0a" content "${content}")
            string(SHA256 h "${content}")
            string(APPEND manifest "${f}:${h}\n")
            math(EXPR count "${count} + 1")
        endforeach()
    endif()
    set(${out_manifest} "${manifest}" PARENT_SCOPE)
    set(${out_count} "${count}" PARENT_SCOPE)
endfunction()

if(NOT IDF_PATH)
    message(FATAL_ERROR "idf_esp_http_server_guard: IDF_PATH is not set")
endif()

# idf_v6_1_manifest.txt keeps the per-file hashes behind the pinned hash, so
# main/tests can check its copy of the stock sources against them.
# The manifest is plain ASCII, so it's hashed as text (the pinned hash is the
# SHA-256 of the manifest file itself, with LF line endings).
file(READ "${CMAKE_CURRENT_LIST_DIR}/idf_v6_1_manifest.txt" arctic_httpd_stored)
string(REPLACE "\r\n" "\n" arctic_httpd_stored "${arctic_httpd_stored}")
string(SHA256 arctic_httpd_stored_hash "${arctic_httpd_stored}")
if(NOT arctic_httpd_stored_hash STREQUAL ARCTIC_ESP_HTTP_SERVER_BASE_SHA256)
    message(FATAL_ERROR
        "components/esp_http_server/idf_v6_1_manifest.txt doesn't match "
        "ARCTIC_ESP_HTTP_SERVER_BASE_SHA256. Regenerate both together.")
endif()

arctic_idf_esp_http_server_manifest(arctic_httpd_manifest arctic_httpd_count)
string(SHA256 arctic_httpd_hash "${arctic_httpd_manifest}")

if(CMAKE_SCRIPT_MODE_FILE AND ARCTIC_PRINT_HASH)
    message("${arctic_httpd_hash}")
    message("${arctic_httpd_manifest}")
elseif(arctic_httpd_count EQUAL 0)
    message(FATAL_ERROR
        "IDF's components/esp_http_server is missing or empty under ${IDF_PATH}, so "
        "components/esp_http_server can't be checked against it. See "
        "components/esp_http_server/README.md.")
elseif(NOT arctic_httpd_hash STREQUAL ARCTIC_ESP_HTTP_SERVER_BASE_SHA256)
    message(FATAL_ERROR
        "IDF's components/esp_http_server differs from the ESP-IDF v6.1 copy that "
        "components/esp_http_server overrides (hash ${arctic_httpd_hash}). Re-copy it "
        "from this IDF and re-apply the changes listed in "
        "components/esp_http_server/README.md, or delete the override if this IDF has them.")
endif()
