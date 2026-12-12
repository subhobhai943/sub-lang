/* ============================================================================
 * SUB Language - Runtime TLS 1.2 / 1.3 Engine (Dynamic OpenSSL Loader)
 * File: src/include/sub_tls.h
 *
 * Loads OpenSSL (libssl.so.3 / libssl.so.1.1 / libssl.dylib / libssl-3-x64.dll)
 * dynamically at runtime via dlopen/LoadLibrary so SUB compiles cleanly on
 * every platform with zero build-time libssl-dev dependency while providing
 * real, production-grade TLS 1.2 / 1.3 servers (including mTLS) and verified
 * TLS/HTTPS clients.
 * ============================================================================ */

#ifndef SUB_TLS_H
#define SUB_TLS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns 1 if a compatible OpenSSL shared library is available, else 0. */
int sub_tls_available(void);

/* Returns the loaded OpenSSL version string, or "" if unavailable. */
const char *sub_tls_version(void);

/* Returns the last TLS error message on the current thread/process. */
const char *sub_tls_last_error(void);

/* Start a TLS 1.2+ server listening on host:port with PEM cert_path and key_path.
 * If client_ca_path is non-NULL and non-empty, enables mutual TLS (mTLS)
 * requiring and verifying client certificates against client_ca_path.
 * Returns a positive handle (>= 1) on success, or -1 on error. */
int sub_tls_listen(const char *host, int port,
                   const char *cert_path, const char *key_path,
                   const char *client_ca_path);

/* Accept a client TCP connection on server_handle and perform the TLS server
 * handshake. Returns a positive client TLS handle (>= 1) or -1 on error. */
int sub_tls_accept(int server_handle);

/* Connect a TLS 1.2+ client to host:port.
 * verify != 0 enforces certificate chain + hostname/IP verification (default).
 * ca_path (optional) loads a custom PEM CA bundle/cert instead of system CAs.
 * Returns a positive client TLS handle (>= 1) or -1 on error. */
int sub_tls_connect(const char *host, int port, int verify, const char *ca_path);

/* Upgrade an already-connected TCP client file descriptor (e.g., PostgreSQL
 * SSLRequest / STARTTLS) to TLS 1.2+. Takes ownership of fd on success
 * (sub_tls_close will close it); on failure, leaves fd open for the caller.
 * Returns a positive client TLS handle (>= 1) or -1 on error. */
int sub_tls_wrap_client_fd(int fd, const char *host, int verify, const char *ca_path);

/* Read up to max_bytes decrypted bytes into buf. Returns >0 bytes read,
 * 0 on clean EOF/close_notify, or -1 on error. */
long long sub_tls_read(int handle, char *buf, size_t max_bytes);

/* Write all len bytes over the encrypted TLS stream.
 * Returns len on success or -1 on error. */
long long sub_tls_write(int handle, const char *data, size_t len);

/* Gracefully shut down and close a TLS client or server handle.
 * Returns 1 if closed, 0 if handle was invalid/already closed. */
int sub_tls_close(int handle);

/* Return the local bound TCP port for a TLS server or client handle, or -1. */
int sub_tls_port(int handle);

/* Write remote peer "ip:port" into out (NUL-terminated). Returns 0 on success. */
int sub_tls_peer(int handle, char *out, size_t out_cap);

/* Query negotiated TLS protocol (e.g. "TLSv1.3") and cipher name.
 * Returns 0 on success, -1 on invalid/non-client handle. */
int sub_tls_info(int handle, char *proto_out, size_t proto_cap,
                 char *cipher_out, size_t cipher_cap);

/* Configure socket send/recv timeout in milliseconds on a TLS handle. */
int sub_tls_set_timeout(int handle, int timeout_ms);

/* Strip CR/LF control characters to prevent HTTP header injection.
 * Writes sanitized string to dst (NUL-terminated), returns length written. */
size_t sub_tls_sanitize_header_str(const char *src, char *dst, size_t dst_cap);

/* Cross-platform TCP sockets (POSIX + BSD + Windows Winsock2).
 * Kept in sub_tls.c so interpreter.c stays free of <windows.h> TokenType collisions. */
int sub_net_tcp_listen(const char *host, int port);
int sub_net_tcp_accept(int server_fd);
int sub_net_tcp_connect(const char *host, int port);
long long sub_net_tcp_read(int fd, char *buf, size_t max_bytes);
long long sub_net_tcp_write(int fd, const char *data, size_t len);
int sub_net_tcp_close(int fd);
int sub_net_tcp_peer(int fd, char *out, size_t out_cap);
int sub_net_tcp_port(int fd);

/* Cross-platform shell-free subprocess execution with stdout/stderr capture.
 * Returns 0 on launch/wait completion (sets *code_out, *out_buf, *err_buf),
 * or -1 if OS pipe/process setup failed (sets *err_buf to reason). */
int sub_os_exec_argv(char *const *argv, int argc, int *code_out,
                     char **out_buf, char **err_buf);

/* Cross-platform millisecond epoch clock (GetSystemTimeAsFileTime on Windows,
 * clock_gettime(CLOCK_REALTIME) on POSIX). */
long long sub_os_time_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* SUB_TLS_H */
