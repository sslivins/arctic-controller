/* Host stubs for compiling esp_http_server's httpd_main.c and httpd_sess.c as C
 * (main/tests/httpd_fd). Only what those two files and their headers use.
 * Values mirror the repository's sdkconfig. */
#pragma once
#define CONFIG_HTTPD_MAX_REQ_HDR_LEN 1024
#define CONFIG_HTTPD_MAX_URI_LEN 512
#define CONFIG_HTTPD_WS_SUPPORT 1
#define CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT 1
#define CONFIG_HTTPD_WS_POST_HANDSHAKE_CB_SUPPORT 1
#define CONFIG_LWIP_MAX_SOCKETS 24
#define CONFIG_LWIP_IPV6 1
#define CONFIG_LWIP_SO_REUSE 1
#define CONFIG_LWIP_UDP_RECVMBOX_SIZE 6
