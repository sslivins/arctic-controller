/*
 * Arctic Heat Pump Controller
 * Worker task for slow HTTP handlers.
 *
 * Every esp_http_server instance runs on a single thread, so a handler that
 * takes seconds (a screenshot is ~10 s of PNG streaming) stalls every other
 * client of that port -- including the controller's own /api/health
 * self-probe, which then restarts the servers. Handlers registered here hand
 * their request to one worker task (httpd_req_async_handler_begin) and return
 * at once, so the server thread keeps serving.
 */
#pragma once

#include <esp_err.h>
#include <esp_http_server.h>

typedef esp_err_t (*slow_request_handler_t)(httpd_req_t* req);

/**
 * @brief Run @p handler for @p req on the slow-request worker.
 *
 * Call from a URI handler that is not yet on the worker:
 *
 *     if (!slow_request_on_worker()) return slow_request_defer(req, my_handler);
 *
 * The handler runs later with an async copy of the request. If the worker is
 * busy with too many queued requests (or the servers are stopping) the client
 * gets 503 instead. A non-ESP_OK return from @p handler closes the connection,
 * as it would on the server thread.
 */
esp_err_t slow_request_defer(httpd_req_t* req, slow_request_handler_t handler);

/** Called on the worker instead of the handler when a committed job is
 *  dropped because the servers are stopping; frees the job's ctx. */
typedef void (*slow_request_drop_t)(void* ctx);

typedef struct {
    httpd_req_t* copy;
} slow_request_ticket_t;

/**
 * @brief Reserve a worker queue slot for @p req BEFORE doing work that must
 *        not happen if the request cannot be finished (e.g. a bus write).
 *
 * Returns false after sending 503 itself (worker busy, out of memory or the
 * servers are stopping); nothing has been taken over and the caller returns
 * ESP_OK. On true the request has been handed to an async copy: the caller
 * must not respond on @p req, must call slow_request_commit() exactly once,
 * and returns ESP_OK. The commit cannot fail.
 */
bool slow_request_reserve(httpd_req_t* req, slow_request_ticket_t* ticket);

/**
 * @brief Queue the reserved request. @p handler runs on the worker with the
 *        async copy; slow_request_ctx() returns @p ctx there. If the job is
 *        dropped instead (server stop), @p on_drop(ctx) runs. Either way the
 *        handler / on_drop owns @p ctx.
 */
void slow_request_commit(slow_request_ticket_t* ticket, slow_request_handler_t handler,
                         void* ctx, slow_request_drop_t on_drop);

/** @brief ctx of the committed job the worker is running (nullptr otherwise). */
void* slow_request_ctx(void);

/** @brief True when called from the slow-request worker. */
bool slow_request_on_worker(void);

/**
 * @brief True while the servers are being stopped. Long-running handlers
 *        check it between chunks and give up, so the stop is not held up.
 */
bool slow_request_aborting(void);
// True when another request is queued behind the running one. Long handlers
// (fault capture downloads) use it to give the worker back.
bool slow_request_waiting(void);

/**
 * @brief Take the LVGL display lock from the worker, giving up if the
 *        servers start stopping meanwhile. Pair with bsp_display_unlock().
 */
bool slow_request_display_lock(void);

/**
 * @brief Finish or abandon every queued and running request, and refuse new
 *        ones until slow_request_resume().
 *
 * Must be called before httpd_stop() on a server that may have handed
 * requests to the worker: the async copies point into the server's session
 * table. Blocks until the worker is idle (bounded; the request in flight has
 * its socket shut down so a stalled client cannot hold the stop).
 */
void slow_request_drain(void);

/** @brief Accept requests again once the servers are stopped. */
void slow_request_resume(void);
