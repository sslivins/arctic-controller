// Time-bounded HTTP responses for the fault-capture endpoints (#429).
//
// The download runs on the shared slow_req worker, which a screenshot may be
// queued behind; the list runs on a web server thread. Neither may hold its
// thread for longer than its budget, whatever the client or the writer task
// does. So every byte of these responses, the status line and headers
// included, goes out through Writer: bounded transport calls (see
// kWritableWaitUs), with the stop policy checked before every call. IDF's
// httpd_resp_send*() is not used here: it loops its transport until all
// bytes are taken, which a trickling client can stretch without bound.
//
// Budget: starts when the handler starts (on the worker: at worker entry,
// before the first wait on the writer task). The download yields once it
// has had kPreemptAfterUs of the worker and a request is queued, or at once
// when the worker is shutting down; the list stops at its total deadline.
// After a stop between frames the response may still be closed properly
// (end.truncated) within a short grace; a stop inside a piece cuts the
// connection.
//
// Pure (no IDF): the host tests drive it with a simulated clock and socket.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "bounded_send.h"

namespace fct {

constexpr int64_t kPreemptAfterUs = 5LL * 1000 * 1000;   // worker share before a queued request wins
constexpr int64_t kPieceDeadlineUs = 30LL * 1000 * 1000; // one piece to a slow client, nothing queued
constexpr int64_t kCloseGraceUs = 300LL * 1000;          // closing a stopped response
constexpr int64_t kListBudgetUs = 3LL * 1000 * 1000;     // whole list response, server thread
// One transport call: wait for the socket to be writable for at most
// kWritableWaitUs, then hand it at most kCallBytes. lwIP reports writable only
// with more than TCP_SNDLOWAT (here 4,320 B of 8,640) free, so the call's
// bytes (and, over TLS, its one record) fit the send buffer and the call
// returns without waiting on the peer. SO_SNDTIMEO (kSendTimeoutUs) is the
// backstop; the handlers refuse to stream without it. Over HTTPS this holds
// only because the web servers post no esp_event (otherwise every TLS send
// waited up to 2 s on the event queue): api_server.cpp fails the build if
// CONFIG_HTTPD_ENABLE_EVENTS or CONFIG_ESP_HTTPS_SERVER_EVENTS is set.
// Queued-request wait: 5 s - (age at enqueue) + one flash-read slice
// (fc::kWaitSliceMs) + one call (kWritableWaitUs + CPU) + kCloseGraceUs,
// plus kSendTimeoutUs per partial lwIP send only if the writable report
// were wrong.
constexpr long kWritableWaitUs = 100L * 1000;
constexpr size_t kCallBytes = 2048;
constexpr long kSendTimeoutUs = 250L * 1000;

// When the thread must be given back. `preempt` false: the list (server
// thread, no queue to yield to), bounded by `deadline_us` alone.
struct Budget {
    int64_t t0_us = 0;
    bool preempt = true;
    int64_t deadline_us = INT64_MAX;   // hard end of the whole response

    // Why the handler must stop now, or nullptr. `waiting`: another request
    // is queued for the worker; `aborting`: the worker is shutting down.
    const char* stop(int64_t now_us, bool waiting, bool aborting) const {
        if (aborting) return "aborted";
        if (preempt && waiting && now_us - t0_us >= kPreemptAfterUs) return "preempted";
        if (now_us >= deadline_us) return "timeout";
        return nullptr;
    }
};

// Io must provide:
//   int send(const char* buf, size_t len)   >0 taken, 0 timed out (retry the
//                                           same bytes), <0 hard error
//   int64_t now()                           monotonic microseconds
//   const char* stop()                      the Budget's verdict now
template <class Io>
class Writer {
public:
    explicit Writer(Io& io) : io_(io) {}

    // Status line and headers, framed for a chunked body.
    bool begin(const char* status, const char* content_type, const char* extra_hdrs = "") {
        char h[256];
        const int n = snprintf(h, sizeof(h),
                               "HTTP/1.1 %s\r\nContent-Type: %s\r\n%sTransfer-Encoding: chunked\r\n\r\n",
                               status, content_type, extra_hdrs);
        if (n <= 0 || (size_t)n >= sizeof(h)) return fail("send_error");
        started_ = true;
        return piece(h, (size_t)n);
    }

    // One body chunk (len > 0), or the terminating chunk (buf null).
    bool chunk(const char* buf, size_t len) {
        if (!buf) return piece("0\r\n\r\n", 5);
        if (len == 0) return true;
        char hdr[20];
        const size_t h = bsend::chunk_header(len, hdr, sizeof(hdr));
        return h && piece(hdr, h) && piece(buf, len) && piece("\r\n", 2);
    }

    // After a clean stop between frames: the rest of the response (its
    // trailer) may still go out, ignoring stop(), for up to kCloseGraceUs.
    void closing() {
        if (!closing_) {
            closing_ = true;
            close_deadline_ = io_.now() + kCloseGraceUs;
        }
    }

    // A whole small response (an error): headers, body, end.
    bool reply(const char* status, const char* extra_hdrs, const char* body) {
        return begin(status, "application/json", extra_hdrs) && chunk(body, strlen(body)) && chunk(nullptr, 0);
    }

    bool ok() const { return reason_ == nullptr; }
    bool started() const { return started_; }
    const char* reason() const { return reason_; }   // why sending stopped (null while ok)
    uint32_t calls() const { return calls_; }

    // DiagJsonStream sink: (ctx, buf, len), buf null ends the response.
    static bool sink(void* ctx, const char* buf, size_t len) {
        return static_cast<Writer*>(ctx)->chunk(buf, len);
    }

private:
    bool fail(const char* why) {
        if (!reason_) reason_ = why;
        return false;
    }

    bool piece(const char* buf, size_t len) {
        if (reason_) return false;
        // Checked before the first call too: a piece never starts once the
        // thread is owed back.
        if (!closing_) {
            if (const char* why = io_.stop()) return fail(why);
        } else if (io_.now() >= close_deadline_) {
            return fail("timeout");
        }
        const int64_t deadline = closing_ ? close_deadline_ : io_.now() + kPieceDeadlineUs;
        auto send = [this](const char* b, size_t n) {
            ++calls_;
            return io_.send(b, n);
        };
        auto now = [this] { return io_.now(); };
        auto stop = [this]() -> const char* { return closing_ ? nullptr : io_.stop(); };
        const char* why = bsend::send_all(buf, len, send, now, stop, deadline);
        return why ? fail(why) : true;
    }

    Io& io_;
    const char* reason_ = nullptr;
    bool started_ = false;
    bool closing_ = false;
    int64_t close_deadline_ = 0;
    uint32_t calls_ = 0;
};

}  // namespace fct
