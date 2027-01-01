# components/esp_http_server (vendored ESP-IDF v6.1 + upstream fd-ownership fix)

This is a copy of `$IDF_PATH/components/esp_http_server` from ESP-IDF v6.1
(`fff9895c82d744c7237be8847347bdd1b07c6643`), without `test_apps/`. It
overrides IDF's own component (a project component with the same name wins),
so the plain HTTP servers and `esp_https_server` (which `REQUIRES
esp_http_server`) both build against it. `idf_esp_http_server_guard.cmake`
fails the build if IDF's copy changes (an IDF bump or a floating
`espressif/idf:v6.1` image), so this override can't silently build against
stale sources. `idf_v6_1_manifest.txt` is the per-file hash list behind the
guard's pinned hash.

Background: sslivins/arctic-controller #466. When a TLS handshake failed,
`httpd_sess_new()` deleted the session, which closed the socket, and then
`httpd_accept_conn()` closed the same descriptor number again. Anything that
had been given that number in between (another server's connection, the Wi-Fi
supervisor's ping socket) lost its socket, and the number then went to yet
another connection. Clients received other connections' bytes: plain HTTP
responses from port 80 on the TLS port, and ICMP echo bytes in an HTTPS
stream (`SSL: WRONG_VERSION_NUMBER`).

## Changes from upstream v6.1

Both are upstream on esp-idf `master` and are not on `release/v6.1`:

1. **`1571cb6e8` "Prevent double close of httpd file descriptor"**
   - `src/httpd_main.c`, `httpd_accept_conn()`: when `httpd_sess_new()` fails,
     return without closing; the session code owns the descriptor.
   - `src/httpd_sess.c`, `httpd_sess_new()`: the no-free-slot path closes the
     descriptor itself.
2. **`31eef42454f`** (follow-up to 1571cb6e8):
   - `src/httpd_sess.c`, `httpd_sess_new()`: the duplicate-record path closes
     the descriptor itself (without this, change 1 leaks it).
   - `include/esp_http_server.h`: the `open_fn` doc comment says who closes the
     socket when `open_fn` fails (`close_fn` if set, else the server).

Resulting ownership: each failure path closes the accepted descriptor exactly
once; on success the session owns it. `main/tests/test_httpd_fd_ownership.cpp`
pins this against both this copy and the stock v6.1 sources.

## Updating to a new IDF

1. If the new IDF has both commits, delete this directory and
   `main/tests/fixtures/idf_v6_1_httpd/`, and drop the ownership test's stock
   build.
2. Otherwise copy the new IDF's `components/esp_http_server` over this
   directory (without `test_apps/`), keeping `README.md`,
   `idf_esp_http_server_guard.cmake` and `idf_v6_1_manifest.txt`, re-apply the
   changes above (search for `Arctic`) and re-add the guard `include()` at the
   end of `CMakeLists.txt`.
3. Print the new hash and manifest, and paste them into
   `ARCTIC_ESP_HTTP_SERVER_BASE_SHA256` and `idf_v6_1_manifest.txt`:
   `cmake -DIDF_PATH=<idf> -DARCTIC_PRINT_HASH=1 -P idf_esp_http_server_guard.cmake`
4. Run `idf.py reconfigure` in existing build directories, then the host
   tests (`main/tests`).
