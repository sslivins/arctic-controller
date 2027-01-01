# Native (host) unit tests for host-testable sources under main/.
#
# Build & run:
#   cmake -S main/tests -B build-main-tests
#   cmake --build build-main-tests
#   ctest --test-dir build-main-tests --output-on-failure
#
# Why this is self-contained rather than a native branch in main/CMakeLists.txt:
# main/ is the firmware component and its CMakeLists is consumed by the IDF
# build on every device build. Keeping the host build here means a mistake in
# the test harness can never break the firmware build, and the set of sources
# considered host-testable is stated in one obvious place (MAIN_HOST_SRCS
# below) instead of behind an if(NOT ESP_PLATFORM) that nobody reads.
#
# Adding a source: put it in MAIN_HOST_SRCS, add whatever IDF headers it needs
# to host_stubs/, and add an add_executable/add_test pair. Prefer extending an
# existing stub over weakening a source's dependencies to suit the host build.

cmake_minimum_required(VERSION 3.16)
project(arctic_main_host_tests C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

set(MAIN_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(MACON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../components/arctic-macon)

# Sources from main/ compiled for the host. Keep this list small and honest:
# a source belongs here only if the host build exercises its real logic, not a
# hollowed-out version of it.
set(MAIN_HOST_SRCS
  ${MAIN_DIR}/i18n/i18n.cpp
  ${MAIN_DIR}/history_storage.cpp
  ${MAIN_DIR}/auth_manager.cpp
  ${MAIN_DIR}/setup_pairing.cpp
  ${MAIN_DIR}/log_buffer.cpp
  ${MAIN_DIR}/event_log.cpp
  ${MAIN_DIR}/log_persist.cpp
  ${MAIN_DIR}/boot_stats.cpp
  ${MAIN_DIR}/boot_evidence_store.cpp
  ${MAIN_DIR}/fault_notice.cpp
  ${MAIN_DIR}/ext_sensor_notice.cpp
  ${MAIN_DIR}/fault_history.cpp
  ${MAIN_DIR}/home_stats.cpp
  ${MAIN_DIR}/time_manager.cpp
  ${MAIN_DIR}/iana_tz.cpp
  ${MAIN_DIR}/location_manager.cpp
  ${MAIN_DIR}/app_preferences.cpp
  ${MAIN_DIR}/advanced_params.cpp
  ${MAIN_DIR}/perf_settings.cpp
  ${MAIN_DIR}/perf_source.cpp
  ${MAIN_DIR}/mbtcp_frame.cpp
  ${MAIN_DIR}/bacnet_frame.cpp
  ${MAIN_DIR}/temp_trend.cpp
  ${MAIN_DIR}/chart_axis.cpp
  ${MAIN_DIR}/energy_store.cpp
  ${MAIN_DIR}/run_store.cpp
  ${MAIN_DIR}/fault_capture_format.cpp
  ${MAIN_DIR}/fault_capture_store.cpp
  ${MAIN_DIR}/fault_capture_triggers.cpp
  ${MAIN_DIR}/register_catalog.cpp
  ${MAIN_DIR}/ota_gate.cpp
  ${MAIN_DIR}/telemetry_feed.cpp
  ${MAIN_DIR}/telemetry_sample.cpp
)

# The macon parameter table and its guardrail are linked REAL rather than
# faked. They are logic, not hardware: the range check, the register mapping
# and the two's-complement decode are exactly what advanced_params.cpp is
# trusted to apply, so faking them would test the wrapper against a fiction.
# Only the bus underneath (host_stubs/bus_fake.cpp) is a fake.
set(MACON_HOST_SRCS
  ${MACON_DIR}/src/macon_advanced_params.cpp
  ${MACON_DIR}/src/macon_catalog.cpp
  ${MACON_DIR}/src/macon_faults.cpp
  ${MACON_DIR}/src/macon_fluid.cpp
  ${MACON_DIR}/src/macon_fields.cpp
  ${MACON_DIR}/src/macon_image.cpp
  ${MACON_DIR}/src/macon_registers.cpp
  ${MACON_DIR}/src/macon_state.cpp
  ${MACON_DIR}/src/tuya_codec.cpp
)

add_library(arctic_main_host STATIC
  ${MAIN_HOST_SRCS}
  ${MACON_HOST_SRCS}
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/nvs_fake.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/esp_partition_fake.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/esp_crc.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/heap_fake.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/esp_err.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/psa_crypto.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/esp_random.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/esp_log_hook.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/esp_rom_crc.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/task_fake.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/event_group_fake.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/sntp_fake.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/bus_fake.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs/task_report_fake.cpp
)

# host_stubs must come first so its esp_log.h/nvs.h shadow nothing real; there
# is no IDF on the host, so ordering is about intent rather than necessity.
target_include_directories(arctic_main_host PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs
  ${MAIN_DIR}
  ${MAIN_DIR}/i18n
  ${MACON_DIR}/include
)

target_compile_options(arctic_main_host PRIVATE -Wall -Wextra -Wno-unused-parameter)

enable_testing()

add_executable(test_i18n test_i18n.cpp)
target_link_libraries(test_i18n PRIVATE arctic_main_host)
add_test(NAME i18n COMMAND test_i18n)

add_executable(test_filename_slug test_filename_slug.cpp)
target_include_directories(test_filename_slug PRIVATE ${MAIN_DIR})
add_test(NAME filename_slug COMMAND test_filename_slug)
add_executable(test_ota_commit_policy test_ota_commit_policy.cpp)
target_include_directories(test_ota_commit_policy PRIVATE ${MAIN_DIR})
add_test(NAME ota_commit_policy COMMAND test_ota_commit_policy)

add_executable(test_nvs_fake test_nvs_fake.cpp)
target_link_libraries(test_nvs_fake PRIVATE arctic_main_host)
add_test(NAME nvs_fake COMMAND test_nvs_fake)

add_executable(test_history_storage test_history_storage.cpp)
target_link_libraries(test_history_storage PRIVATE arctic_main_host)
add_test(NAME history_storage COMMAND test_history_storage)

# auth_manager spawns threads: its whole point is contending the integration-
# token mutex, which a single-threaded test cannot do.
find_package(Threads REQUIRED)
add_executable(test_auth_manager test_auth_manager.cpp host_stubs/time_fake.cpp)
target_link_libraries(test_auth_manager PRIVATE arctic_main_host Threads::Threads)
add_test(NAME auth_manager COMMAND test_auth_manager)

add_executable(test_setup_pairing test_setup_pairing.cpp host_stubs/time_fake.cpp)
target_link_libraries(test_setup_pairing PRIVATE arctic_main_host)
add_test(NAME setup_pairing COMMAND test_setup_pairing)

add_executable(test_log_buffer test_log_buffer.cpp)
target_link_libraries(test_log_buffer PRIVATE arctic_main_host)
add_test(NAME log_buffer COMMAND test_log_buffer)

# time_fake overrides libc's time(), so it is linked ONLY here rather than into
# arctic_main_host: no other suite should get a doctored wall clock. event_log
# treats a pre-2024 clock as "not synced", and that branch (plus the backfill
# that repairs it) is unreachable with the host's real clock.
add_executable(test_event_log test_event_log.cpp host_stubs/time_fake.cpp)
target_link_libraries(test_event_log PRIVATE arctic_main_host)
add_test(NAME event_log COMMAND test_event_log)

# log_persist forks a child per phase to model a reboot, and the flash fake's
# arena is a MAP_SHARED mmap so the "flash" survives the fork. The power-loss
# sweep runs one phase per cut point.
add_executable(test_log_persist test_log_persist.cpp)
target_link_libraries(test_log_persist PRIVATE arctic_main_host)
add_test(NAME log_persist COMMAND test_log_persist)

# boot_stats decides whether a crashing device keeps crashing. Each scenario
# forks because boot_stats_init() is single-shot per process -- one child is
# one boot -- and a "previous boot" is modelled by seeding the two NVS
# counters, which are the only state that crosses a reboot.
add_executable(test_boot_stats test_boot_stats.cpp)
target_link_libraries(test_boot_stats PRIVATE arctic_main_host)
add_test(NAME boot_stats COMMAND test_boot_stats)

# boot_evidence_store: the boot record ring, the pin rule and the NVS blob
# (#459). Each "boot" is one store_boot() after reset_for_test().
add_executable(test_boot_evidence test_boot_evidence.cpp)
target_link_libraries(test_boot_evidence PRIVATE arctic_main_host)
add_test(NAME boot_evidence COMMAND test_boot_evidence)

# The "heat pump problems" bell entry: count, flash write throttle, restore on
# reboot (forked children, like boot_stats) and the localized text.
add_executable(test_fault_notice test_fault_notice.cpp)
target_link_libraries(test_fault_notice PRIVATE arctic_main_host)
add_test(NAME fault_notice COMMAND test_fault_notice)

# The "temperature sensor offline" bell entry: one entry per outage, acknowledgement
# and the localized text.
add_executable(test_ext_sensor_notice test_ext_sensor_notice.cpp)
target_link_libraries(test_ext_sensor_notice PRIVATE arctic_main_host)
add_test(NAME ext_sensor_notice COMMAND test_ext_sensor_notice)

# Fault spans for the history charts, paired from error_appeared/cleared
# events. Pure logic over a hand-built event list; no event log or clock.
add_executable(test_fault_history test_fault_history.cpp)
target_link_libraries(test_fault_history PRIVATE arctic_main_host)
add_test(NAME fault_history COMMAND test_fault_history)

# time_manager needs the doctored clock for the same reason event_log does, but
# for the opposite branch: is_synced() must be able to read a pre-2024 clock so
# that "the RTC was reset after the sync bit was latched" is reachable. Each
# scenario forks because time_mgr_init() is single-shot and TZ is process-wide.
add_executable(test_time_manager test_time_manager.cpp host_stubs/time_fake.cpp)
target_link_libraries(test_time_manager PRIVATE arctic_main_host)
add_test(NAME time_manager COMMAND test_time_manager)

# The auto-timezone path: a curated 66-entry IANA -> POSIX table, plus the
# policy deciding when to apply it. No time_fake here on purpose -- the table
# is checked by resolving each POSIX rule at fixed instants through the C
# library's own parser, so a doctored clock would only obscure things.
add_executable(test_location test_location.cpp)
target_link_libraries(test_location PRIVATE arctic_main_host)
add_test(NAME location COMMAND test_location)

# The unit setting and the eight temperature conversions. Each scenario forks
# because app_prefs_init() is single-shot per process and the cached unit is
# process-wide -- one child is one boot. sdkconfig.h in host_stubs pins
# CONFIG_DEMO_MODE to the value in the repository's sdkconfig; with it off the
# demo-mode scenarios would be asserting about an #else branch.
add_executable(test_app_preferences test_app_preferences.cpp)
target_link_libraries(test_app_preferences PRIVATE arctic_main_host)
add_test(NAME app_preferences COMMAND test_app_preferences)

# The technician "AP" parameter path. The macon guardrail and parameter table
# are linked real (see MACON_HOST_SRCS); only the RS-485 bus is faked. Each
# scenario forks because demo mode is decided by app_prefs_init(), which is
# single-shot per process, and a scenario needs to choose which side it is on.
add_executable(test_advanced_params test_advanced_params.cpp)
target_link_libraries(test_advanced_params PRIVATE arctic_main_host)
add_test(NAME advanced_params COMMAND test_advanced_params)

# Heat output & COP from external sensors: settings, Modbus TCP framing,
# value decoding and the external/heat-pump source selector. All pure logic;
# the sockets live in ext_temp_sensors.cpp, which is exercised on the device.
add_executable(test_perf test_perf.cpp)
target_link_libraries(test_perf PRIVATE arctic_main_host)
add_test(NAME perf COMMAND test_perf)

# Home screen stats: compressor runs, starts per hour and the tank trend from
# telemetry samples. Pure logic.
add_executable(test_home_stats test_home_stats.cpp)
target_link_libraries(test_home_stats PRIVATE arctic_main_host)
add_test(NAME home_stats COMMAND test_home_stats)

# Supply/return/tank direction arrows: slope fit over whole-degree readings,
# hysteresis and hold time. Pure logic over a caller-supplied clock.
add_executable(test_temp_trend test_temp_trend.cpp)
target_link_libraries(test_temp_trend PRIVATE arctic_main_host)
add_test(NAME temp_trend COMMAND test_temp_trend)

add_executable(test_chart_axis test_chart_axis.cpp)
target_link_libraries(test_chart_axis PRIVATE arctic_main_host)
add_test(NAME chart_axis COMMAND test_chart_axis)

add_executable(test_history_window test_history_window.cpp)
target_link_libraries(test_history_window PRIVATE arctic_main_host)
add_test(NAME history_window COMMAND test_history_window)

# Energy ledger: per-mode electrical/heat integration, day boundaries, clock
# jumps and checkpoints (pure), plus the NVS day/month store and lifetime
# totals over the NVS fake.
add_executable(test_energy_ledger test_energy_ledger.cpp)
target_link_libraries(test_energy_ledger PRIVATE arctic_main_host)
add_test(NAME energy_ledger COMMAND test_energy_ledger)

add_executable(test_energy_store test_energy_store.cpp)
target_link_libraries(test_energy_store PRIVATE arctic_main_host)
add_test(NAME energy_store COMMAND test_energy_store)

# Per-run COP and outdoor temperature: the live tracker, attaching summaries
# to telemetry runs (pure), and the NVS day store over the NVS fake.
add_executable(test_run_ledger test_run_ledger.cpp)
target_link_libraries(test_run_ledger PRIVATE arctic_main_host)
add_test(NAME run_ledger COMMAND test_run_ledger)

# WiFi drop policy: which outages become wifi_lost/restored/unstable events.
# Header-only pure logic over a caller-supplied clock.
add_executable(test_wifi_drop_tracker test_wifi_drop_tracker.cpp)
target_link_libraries(test_wifi_drop_tracker PRIVATE arctic_main_host)
add_test(NAME wifi_drop_tracker COMMAND test_wifi_drop_tracker)

# WiFi roam policy: when to look for a stronger access point and which to pick.
add_executable(test_wifi_roam_policy test_wifi_roam_policy.cpp)
target_link_libraries(test_wifi_roam_policy PRIVATE arctic_main_host)
add_test(NAME wifi_roam_policy COMMAND test_wifi_roam_policy)

# DHCP hostname from the friendly name.
add_executable(test_dhcp_hostname test_dhcp_hostname.cpp)
target_link_libraries(test_dhcp_hostname PRIVATE arctic_main_host)
add_test(NAME dhcp_hostname COMMAND test_dhcp_hostname)

# How much of a response the web server's self-probe reads before closing.
add_executable(test_http_response test_http_response.cpp)
target_link_libraries(test_http_response PRIVATE arctic_main_host)
add_test(NAME http_response COMMAND test_http_response)

# PUT /api/heatpump/raw-write: allowlist, body validation, event payload.
add_executable(test_raw_write_diag test_raw_write_diag.cpp)
target_link_libraries(test_raw_write_diag PRIVATE arctic_main_host)
add_test(NAME raw_write_diag COMMAND test_raw_write_diag)
# Fault capture core (#429): format, codec, OTA gate, store with a power cut
# at every flash operation. The ring test runs a real producer thread.
add_executable(test_fault_capture test_fault_capture.cpp)
target_link_libraries(test_fault_capture PRIVATE arctic_main_host Threads::Threads)
add_test(NAME fault_capture COMMAND test_fault_capture)

# Rollback compatibility (#449): the 3.17.0 store, vendored unchanged in
# compat_v3170/ (its own binary and include path, so its fc:: never meets
# 3.17.1's), reads a region 3.17.1 wrote and writes a capture into it; then
# 3.17.1 reads the result. The image passes between the steps as a file.
add_executable(test_fc_compat_v3170
  test_fc_compat_v3170.cpp
  compat_v3170/fault_capture_format.cpp
  compat_v3170/fault_capture_store.cpp
  host_stubs/esp_rom_crc.cpp
  host_stubs/esp_crc.cpp
)
target_include_directories(test_fc_compat_v3170 PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/compat_v3170
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/host_stubs
)
set(FC_COMPAT ${CMAKE_CURRENT_BINARY_DIR}/fc_compat)
add_test(NAME fc_compat_write
  COMMAND test_fault_capture --write-image ${FC_COMPAT}_v2.img ${FC_COMPAT}.manifest)
add_test(NAME fc_compat_3170
  COMMAND test_fc_compat_v3170 ${FC_COMPAT}_v2.img ${FC_COMPAT}.manifest ${FC_COMPAT}_legacy.img)
add_test(NAME fc_compat_legacy_read
  COMMAND test_fault_capture --legacy-read ${FC_COMPAT}_legacy.img ${FC_COMPAT}.manifest)
set_tests_properties(fc_compat_write PROPERTIES FIXTURES_SETUP fc_v2_image)
set_tests_properties(fc_compat_3170 PROPERTIES FIXTURES_REQUIRED fc_v2_image FIXTURES_SETUP fc_legacy_image)
set_tests_properties(fc_compat_legacy_read PROPERTIES FIXTURES_REQUIRED fc_legacy_image)

# Telemetry v3 ingest-to-API fixture: real MaconImage windows through the
# per-field freshness, the 30 s averages, the stored sample and its JSON.
add_executable(test_telemetry_feed test_telemetry_feed.cpp)
target_link_libraries(test_telemetry_feed PRIVATE arctic_main_host)
add_test(NAME telemetry_feed COMMAND test_telemetry_feed)

# Download request handshake (generation-tagged; host threads).
add_executable(test_fc_handshake test_fc_handshake.cpp)
target_link_libraries(test_fc_handshake PRIVATE arctic_main_host Threads::Threads)
add_test(NAME fc_handshake COMMAND test_fc_handshake)

# Bounded download sends (pure policy; fake transport and clock).
add_executable(test_bounded_send test_bounded_send.cpp)
target_include_directories(test_bounded_send PRIVATE ${MAIN_DIR})
add_test(NAME bounded_send COMMAND test_bounded_send)

# Fault-capture response transport: bounded headers/body, budgets, close
# grace, queued-request latency bound (simulated clock and socket).
add_executable(test_fc_transport test_fc_transport.cpp)
target_include_directories(test_fc_transport PRIVATE ${MAIN_DIR})
add_test(NAME fc_transport COMMAND test_fc_transport)

# Register catalog (#454): names only for verified fields, flag bits proven
# against MaconImage, (addr, bit) unique, and the response bounded by the
# list budget through the real transport (simulated clock and socket).
add_executable(test_register_catalog test_register_catalog.cpp)
target_link_libraries(test_register_catalog PRIVATE arctic_main_host)
add_test(NAME register_catalog COMMAND test_register_catalog)

# esp_http_server fd ownership (#466). The test #includes the real httpd_sess.c
# and httpd_main.c, compiled as C, and drives httpd_accept_conn() with fake
# sockets. One build uses the vendored fix in components/esp_http_server and
# must close each failed accept exactly once. The other uses stock ESP-IDF v6.1
# (fixtures/idf_v6_1_httpd) and asserts the stock behaviour, double close
# included, so the harness is shown to detect the bug; run
# `test_httpd_fd_ownership_stock --contract` to see the fixed contract fail there.
# The fixture must match the stock sources the override's guard is pinned to.
set(HTTPD_VENDORED ${CMAKE_CURRENT_SOURCE_DIR}/../../components/esp_http_server)
set(HTTPD_STOCK ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/idf_v6_1_httpd)
file(STRINGS ${HTTPD_VENDORED}/idf_v6_1_manifest.txt HTTPD_MANIFEST)
set(HTTPD_FIXTURE_FILES include/esp_http_server.h src/esp_httpd_priv.h src/httpd_main.c
                        src/httpd_sess.c src/port/esp32/osal.h src/util/ctrl_sock.h)
# Re-run this check when the manifest or a fixture file changes.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             ${HTTPD_VENDORED}/idf_v6_1_manifest.txt)
foreach(rel IN LISTS HTTPD_FIXTURE_FILES)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${HTTPD_STOCK}/${rel})
endforeach()
foreach(rel IN LISTS HTTPD_FIXTURE_FILES)
  file(READ ${HTTPD_STOCK}/${rel} content HEX)
  string(REPLACE "0d0a" "0a" content "${content}")
  string(SHA256 h "${content}")
  list(FIND HTTPD_MANIFEST "${rel}:${h}" found)
  if(found EQUAL -1)
    message(FATAL_ERROR "fixtures/idf_v6_1_httpd/${rel} isn't the stock ESP-IDF v6.1 file "
                        "listed in components/esp_http_server/idf_v6_1_manifest.txt")
  endif()
endforeach()

function(add_httpd_fd_test name root)
  add_executable(${name} httpd_fd/test_httpd_fd_ownership.c)
  target_include_directories(${name} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/httpd_fd/stubs
    ${root}/include ${root}/src ${root}/src/port/esp32 ${root}/src/util)
  set_target_properties(${name} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS ON)
  target_compile_options(${name} PRIVATE -Wall -Wno-unused-function -Wno-unused-variable
                         -Wno-unused-but-set-variable)
  add_test(NAME ${name} COMMAND ${name})
endfunction()
add_httpd_fd_test(test_httpd_fd_ownership ${HTTPD_VENDORED})
add_httpd_fd_test(test_httpd_fd_ownership_stock ${HTTPD_STOCK})
target_compile_definitions(test_httpd_fd_ownership_stock PRIVATE FDT_STOCK_BASELINE=1)