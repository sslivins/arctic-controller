# Fails the build if IDF's own nvs_flash isn't the v6.1 copy this override was
# taken from, so a newer IDF can't silently build against stale sources. See
# README.md. Line endings are normalised so the hash matches on any checkout.
# Run with `cmake -DIDF_PATH=<idf> -DARCTIC_PRINT_HASH=1 -P idf_nvs_flash_guard.cmake`
# to print the hash.
set(ARCTIC_NVS_FLASH_BASE_SHA256
    "6198af00605ae596cea928d5a94962cffc4ac055fc99e1c47c041bb38190ada6")

function(arctic_idf_nvs_flash_hash out)
    set(root "${IDF_PATH}/components/nvs_flash")
    file(GLOB_RECURSE files RELATIVE "${root}" "${root}/*")
    # Only what this override copies: tests and host harnesses are excluded.
    list(FILTER files EXCLUDE REGEX "^(test_apps|test_apps_bootloader|host_test|test_nvs_host)/")
    list(FILTER files EXCLUDE REGEX "^\\.build-test-rules\\.yml$")
    list(FILTER files EXCLUDE REGEX "(^|/)__pycache__/")
    list(SORT files)
    set(manifest "")
    foreach(f IN LISTS files)
        file(READ "${root}/${f}" content HEX)
        string(REPLACE "0d0a" "0a" content "${content}")
        string(SHA256 h "${content}")
        string(APPEND manifest "${f}:${h}\n")
    endforeach()
    string(SHA256 total "${manifest}")
    set(${out} "${total}" PARENT_SCOPE)
endfunction()

arctic_idf_nvs_flash_hash(arctic_nvs_flash_hash)
if(ARCTIC_PRINT_HASH)
    message("${arctic_nvs_flash_hash}")
elseif(NOT arctic_nvs_flash_hash STREQUAL ARCTIC_NVS_FLASH_BASE_SHA256)
    message(FATAL_ERROR
        "IDF's components/nvs_flash differs from the ESP-IDF v6.1 copy that "
        "components/nvs_flash overrides (hash ${arctic_nvs_flash_hash}). Re-copy it "
        "from this IDF and re-apply the changes listed in components/nvs_flash/README.md, "
        "or delete the override if this IDF has them.")
endif()
