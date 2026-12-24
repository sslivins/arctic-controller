// Bounded socket sends for long streamed responses.
//
// IDF's httpd_resp_send_chunk() loops its transport until every byte is
// taken, so a client that drains a few bytes at a time can hold the caller
// for as long as it keeps trickling: one send_wait_timeout per partial write.
// The fault-capture download runs on the shared slow_req worker, which a
// screenshot may be waiting for, so each piece goes through send_all()
// instead: one transport call at a time on a socket with a short send
// timeout, checking the caller's stop conditions and a per-piece deadline
// before every call.
//
// Pure (no IDF), so the policy is covered by native tests.
#pragma once

#include <cstddef>
#include <cstdint>

namespace bsend {

// What one transport call did.
//   > 0  bytes accepted
//   0    timed out with nothing accepted (retry the same bytes; TLS needs the
//        same arguments again after WANT_WRITE)
//   < 0  hard error
//
// send(const char* buf, size_t len) -> int
// now() -> int64_t microseconds
// stop() -> const char* reason to stop now, or nullptr
//
// Returns nullptr when every byte was sent, otherwise why it stopped:
// "send_error", "timeout" (deadline_us passed) or stop()'s reason.
template <class Send, class Now, class Stop>
const char* send_all(const char* buf, size_t len, Send&& send, Now&& now, Stop&& stop, int64_t deadline_us)
{
    while (len > 0) {
        // Before every transport call, the first included: stop if the
        // caller must (a waiting request, shutdown) or the piece has run too
        // long. One call then costs at most the socket's send timeout.
        if (const char* why = stop()) return why;
        if (now() > deadline_us) return "timeout";
        const int r = send(buf, len);
        if (r < 0) return "send_error";
        if (r > 0) {
            const size_t took = (size_t)r > len ? len : (size_t)r;
            buf += took;
            len -= took;
        }
    }
    return nullptr;
}

// Chunked-transfer framing for one piece: "<hex len>\r\n". Returns the
// header length written to out, 0 if it doesn't fit (cap 18 always does).
inline size_t chunk_header(size_t len, char* out, size_t cap)
{
    char tmp[16];
    size_t n = 0;
    do {
        const unsigned d = (unsigned)(len & 0xF);
        tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        len >>= 4;
    } while (len && n < sizeof(tmp));
    if (n + 2 > cap) return 0;
    for (size_t i = 0; i < n; ++i) out[i] = tmp[n - 1 - i];
    out[n] = '\r';
    out[n + 1] = '\n';
    return n + 2;
}

}  // namespace bsend
