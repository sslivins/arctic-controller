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
once; on success the session owns it. `main/tests/httpd_fd/test_httpd_fd_ownership.c`
pins this: the native build (`main/tests/CMakeLists.txt`, no IDF needed)
compiles it twice, against this copy (`test_httpd_fd_ownership`) and against
the stock v6.1 sources in `main/tests/fixtures/idf_v6_1_httpd/`
(`test_httpd_fd_ownership_stock`, which shows the double close). That CMake
file also checks each fixture file against `idf_v6_1_manifest.txt`.

## When the guard runs

- At configure time (`idf.py build` in a new build directory, `idf.py
  reconfigure`), from `CMakeLists.txt`.
- On every build, before this component compiles: the
  `arctic_esp_http_server_guard` target runs the same script, so a build
  directory configured before IDF's files changed still fails.

`ARCTIC_PRINT_HASH` only works when you run the script yourself with `-P`;
builds never pass it. Before printing anything, the script checks that
`idf_v6_1_manifest.txt` still matches `ARCTIC_ESP_HTTP_SERVER_BASE_SHA256`,
so keep the two in step (they are, unless one was edited by hand).

## Updating to a new IDF (it still lacks the fix)

1. Copy the new IDF's `components/esp_http_server` over this directory,
   without `test_apps/`, keeping `README.md`, `idf_esp_http_server_guard.cmake`
   and `idf_v6_1_manifest.txt`. Re-apply the changes above (search the old
   copy for `Arctic`) and the guard block at the end of `CMakeLists.txt`.
2. Print the new IDF's hash and manifest (this works because the old
   manifest and pin still match each other):
   `cmake -DIDF_PATH=<new idf> -DARCTIC_PRINT_HASH=1 -P components/esp_http_server/idf_esp_http_server_guard.cmake`
   The first line is the hash; the rest is the manifest. Put the hash in
   `ARCTIC_ESP_HTTP_SERVER_BASE_SHA256` and the rest, one `path:sha256` per
   line, in `idf_v6_1_manifest.txt`, in the same commit.
3. Copy the same six stock files from the new IDF into
   `main/tests/fixtures/idf_v6_1_httpd/` (the list is `HTTPD_FIXTURE_FILES` in
   `main/tests/CMakeLists.txt`); the native build fails until they match the
   new manifest. If the new stock code no longer double-closes, the stock
   test's expectations (`FDT_STOCK_BASELINE` in the test) need updating too.
4. Run the native tests (`cmake -S main/tests ...`, see the repo's skill or
   CI's main-native-tests job) and a firmware build.

## Removing it (the IDF in use has both commits)

1. Delete this directory.
2. In `main/tests/CMakeLists.txt`, delete the "esp_http_server fd ownership
   (#466)" block (from `set(HTTPD_VENDORED ...)` to the
   `target_compile_definitions(test_httpd_fd_ownership_stock ...)` line), and
   delete `main/tests/httpd_fd/` and `main/tests/fixtures/idf_v6_1_httpd/`.
   The native build references all of these, so remove them together.
3. Run `idf.py reconfigure` in existing build directories (so they pick up
   IDF's own component again), then the native tests and a firmware build.