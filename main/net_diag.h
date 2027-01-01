/*
 * Arctic Heat Pump Controller
 * Network diagnostics snapshot
 *
 * Emits a single ESP_LOGI("netdiag", ...) line summarising heap health and the
 * live lwIP TCP PCB population (active / TIME_WAIT / bound / listening). The PCB
 * counts are the key signal for the load-induced network wedge: if the device
 * stops answering while these climb toward their configured ceilings
 * (LWIP_MAX_ACTIVE_TCP, the TIME_WAIT backlog under LWIP_TCP_MSL), it is PCB
 * exhaustion rather than a WiFi/association drop.
 *
 * Because CONFIG_LWIP_TCPIP_CORE_LOCKING is disabled, the PCB lists are walked
 * on the tcpip thread via tcpip_callback() rather than raced from the caller.
 */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    // Heap (bytes)
    unsigned free_internal;
    unsigned min_free_internal;   // low-water since boot
    unsigned largest_free_internal; // biggest single block; distinguishes
                                    // fragmentation from true exhaustion
    unsigned free_psram;
    // lwIP TCP PCB population
    int tcp_active;               // established / in-progress connections
    int tcp_time_wait;            // sockets lingering in TIME_WAIT
    int tcp_bound;                // bound but not listening/connected
    int tcp_listen;               // listening sockets (our HTTPS servers)
    bool pcb_valid;               // false if the tcpip callback timed out
} net_diag_t;

// Gather a snapshot (blocks briefly on the tcpip thread for the PCB walk).
void net_diag_sample(net_diag_t* out);

// Call once esp_netif_init() has succeeded. Until then the PCB and counter
// samples are skipped: lwIP's tcpip_callback() asserts ("Invalid mbox") when
// the tcpip thread doesn't exist, e.g. in no-store mode if network start-up
// failed (#461). Heap figures are still logged.
void net_diag_set_tcpip_ready(void);
bool net_diag_tcpip_ready(void);

// Gather + emit an ESP_LOGI("netdiag", ...) line. Convenience wrapper.
void net_diag_log_snapshot(void);

// Format a one-line WiFi link summary into buf, e.g.
//   "wifi rssi=-58 ch=6 ap=..3a:1f disc=0 reason=0 rpc=4ms"
// Appended to every netdiag line and to the supervisor's "gateway unreachable"
// lines, so a short outage can be pinned on the AP or on the device:
//   - rssi / ch / ap: signal, channel and which access point (last two BSSID
//     bytes, enough to spot a mesh roam) we are associated with.
//   - disc / reason: disconnects since boot and the last reason code.
//   - rpc: how long the host took to get the AP record from the C6 radio over
//     ESP-Hosted. A slow or failed call ("ap-info FAILED") points at the
//     host-to-radio link rather than the network.
//   - thr=<ON|off> <held>ms/<count>/<drops>: ESP-Hosted host->C6 data
//     throttle. While ON the host silently drops every STA frame (pings and
//     TCP stall but RPC still works). held = how long the current throttle
//     has lasted, count = throttle episodes since boot, drops = frames dropped.
// Never contains "tw=", which scan_heap_floor.sh reads from netdiag lines.
void net_diag_format_wifi(char* buf, size_t len);

// Packet counters for pinning down where frames stop during a gateway outage.
// Sampled on the tcpip thread together with the gateway's ARP entry.
typedef struct {
    bool valid;                   // false if the tcpip callback timed out
    // lwIP (zero unless CONFIG_LWIP_STATS)
    unsigned link_tx, link_rx, link_drop, link_err;
    unsigned arp_tx, arp_rx;
    unsigned ip_tx, ip_rx, ip_drop, ip_rterr;
    unsigned icmp_tx, icmp_rx;
    // ESP-Hosted STA frames: queued to the SDIO driver, written to the C6,
    // and read from the C6.
    unsigned hosted_q, hosted_sent, hosted_rx;
    // Gateway ARP entry (stable entries only)
    bool gw_arp;
    unsigned char gw_mac[6];
} net_diag_counters_t;

void net_diag_sample_counters(net_diag_counters_t* out);

// Format the counter deltas since `base` plus the current gateway ARP entry:
//   "link tx+3 rx+0 drop+0 err+0 | arp tx+3 rx+0 | ip tx+3 rx+0 drop+0 rterr+0 |
//    icmp tx+3 rx+0 | hosted q+3 sent+3 rx+0 | gw_arp=..:3a:1f"
// Reading the chain left to right shows where traffic stops: ICMP/IP TX
// climbing with hosted sent and no RX means frames reach the radio but nothing
// comes back; hosted q climbing without sent means the SDIO path is stuck;
// gw_arp=none means the gateway's MAC was lost. Never contains "tw=".
void net_diag_format_counters(char* buf, size_t len, const net_diag_counters_t* base);

// Threshold for treating internal heap as critically low. Healthy runs sit at
// 30-40 KB free internal; observed excursions collapse to double digits. 12 KB
// is low enough not to fire in normal operation but high enough to catch the
// descent rather than only the floor.
#define NET_DIAG_LOW_HEAP_BYTES 12288

// Start a lightweight task that polls internal free heap every
// NET_DIAG_WATCH_PERIOD_MS and profiles any excursion below
// NET_DIAG_LOW_HEAP_BYTES: when it began, how deep it went, how long it
// lasted, and the largest free block at the floor.
//
// Deliberately does NOT attribute the memory to a task. The obvious tool for
// that, heap_caps_get_per_task_info() under CONFIG_HEAP_TASK_TRACKING, walks
// every block in every heap while holding the heap spinlock with interrupts
// disabled. With ~30 MB of PSRAM attached that walk is long enough to trip the
// interrupt watchdog: calling it from this poller panicked the device with
// "Interrupt wdt timeout on CPU1" during ESP-Hosted SDIO bring-up and left it
// in a boot loop that OTA could not recover (see #234). The heap dips exactly
// when the system is busiest, so a low-heap trigger is the worst possible
// moment to start a long critical section.
//
// Profiling the excursion is safe -- it is only counter reads -- and still
// narrows the search, because the timestamps can be lined up against what the
// device was doing.
//
// The periodic snapshot cadence is far too slow to see the event: in the
// post-#249 run every 30s sample read ~37 KB free, yet
// heap_caps_get_minimum_free_size reported an all-time low of 16 bytes -- the
// collapse and the recovery both fell between two samples.
//
// Safe to call more than once; subsequent calls are ignored.
void net_diag_start_low_heap_watch(void);

// 100ms is a deliberate compromise. The dips coincide with multi-second
// screenshot/PSRAM activity, so they are very unlikely to be shorter than
// this, while the poll itself is only a counter read per heap.
#define NET_DIAG_WATCH_PERIOD_MS 100

#ifdef __cplusplus
}
#endif
