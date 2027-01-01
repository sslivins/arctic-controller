/*
 * Who closes an accepted socket when esp_http_server can't start a session
 * for it (#466).
 *
 * In stock ESP-IDF v6.1, when open_fn fails (a failed TLS handshake in
 * esp_https_server), httpd_sess_new() deletes the session, which closes the
 * socket, and httpd_accept_conn() then closes the same number again. By then
 * lwIP may have given that number to another task's socket, so the second
 * close() shuts someone else's connection and the number goes round again:
 * clients get another connection's bytes. components/esp_http_server carries
 * the upstream fix (1571cb6e8 + 31eef42454f).
 *
 * This file #includes the real httpd_sess.c and httpd_main.c, so the static
 * httpd_accept_conn() is the code under test, with accept/setsockopt/close
 * replaced by fakes that hand out distinct numbers and record every close.
 * CMake builds it twice:
 *   - against components/esp_http_server (the fix): every failure path must
 *     close the accepted fd exactly once, and a success must not close it;
 *   - against main/tests/fixtures/idf_v6_1_httpd (stock v6.1, hash-checked
 *     against the guard's manifest) with -DFDT_STOCK_BASELINE: it asserts the
 *     stock behaviour, double close included, so the harness is shown to see
 *     the bug. Run the stock build with --contract to see the contract fail.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/param.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <net/if.h>

static int fake_accept(int fd, struct sockaddr *addr, socklen_t *len);
static int fake_setsockopt(int fd, int level, int opt, const void *val, socklen_t len);
static int fake_close(int fd);
#define accept fake_accept
#define setsockopt fake_setsockopt
#define close fake_close

/* Each file has its own static TAG. */
#define TAG httpd_sess_tag
#include "httpd_sess.c"
#undef TAG
#define TAG httpd_main_tag
#include "httpd_main.c"
#undef TAG

#undef accept
#undef setsockopt
#undef close

/* ---- fakes ------------------------------------------------------------ */

#define MAX_CLOSES 64
static int s_next_fd;
static int s_accept_fd = -1;       /* >= 0: the next accept returns this */
static int s_setsockopt_fail_at;   /* 1-based call number that fails; 0: none */
static int s_setsockopt_calls;
static int s_closes[MAX_CLOSES];   /* every fd passed to close(), by the server */
static int s_nclose;
static int s_close_fn_calls[MAX_CLOSES];
static int s_nclose_fn;
static esp_err_t s_open_result;

static int fake_accept(int fd, struct sockaddr *addr, socklen_t *len)
{
    (void)fd; (void)addr; (void)len;
    if (s_accept_fd >= 0) {
        int r = s_accept_fd;
        s_accept_fd = -1;
        return r;
    }
    return s_next_fd++;
}

static int fake_setsockopt(int fd, int level, int opt, const void *val, socklen_t len)
{
    (void)fd; (void)level; (void)opt; (void)val; (void)len;
    if (++s_setsockopt_calls == s_setsockopt_fail_at) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int fake_close(int fd)
{
    if (s_nclose < MAX_CLOSES) s_closes[s_nclose] = fd;
    s_nclose++;
    return 0;
}

static esp_err_t fake_open_fn(httpd_handle_t hd, int fd) { (void)hd; (void)fd; return s_open_result; }

/* A custom close_fn closes the socket itself, as the header requires. */
static void fake_close_fn(httpd_handle_t hd, int fd)
{
    (void)hd;
    if (s_nclose_fn < MAX_CLOSES) s_close_fn_calls[s_nclose_fn] = fd;
    s_nclose_fn++;
}

/* Link stubs for what the two files reference on paths not exercised here. */
esp_err_t httpd_req_new(struct httpd_data *hd, struct sock_db *sd) { (void)hd; (void)sd; return ESP_FAIL; }
esp_err_t httpd_req_delete(struct httpd_data *hd) { (void)hd; return ESP_OK; }
void httpd_req_cleanup(httpd_req_t *r) { (void)r; }
void httpd_unregister_all_uri_handlers(struct httpd_data *hd) { (void)hd; }
int httpd_default_send(httpd_handle_t hd, int fd, const char *b, size_t n, int f) { (void)hd; (void)fd; (void)b; (void)f; return (int)n; }
int httpd_default_recv(httpd_handle_t hd, int fd, char *b, size_t n, int f) { (void)hd; (void)fd; (void)b; (void)n; (void)f; return 0; }
int cs_create_ctrl_sock(int port) { (void)port; return -1; }
void cs_free_ctrl_sock(int fd) { (void)fd; }
int cs_send_to_ctrl_sock(int fd, int port, void *d, unsigned int n) { (void)fd; (void)port; (void)d; (void)n; return -1; }
const char *esp_err_to_name(esp_err_t code) { (void)code; return "err"; }
esp_err_t esp_event_post(esp_event_base_t b, int32_t id, const void *d, size_t n, TickType_t t) { (void)b; (void)id; (void)d; (void)n; (void)t; return ESP_OK; }
int64_t esp_timer_get_time(void) { return 0; }
BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *), const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out, BaseType_t core, uint32_t caps) { (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)out; (void)core; (void)caps; return pdFAIL; }
void vTaskDeleteWithCaps(TaskHandle_t t) { (void)t; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return NULL; }
void vTaskDelay(TickType_t t) { (void)t; }
SemaphoreHandle_t xSemaphoreCreateCounting(UBaseType_t m, UBaseType_t i) { (void)m; (void)i; return NULL; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) { (void)s; (void)t; return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return pdTRUE; }
void vSemaphoreDelete(SemaphoreHandle_t s) { (void)s; }

/* ---- scenarios -------------------------------------------------------- */

#define SLOTS 2
static struct httpd_data s_hd;
static struct sock_db s_sd[SLOTS];

static void reset(bool open_fn, bool close_fn, bool keep_alive)
{
    memset(&s_hd, 0, sizeof(s_hd));
    memset(s_sd, 0, sizeof(s_sd));
    s_hd.config.max_open_sockets = SLOTS;
    s_hd.config.lru_purge_enable = false;   /* as the HA (8443) server runs */
    s_hd.config.keep_alive_enable = keep_alive;
    s_hd.config.open_fn = open_fn ? fake_open_fn : NULL;
    s_hd.config.close_fn = close_fn ? fake_close_fn : NULL;
    s_hd.hd_sd = s_sd;
    s_hd.listen_fd = 3;
    httpd_sess_init(&s_hd);
    s_next_fd = 1000;
    s_accept_fd = -1;
    s_setsockopt_fail_at = 0;
    s_setsockopt_calls = 0;
    s_nclose = 0;
    s_nclose_fn = 0;
    s_open_result = ESP_OK;
}

static int count(const int *arr, int n, int fd)
{
    int c = 0;
    for (int i = 0; i < n && i < MAX_CLOSES; i++) c += (arr[i] == fd);
    return c;
}

static int s_failures;

/* One accept; checks the result, how often the server closed the accepted fd,
 * how often close_fn got it, and that nothing else was closed. */
static void expect(const char *name, esp_err_t want_ret, int want_server_closes, int want_close_fn)
{
    int fd = s_accept_fd >= 0 ? s_accept_fd : s_next_fd;
    int active_before = s_hd.hd_sd_active_count;
    int closes_before = s_nclose, fn_before = s_nclose_fn;
    esp_err_t ret = httpd_accept_conn(&s_hd);
    int server = count(s_closes + closes_before, s_nclose - closes_before, fd);
    int via_fn = count(s_close_fn_calls + fn_before, s_nclose_fn - fn_before, fd);
    int other = (s_nclose - closes_before - server) + (s_nclose_fn - fn_before - via_fn);
    bool ok = (ret == ESP_OK) == (want_ret == ESP_OK) && server == want_server_closes &&
              via_fn == want_close_fn && other == 0;
    if (ret != ESP_OK && s_hd.hd_sd_active_count != active_before) ok = false;
    printf("%-4s %-46s ret=%-3s server_close=%d close_fn=%d other=%d active=%d\n",
           ok ? "ok" : "FAIL", name, ret == ESP_OK ? "ok" : "err", server, via_fn, other,
           s_hd.hd_sd_active_count);
    if (!ok) {
        printf("     want ret=%s server_close=%d close_fn=%d other=0%s\n",
               want_ret == ESP_OK ? "ok" : "err", want_server_closes, want_close_fn,
               ret != ESP_OK ? ", active count unchanged" : "");
        s_failures++;
    }
}

int main(int argc, char **argv)
{
#ifdef FDT_STOCK_BASELINE
    bool stock = !(argc > 1 && strcmp(argv[1], "--contract") == 0);
    printf("esp_http_server: stock ESP-IDF v6.1 (%s)\n", stock ? "baseline" : "fixed contract");
#else
    (void)argc; (void)argv;
    const bool stock = false;
    printf("esp_http_server: components/esp_http_server (fixed contract)\n");
#endif
    /* Stock v6.1 closes an extra time when open_fn fails. */
    const int extra = stock ? 1 : 0;

    reset(false, false, true);
    expect("success: session owns fd", ESP_OK, 0, 0);

    for (int n = 1; n <= 6; n++) {   /* RCVTIMEO, SNDTIMEO, KEEPALIVE, KEEPIDLE, KEEPINTVL, KEEPCNT */
        char name[64];
        snprintf(name, sizeof name, "setsockopt #%d fails", n);
        reset(false, false, true);
        s_setsockopt_fail_at = n;
        expect(name, ESP_FAIL, 1, 0);
    }

    reset(false, false, false);
    expect("first session", ESP_OK, 0, 0);
    s_accept_fd = s_sd[0].fd;   /* the fd number comes back while its record is still live */
    expect("duplicate (stale record): no close_fn", ESP_FAIL, 1, 0);

    reset(false, false, false);
    expect("fill slot 1", ESP_OK, 0, 0);
    expect("fill slot 2", ESP_OK, 0, 0);
    expect("no free slot, lru off", ESP_FAIL, 1, 0);

    reset(true, false, false);
    s_open_result = ESP_FAIL;
    expect("open_fn fails, no close_fn (https server)", ESP_FAIL, 1 + extra, 0);

    reset(true, true, false);
    s_open_result = ESP_FAIL;
    expect("open_fn fails, custom close_fn", ESP_FAIL, extra, 1);

    reset(true, true, false);
    s_open_result = ESP_OK;
    expect("open_fn ok, custom close_fn", ESP_OK, 0, 0);

    printf("%s: %d failure(s)\n", s_failures ? "FAILED" : "PASSED", s_failures);
    return s_failures ? 1 : 0;
}
