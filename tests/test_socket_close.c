// Copyright 2007 - 2021, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

/* Regression tests for socket close/open edge cases:
 * 1. amqp_tcp_socket_close() and amqp_ssl_socket_close() must reset sockfd to
 *    -1 even when amqp_os_socket_close() fails, preventing double-close or a
 *    NULL SSL_shutdown() dereference during amqp_destroy_connection().
 * 2. amqp_ssl_socket_open() must not leak self->ssl when timeout validation
 *    fails. */

#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/tcp_socket.h>
#ifdef WITH_SSL
#include <rabbitmq-c/ssl_socket.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef WITH_SSL
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

#include "amqp_socket.h"

static void die(const char *msg) {
  fprintf(stderr, "%s\n", msg);
  abort();
}

static void test_tcp_failed_close_resets_sockfd(void) {
  amqp_connection_state_t conn = amqp_new_connection();
  amqp_socket_t *sock;
  int fd;
  int rc;

  if (conn == NULL) {
    die("amqp_new_connection failed");
  }
  sock = amqp_tcp_socket_new(conn);
  if (sock == NULL) {
    die("amqp_tcp_socket_new failed");
  }

  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    die("socket failed");
  }
  amqp_tcp_socket_set_sockfd(sock, fd);
  if (close(fd) != 0) {
    die("close failed");
  }

  rc = amqp_socket_close(sock, AMQP_SC_NONE);
  if (rc != AMQP_STATUS_SOCKET_ERROR) {
    fprintf(stderr, "expected AMQP_STATUS_SOCKET_ERROR (%d), got %d (%s)\n",
            AMQP_STATUS_SOCKET_ERROR, rc, amqp_error_string2(rc));
    abort();
  }
  if (amqp_socket_get_sockfd(sock) != -1) {
    fprintf(stderr, "expected sockfd -1 after failed close, got %d\n",
            amqp_socket_get_sockfd(sock));
    abort();
  }

  rc = amqp_socket_close(sock, AMQP_SC_NONE);
  if (rc != AMQP_STATUS_SOCKET_CLOSED) {
    fprintf(stderr, "expected AMQP_STATUS_SOCKET_CLOSED (%d), got %d (%s)\n",
            AMQP_STATUS_SOCKET_CLOSED, rc, amqp_error_string2(rc));
    abort();
  }

  amqp_destroy_connection(conn);
}

#ifdef WITH_SSL

#define ACCEPT_TIMEOUT_MS 5000
#define SERVER_TIMEOUT_SEC 30
#define SERVER_OK 0
#define SERVER_SETUP_FAILED 2
#define SERVER_NO_CLIENT 3

static EVP_PKEY *make_key(void) {
  EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
  EVP_PKEY *key = NULL;

  if (ctx == NULL || EVP_PKEY_keygen_init(ctx) != 1 ||
      EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) != 1 ||
      EVP_PKEY_keygen(ctx, &key) != 1) {
    die("failed to generate test key");
  }
  EVP_PKEY_CTX_free(ctx);
  return key;
}

static X509 *make_cert(EVP_PKEY *key) {
  X509 *cert = X509_new();
  X509_NAME *name = X509_NAME_new();

  if (cert == NULL || name == NULL) {
    die("failed to allocate certificate");
  }
  if (X509_set_version(cert, 2) != 1 ||
      ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) != 1 ||
      X509_gmtime_adj(X509_getm_notBefore(cert), -60 * 60) == NULL ||
      X509_gmtime_adj(X509_getm_notAfter(cert), 24 * 60 * 60) == NULL ||
      X509_set_pubkey(cert, key) != 1 ||
      X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                 (const unsigned char *)"localhost", -1, -1,
                                 0) != 1 ||
      X509_set_subject_name(cert, name) != 1 ||
      X509_set_issuer_name(cert, name) != 1 ||
      X509_sign(cert, key, EVP_sha256()) == 0) {
    die("failed to build certificate");
  }
  X509_NAME_free(name);
  return cert;
}

static int listen_loopback(int *port_out) {
  struct sockaddr_in addr;
  struct sockaddr_in bound;
  socklen_t bound_len = sizeof(bound);
  int fd;

  fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;

  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
      listen(fd, 1) != 0 ||
      getsockname(fd, (struct sockaddr *)&bound, &bound_len) != 0) {
    close(fd);
    return -1;
  }
  *port_out = ntohs(bound.sin_port);
  return fd;
}

static void tls_server(int listen_fd, X509 *cert, EVP_PKEY *key) {
  SSL_CTX *ctx;
  struct pollfd pfd;
  int fd;
  SSL *ssl;
  char buf;

  signal(SIGPIPE, SIG_IGN);
  alarm(SERVER_TIMEOUT_SEC);

  ctx = SSL_CTX_new(TLS_server_method());
  if (ctx == NULL || SSL_CTX_use_certificate(ctx, cert) != 1 ||
      SSL_CTX_use_PrivateKey(ctx, key) != 1) {
    close(listen_fd);
    _exit(SERVER_SETUP_FAILED);
  }

  pfd.fd = listen_fd;
  pfd.events = POLLIN;
  pfd.revents = 0;
  if (poll(&pfd, 1, ACCEPT_TIMEOUT_MS) <= 0) {
    close(listen_fd);
    SSL_CTX_free(ctx);
    _exit(SERVER_NO_CLIENT);
  }
  fd = accept(listen_fd, NULL, NULL);
  close(listen_fd);
  if (fd < 0) {
    SSL_CTX_free(ctx);
    _exit(SERVER_NO_CLIENT);
  }

  ssl = SSL_new(ctx);
  if (ssl == NULL) {
    close(fd);
    SSL_CTX_free(ctx);
    _exit(SERVER_SETUP_FAILED);
  }
  SSL_set_fd(ssl, fd);
  if (SSL_accept(ssl) == 1) {
    (void)SSL_read(ssl, &buf, 1);
  }
  SSL_shutdown(ssl);
  SSL_free(ssl);
  close(fd);
  SSL_CTX_free(ctx);
  _exit(SERVER_OK);
}

static void test_ssl_failed_close_does_not_crash_on_destroy(void) {
  EVP_PKEY *key;
  X509 *cert;
  int listen_fd;
  int port = 0;
  pid_t pid;
  int status = 0;
  amqp_connection_state_t conn;
  amqp_socket_t *sock;
  int rc;
  int fd;

  listen_fd = listen_loopback(&port);
  if (listen_fd < 0) {
    die("listen_loopback failed");
  }
  key = make_key();
  cert = make_cert(key);

  pid = fork();
  if (pid < 0) {
    die("fork failed");
  }
  if (pid == 0) {
    tls_server(listen_fd, cert, key);
  }
  close(listen_fd);
  X509_free(cert);
  EVP_PKEY_free(key);

  conn = amqp_new_connection();
  if (conn == NULL) {
    die("amqp_new_connection failed");
  }
  sock = amqp_ssl_socket_new(conn);
  if (sock == NULL) {
    die("amqp_ssl_socket_new failed");
  }
  amqp_ssl_socket_set_verify_peer(sock, 0);
  amqp_ssl_socket_set_verify_hostname(sock, 0);

  rc = amqp_socket_open(sock, "127.0.0.1", port);
  if (rc != AMQP_STATUS_OK) {
    fprintf(stderr, "amqp_socket_open failed: %d (%s)\n", rc,
            amqp_error_string2(rc));
    abort();
  }

  fd = amqp_socket_get_sockfd(sock);
  if (fd < 0 || close(fd) != 0) {
    die("close(ssl sockfd) failed");
  }

  rc = amqp_socket_close(sock, AMQP_SC_FORCE);
  if (rc != AMQP_STATUS_SOCKET_ERROR) {
    fprintf(stderr, "expected AMQP_STATUS_SOCKET_ERROR (%d), got %d (%s)\n",
            AMQP_STATUS_SOCKET_ERROR, rc, amqp_error_string2(rc));
    abort();
  }
  if (amqp_socket_get_sockfd(sock) != -1) {
    fprintf(stderr, "expected ssl sockfd -1 after failed close, got %d\n",
            amqp_socket_get_sockfd(sock));
    abort();
  }

  /* With sockfd reset to -1 above, amqp_ssl_socket_delete() skips a second
   * close attempt and does not call SSL_shutdown(NULL) (which crashes older
   * OpenSSL versions, though newer OpenSSL 3.x may tolerate NULL). */
  amqp_destroy_connection(conn);

  if (waitpid(pid, &status, 0) != pid) {
    die("waitpid failed");
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != SERVER_OK) {
    fprintf(stderr, "test server failed with status 0x%x\n", (unsigned)status);
    abort();
  }
}

/* Acts as a smoke test normally; catches the SSL_new() leak when built with
 * LeakSanitizer / AddressSanitizer. */
static void test_ssl_open_invalid_timeout_no_leak(void) {
  amqp_connection_state_t conn = amqp_new_connection();
  amqp_socket_t *sock;
  struct timeval neg_tv = {-1, 0};
  int rc;

  if (conn == NULL) {
    die("amqp_new_connection failed");
  }
  sock = amqp_ssl_socket_new(conn);
  if (sock == NULL) {
    die("amqp_ssl_socket_new failed");
  }

  rc = amqp_socket_open_noblock(sock, "127.0.0.1", 1, &neg_tv);
  if (rc != AMQP_STATUS_INVALID_PARAMETER) {
    fprintf(stderr,
            "expected AMQP_STATUS_INVALID_PARAMETER (%d), got %d (%s)\n",
            AMQP_STATUS_INVALID_PARAMETER, rc, amqp_error_string2(rc));
    abort();
  }

  amqp_destroy_connection(conn);
}

#endif /* WITH_SSL */

int main(void) {
  test_tcp_failed_close_resets_sockfd();
#ifdef WITH_SSL
  test_ssl_failed_close_does_not_crash_on_destroy();
  test_ssl_open_invalid_timeout_no_leak();
#endif
  printf("socket close tests passed\n");
  return 0;
}
