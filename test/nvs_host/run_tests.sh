#!/usr/bin/env bash
# #461 host harness. Run inside espressif/idf:v6.1 from the repo root:
#   test/nvs_host/run_tests.sh
# Builds the Linux-target app and runs every case in its own process.
set -u
cd "$(dirname "$0")"
idf.py --preview set-target linux >/dev/null && idf.py build >build.log 2>&1 || {
    tail -n 60 build.log
    echo "BUILD FAILED"
    exit 1
}
bin=build/nvs_host.elf
pass=0
fail=0
for c in $(NVS_CASE=list "$bin" | grep -E '^[a-z_]+$'); do
    if NVS_CASE="$c" timeout 300 "$bin"; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1))
        echo "### case $c failed"
    fi
done
echo "nvs_host: $pass passed, $fail failed"
[ "$fail" -eq 0 ] && [ "$pass" -ge 29 ]
