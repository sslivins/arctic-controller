"""
Test: every reboot joins the strongest access point.

A reboot hard-resets the ESP32-C6 without telling the AP, which keeps the old
association for a while. With failure_retry_cnt at its default the first join
to the strongest AP failed and the C6 fell straight through to the next one, so
consecutive boots alternated between the best AP and a weaker one, and the
two-minute roam check then cost a ~5 s drop in the middle of other suites
(PR #425: RS-485 E26 and the web power-panel test).
"""

from conftest import status, wait_until

REBOOTS = 4
# Picks within this many dB of the best one are a near-tie, not the bug (the
# alternating boots landed 10-20 dB weaker).
NEAR_TIE_DB = 6
BOOT_TIMEOUT_S = 90.0


def _boot_id(dev) -> int:
    r = dev.session.get(f"{dev.base_url}/api/events", params={"limit": 1}, timeout=dev.timeout)
    r.raise_for_status()
    return r.json()["current_boot_id"]


def _rejoined(dev, boot_id: int):
    if _boot_id(dev) == boot_id:
        return None
    wifi = status(dev).get("wifi") or {}
    return wifi if wifi.get("state") == "connected" and wifi.get("bssid") else None


def test_reboots_join_the_strongest_ap(device):
    picks = []
    for i in range(REBOOTS):
        boot_id = _boot_id(device)
        device.reboot()
        link = wait_until(lambda: _rejoined(device, boot_id), timeout=BOOT_TIMEOUT_S, poll=1.0,
                          desc=f"controller back on Wi-Fi after reboot {i + 1}")
        # The device test lock lives in RAM; take it back after every reboot.
        device.lock(ttl_seconds=900)
        picks.append((link["bssid"], link["rssi"]))
        print(f"\nreboot {i + 1}: {link['bssid']} {link['rssi']} dBm")

    best = max(rssi for _, rssi in picks)
    weak = [p for p in picks if p[1] < best - NEAR_TIE_DB]
    assert not weak, (
        f"Some reboots joined an AP more than {NEAR_TIE_DB} dB weaker than others did, "
        f"so the C6 fell back from the strongest AP: {picks}")