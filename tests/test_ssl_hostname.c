// Copyright 2007 - 2021, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

/* Regression test for TLS hostname verification when the client connects to
 * an IP address. DNS matching must not accept a certificate whose DNS SAN or
 * subject CN is merely the textual form of that address, and a certificate
 * that identifies the host with an iPAddress SAN must be accepted. */

#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/ssl_socket.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
int main(void) { return 0; }
#else

#include <netdb.h>
#include <netinet/in.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* How long the test server waits for the client before giving up. */
#define ACCEPT_TIMEOUT_MS 5000
#define SERVER_TIMEOUT_SEC 30

/* Exit codes of the test server process. */
#define SERVER_OK 0
#define SERVER_SETUP_FAILED 2
#define SERVER_NO_CLIENT 3

static void die(const char *msg) {
  fprintf(stderr, "%s\n", msg);
  abort();
}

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

static void add_san(X509 *cert, int type, const char *value) {
  GENERAL_NAMES *names = sk_GENERAL_NAME_new_null();
  GENERAL_NAME *name = a2i_GENERAL_NAME(NULL, NULL, NULL, type, value, 0);

  if (names == NULL || name == NULL || sk_GENERAL_NAME_push(names, name) <= 0 ||
      X509_add1_ext_i2d(cert, NID_subject_alt_name, names, 0, 0) != 1) {
    die("failed to add SAN");
  }
  sk_GENERAL_NAME_pop_free(names, GENERAL_NAME_free);
}

/* Creates a short-lived self-signed certificate, which is also its own trust
 * anchor. san_type is GEN_IPADD, GEN_DNS, or -1 for a certificate with no
 * subjectAltName. */
static X509 *make_cert(EVP_PKEY *key, const char *cn, int san_type,
                       const char *san) {
  X509 *cert = X509_new();
  X509_NAME *name = X509_NAME_new();
  BASIC_CONSTRAINTS *bc = BASIC_CONSTRAINTS_new();

  if (cert == NULL || name == NULL || bc == NULL) {
    die("failed to allocate certificate");
  }
  bc->ca = 0xff;
  if (X509_set_version(cert, 2) != 1 ||
      ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) != 1 ||
      X509_gmtime_adj(X509_getm_notBefore(cert), -60 * 60) == NULL ||
      X509_gmtime_adj(X509_getm_notAfter(cert), 24 * 60 * 60) == NULL ||
      X509_set_pubkey(cert, key) != 1 ||
      X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                 (const unsigned char *)cn, -1, -1, 0) != 1 ||
      X509_set_subject_name(cert, name) != 1 ||
      X509_set_issuer_name(cert, name) != 1 ||
      X509_add1_ext_i2d(cert, NID_basic_constraints, bc, 1, 0) != 1) {
    die("failed to build certificate");
  }
  X509_NAME_free(name);
  BASIC_CONSTRAINTS_free(bc);
  if (san_type >= 0) {
    add_san(cert, san_type, san);
  }
  if (X509_sign(cert, key, EVP_sha256()) == 0) {
    die("failed to sign certificate");
  }
  return cert;
}

/* Writes cert to a new temporary file for amqp_ssl_socket_set_cacert(). */
static void write_cert(X509 *cert, char *path) {
  int fd = mkstemp(path);
  FILE *fp;

  if (fd < 0) {
    die("mkstemp failed");
  }
  fp = fdopen(fd, "w");
  if (fp == NULL || PEM_write_X509(fp, cert) != 1 || fclose(fp) != 0) {
    unlink(path);
    die("failed to write temp pem");
  }
}

/* Listens on an ephemeral port on one of the addresses host resolves to, so
 * that the client, which tries every address in turn, can reach it. */
static int listen_local(const char *host, int *port_out) {
  struct addrinfo hint;
  struct addrinfo *list;
  struct addrinfo *addr;
  int fd = -1;

  memset(&hint, 0, sizeof(hint));
  hint.ai_family = AF_UNSPEC;
  hint.ai_socktype = SOCK_STREAM;
  hint.ai_protocol = IPPROTO_TCP;
  if (getaddrinfo(host, NULL, &hint, &list) != 0) {
    return -1;
  }
  for (addr = list; addr != NULL; addr = addr->ai_next) {
    struct sockaddr_storage bound;
    socklen_t bound_len = sizeof(bound);

    fd = socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
    if (fd < 0) {
      continue;
    }
    if (bind(fd, addr->ai_addr, addr->ai_addrlen) == 0 && listen(fd, 1) == 0 &&
        getsockname(fd, (struct sockaddr *)&bound, &bound_len) == 0) {
      if (bound.ss_family == AF_INET6) {
        *port_out = ntohs(((struct sockaddr_in6 *)&bound)->sin6_port);
      } else {
        *port_out = ntohs(((struct sockaddr_in *)&bound)->sin_port);
      }
      break;
    }
    close(fd);
    fd = -1;
  }
  freeaddrinfo(list);
  return fd;
}

static void tls_server(int listen_fd, X509 *cert, EVP_PKEY *key) {
  SSL_CTX *ctx;
  struct pollfd pfd;
  int fd;
  SSL *ssl;

  /* The client closes the connection early when it rejects the certificate. */
  signal(SIGPIPE, SIG_IGN);
  alarm(SERVER_TIMEOUT_SEC);

  ctx = SSL_CTX_new(TLS_server_method());
  if (ctx == NULL || SSL_CTX_use_certificate(ctx, cert) != 1 ||
      SSL_CTX_use_PrivateKey(ctx, key) != 1) {
    _exit(SERVER_SETUP_FAILED);
  }

  /* Do not wait forever if the client fails before it connects. */
  pfd.fd = listen_fd;
  pfd.events = POLLIN;
  pfd.revents = 0;
  if (poll(&pfd, 1, ACCEPT_TIMEOUT_MS) <= 0) {
    _exit(SERVER_NO_CLIENT);
  }
  fd = accept(listen_fd, NULL, NULL);
  if (fd < 0) {
    _exit(SERVER_NO_CLIENT);
  }
  ssl = SSL_new(ctx);
  if (ssl == NULL) {
    _exit(SERVER_SETUP_FAILED);
  }
  SSL_set_fd(ssl, fd);
  SSL_accept(ssl);
  SSL_shutdown(ssl);
  SSL_free(ssl);
  close(fd);
  SSL_CTX_free(ctx);
  _exit(SERVER_OK);
}

static int try_open(const char *host, int port, const char *cacert) {
  amqp_connection_state_t conn = amqp_new_connection();
  amqp_socket_t *sock;
  int rc;

  if (conn == NULL) {
    die("amqp_new_connection failed");
  }
  sock = amqp_ssl_socket_new(conn);
  if (sock == NULL) {
    die("amqp_ssl_socket_new failed");
  }
  rc = amqp_ssl_socket_set_cacert(sock, cacert);
  if (rc == AMQP_STATUS_OK) {
    rc = amqp_socket_open(sock, host, port);
  }
  amqp_destroy_connection(conn);
  return rc;
}

/* Connects to host, which is served a certificate with the given subject CN
 * and subjectAltName. Returns 0 if the case could not run because host has no
 * usable loopback address. */
static int expect_open(const char *label, const char *host, const char *cn,
                       int san_type, const char *san, int expect_ok) {
  char cacert[] = "/tmp/rabbitmq-c-ssl-hostname-XXXXXX";
  EVP_PKEY *key;
  X509 *cert;
  int listen_fd;
  int port;
  pid_t pid;
  int rc;
  int status;

  listen_fd = listen_local(host, &port);
  if (listen_fd < 0) {
    return 0;
  }

  key = make_key();
  cert = make_cert(key, cn, san_type, san);
  write_cert(cert, cacert);

  pid = fork();
  if (pid < 0) {
    unlink(cacert);
    die("fork failed");
  }
  if (pid == 0) {
    tls_server(listen_fd, cert, key);
  }
  close(listen_fd);

  rc = try_open(host, port, cacert);
  unlink(cacert);
  X509_free(cert);
  EVP_PKEY_free(key);

  if (waitpid(pid, &status, 0) != pid) {
    die("waitpid failed");
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != SERVER_OK) {
    fprintf(stderr,
            "%s: test server failed (status 0x%x), client got %d (%s)\n", label,
            (unsigned)status, rc, amqp_error_string2(rc));
    abort();
  }

  if (expect_ok) {
    if (rc != AMQP_STATUS_OK) {
      fprintf(stderr, "%s: expected success, got %d (%s)\n", label, rc,
              amqp_error_string2(rc));
      abort();
    }
  } else if (rc != AMQP_STATUS_SSL_HOSTNAME_VERIFY_FAILED) {
    fprintf(stderr, "%s: expected hostname verification failure, got %d (%s)\n",
            label, rc, amqp_error_string2(rc));
    abort();
  }
  return 1;
}

static void require_open(const char *label, const char *host, const char *cn,
                         int san_type, const char *san, int expect_ok) {
  if (!expect_open(label, host, cn, san_type, san, expect_ok)) {
    fprintf(stderr, "%s: failed to listen on %s\n", label, host);
    abort();
  }
}

int main(void) {
  require_open("ip address with iPAddress SAN", "127.0.0.1", "test", GEN_IPADD,
               "127.0.0.1", 1);
  require_open("ip address with another iPAddress SAN", "127.0.0.1", "test",
               GEN_IPADD, "127.0.0.2", 0);
  require_open("ip address with DNS SAN of the same text", "127.0.0.1", "test",
               GEN_DNS, "127.0.0.1", 0);
  require_open("ip address with CN of the same text and no SAN", "127.0.0.1",
               "127.0.0.1", -1, NULL, 0);
  require_open("dns hostname still matches DNS SAN", "localhost", "test",
               GEN_DNS, "localhost", 1);
  require_open("dns hostname still matches CN without SAN", "localhost",
               "localhost", -1, NULL, 1);

  if (!expect_open("ipv6 address with iPAddress SAN", "::1", "test", GEN_IPADD,
                   "::1", 1)) {
    printf("no IPv6 loopback, skipping IPv6 cases\n");
  } else {
    require_open("ipv6 address with another iPAddress SAN", "::1", "test",
                 GEN_IPADD, "::2", 0);
    require_open("ipv6 address with DNS SAN of the same text", "::1", "test",
                 GEN_DNS, "::1", 0);
  }

  printf("ssl hostname tests passed\n");
  return 0;
}

#endif
