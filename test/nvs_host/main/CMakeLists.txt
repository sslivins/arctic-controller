set(fw "${CMAKE_CURRENT_LIST_DIR}/../../../main")
set(nvs "${CMAKE_CURRENT_LIST_DIR}/../../../components/nvs_flash")

idf_component_register(SRCS "test_nvs_host.cpp"
                            "${fw}/nvs_guard.cpp"
                            "${fw}/nvs_raw_scan.cpp"
                       INCLUDE_DIRS "." "${fw}"
                       PRIV_INCLUDE_DIRS "${nvs}/src" "${nvs}/private_include"
                       REQUIRES nvs_flash esp_partition mbedtls esp_timer heap esp_rom
                       WHOLE_ARCHIVE)

# nvs_guard's fault hooks and nvs_guard_host_reset().
target_compile_definitions(${COMPONENT_LIB} PRIVATE NVS_GUARD_HOST_TEST)

# Fail if nvs_flash resolved to IDF's copy instead of the vendored one.
idf_component_get_property(nvs_dir nvs_flash COMPONENT_DIR)
get_filename_component(nvs_dir "${nvs_dir}" REALPATH)
get_filename_component(nvs_want "${nvs}" REALPATH)
if(NOT nvs_dir STREQUAL nvs_want)
    message(FATAL_ERROR "nvs_flash resolved to ${nvs_dir}, expected ${nvs_want}")
endif()

# Seams on the flash emulator: count every program/erase of "nvs", capture the
# partition at the first GC erase, and inject erase-verify faults.
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=esp_partition_erase_range"
    "-Wl,--wrap=esp_partition_read_raw"
    "-Wl,--wrap=esp_partition_write"
    "-Wl,--wrap=esp_partition_write_raw"
    # The IDF mount boundary: ops before it are IDF's own (allowed) repairs.
    "-Wl,--wrap=nvs_flash_init"
    # Link order on the Linux target: pull mbedtls' port objects in before
    # tf-psa-crypto needs them.
    "-Wl,-u,esp_mbedtls_mem_calloc" "-Wl,-u,esp_mbedtls_mem_free" "-Wl,-u,mbedtls_ms_time")
