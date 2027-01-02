// Copyright 2007 - 2027, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

/* Regression tests for amqp_try_recv():
 * 1. AMQP_FRAME_HEARTBEAT frames must be discarded (not queued onto
 *    first_queued_frame) while non-heartbeat frames are still queued in order.
 * 2. Multiple buffered records (e.g., TLS records returned one per SSL_read())
 *    must be drained in a single amqp_try_recv() call, bounded by
 *    sock_inbound_buffer.len.
 * 3. With no data ready, amqp_try_recv() returns AMQP_STATUS_TIMEOUT.
 * 4. Over TLS, a heartbeat followed by close_notify surfaces
 *    AMQP_STATUS_CONNECTION_CLOSED without queueing the heartbeat. */

#include "amqp_private.h"
#include "amqp_socket.h"
#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/framing.h>
#ifdef WITH_SSL
#include <rabbitmq-c/ssl_socket.h>
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#else
#include <sys/time.h>
#endif

static const uint8_t heartbeat_frame[8] = {
    AMQP_FRAME_HEARTBEAT, 0, 0, 0, 0, 0, 0, AMQP_FRAME_END};

static void die(const char *msg) {
  fprintf(stderr, "%s\n", msg);
  abort();
}

enum { MAX_MOCK_CHUNKS = 8 };

struct mock_chunk {
  const uint8_t *data;
  size_t len;
};

struct mock_socket_t {
  const struct amqp_socket_class_t *klass;
  struct mock_chunk chunks[MAX_MOCK_CHUNKS];
  size_t num_chunks;
  size_t next_chunk;
  int repeat_first;
  size_t recv_calls;
};

static ssize_t mock_socket_send(AMQP_UNUSED void *base,
                                AMQP_UNUSED const void *buf, size_t len,
                                AMQP_UNUSED int flags) {
  return (ssize_t)len;
}

static ssize_t mock_socket_recv(void *base, void *buf, size_t len,
                                AMQP_UNUSED int flags) {
  struct mock_socket_t *self = (struct mock_socket_t *)base;
  const struct mock_chunk *c;
  size_t n;

  self->recv_calls++;
  if (self->repeat_first) {
    c = &self->chunks[0];
  } else {
    if (self->next_chunk >= self->num_chunks) {
      return AMQP_STATUS_TIMEOUT;
    }
    c = &self->chunks[self->next_chunk++];
  }
  n = c->len < len ? c->len : len;
  memcpy(buf, c->data, n);
  return (ssize_t)n;
}

static int mock_socket_open(AMQP_UNUSED void *base,
                            AMQP_UNUSED const char *host, AMQP_UNUSED int port,
                            AMQP_UNUSED const struct timeval *timeout) {
  return AMQP_STATUS_OK;
}

static int mock_socket_close(AMQP_UNUSED void *base,
                             AMQP_UNUSED amqp_socket_close_enum force) {
  return AMQP_STATUS_OK;
}

/* recv_with_timeout() maps any negative recv result to
 * AMQP_STATUS_CONNECTION_CLOSED when get_sockfd() returns -1. Returning a
 * non-open positive sentinel lets mock_socket_recv() return
 * AMQP_STATUS_TIMEOUT directly without referencing stdin (0); amqp_poll() is
 * never invoked by these mock tests. */
static int mock_socket_get_sockfd(AMQP_UNUSED void *base) { return 999999; }

static void mock_socket_delete(void *base) { free(base); }

static const struct amqp_socket_class_t mock_socket_class = {
    mock_socket_send,  mock_socket_recv,       mock_socket_open,
    mock_socket_close, mock_socket_get_sockfd, mock_socket_delete};

static void set_conn_idle(amqp_connection_state_t conn) {
  conn->state = CONNECTION_STATE_IDLE;
  conn->target_size = HEADER_SIZE;
  conn->inbound_offset = 0;
  conn->inbound_buffer.bytes = conn->header_buffer;
  conn->inbound_buffer.len = sizeof(conn->header_buffer);
  if (amqp_tune_connection(conn, 0, AMQP_DEFAULT_FRAME_SIZE, 60) !=
      AMQP_STATUS_OK) {
    die("amqp_tune_connection failed");
  }
}

static amqp_connection_state_t new_mock_conn(struct mock_socket_t **out_sock) {
  amqp_connection_state_t conn = amqp_new_connection();
  struct mock_socket_t *sock = calloc(1, sizeof(*sock));

  if (conn == NULL || sock == NULL) {
    die("allocation failed");
  }
  sock->klass = &mock_socket_class;
  amqp_set_socket(conn, (amqp_socket_t *)sock);
  set_conn_idle(conn);
  *out_sock = sock;
  return conn;
}

static size_t encode_connection_blocked(uint8_t *out, size_t out_cap,
                                        const char *reason) {
  size_t rlen = strlen(reason);
  size_t payload_len = 4 + 1 + rlen;

  if (out_cap < 7 + payload_len + 1) {
    die("buffer too small");
  }
  out[0] = AMQP_FRAME_METHOD;
  amqp_e16(0, out + 1);
  amqp_e32((uint32_t)payload_len, out + 3);
  amqp_e32(AMQP_CONNECTION_BLOCKED_METHOD, out + 7);
  out[11] = (uint8_t)rlen;
  memcpy(out + 12, reason, rlen);
  out[12 + rlen] = AMQP_FRAME_END;
  return 13 + rlen;
}

static void test_mock_discards_heartbeats_and_queues_method(void) {
  static const char reason[] = "low memory";
  uint8_t two_hb[16];
  uint8_t blocked[64];
  size_t blocked_len;
  struct mock_socket_t *sock = NULL;
  amqp_connection_state_t conn = new_mock_conn(&sock);
  amqp_frame_t frame;
  amqp_connection_blocked_t *decoded;
  struct timeval zero_tv = {0, 0};
  int res;

  memcpy(two_hb, heartbeat_frame, 8);
  memcpy(two_hb + 8, heartbeat_frame, 8);
  blocked_len = encode_connection_blocked(blocked, sizeof(blocked), reason);

  sock->chunks[0].data = two_hb;
  sock->chunks[0].len = sizeof(two_hb);
  sock->chunks[1].data = two_hb;
  sock->chunks[1].len = sizeof(two_hb);
  sock->chunks[2].data = blocked;
  sock->chunks[2].len = blocked_len;
  sock->num_chunks = 3;

  res = amqp_try_recv(conn);
  if (res != AMQP_STATUS_OK) {
    fprintf(stderr, "expected AMQP_STATUS_OK, got %d (%s)\n", res,
            amqp_error_string2(res));
    abort();
  }
  if (conn->first_queued_frame == NULL ||
      conn->first_queued_frame->next != NULL) {
    die("expected exactly one queued non-heartbeat frame");
  }

  res = amqp_simple_wait_frame_noblock(conn, &frame, &zero_tv);
  if (res != AMQP_STATUS_OK || frame.frame_type != AMQP_FRAME_METHOD ||
      frame.payload.method.id != AMQP_CONNECTION_BLOCKED_METHOD) {
    fprintf(stderr, "unexpected frame: res=%d type=%d id=0x%x\n", res,
            (int)frame.frame_type, (unsigned)frame.payload.method.id);
    abort();
  }
  decoded = frame.payload.method.decoded;
  if (decoded == NULL || decoded->reason.len != sizeof(reason) - 1 ||
      memcmp(decoded->reason.bytes, reason, sizeof(reason) - 1) != 0) {
    die("decoded connection.blocked reason mismatch");
  }

  amqp_destroy_connection(conn);
}

static void test_mock_drain_bounded(void) {
  struct mock_socket_t *sock = NULL;
  amqp_connection_state_t conn = new_mock_conn(&sock);
  size_t expected_calls =
      (conn->sock_inbound_buffer.len + sizeof(heartbeat_frame) - 1) /
      sizeof(heartbeat_frame);
  int res;

  sock->chunks[0].data = heartbeat_frame;
  sock->chunks[0].len = sizeof(heartbeat_frame);
  sock->num_chunks = 1;
  sock->repeat_first = 1;

  res = amqp_try_recv(conn);
  if (res != AMQP_STATUS_OK) {
    fprintf(stderr, "expected AMQP_STATUS_OK, got %d (%s)\n", res,
            amqp_error_string2(res));
    abort();
  }
  if (conn->first_queued_frame != NULL) {
    die("expected no queued frames after draining heartbeats");
  }
  if (sock->recv_calls != expected_calls) {
    fprintf(stderr, "expected %zu recv calls, got %zu\n", expected_calls,
            sock->recv_calls);
    abort();
  }

  amqp_destroy_connection(conn);
}

static void test_mock_no_data_timeout(void) {
  struct mock_socket_t *sock = NULL;
  amqp_connection_state_t conn = new_mock_conn(&sock);
  int res;

  res = amqp_try_recv(conn);
  if (res != AMQP_STATUS_TIMEOUT) {
    fprintf(stderr, "expected AMQP_STATUS_TIMEOUT, got %d (%s)\n", res,
            amqp_error_string2(res));
    abort();
  }

  amqp_destroy_connection(conn);
}

#if defined(WITH_SSL) && !defined(_WIN32)

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define ACCEPT_TIMEOUT_MS 5000
#define SERVER_TIMEOUT_SEC 30
#define SERVER_OK 0
#define SERVER_SETUP_FAILED 2
#define SERVER_NO_CLIENT 3
#define SERVER_WRITE_FAILED 4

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

static void tls_server(int listen_fd, X509 *cert, EVP_PKEY *key, int ready_wr,
                       int done_rd, int num_records, int close_immediately) {
  SSL_CTX *ctx;
  struct pollfd pfd;
  int fd;
  SSL *ssl;
  int i;
  char b = 1;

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
  {
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  }

  ssl = SSL_new(ctx);
  if (ssl == NULL) {
    close(fd);
    SSL_CTX_free(ctx);
    _exit(SERVER_SETUP_FAILED);
  }
  SSL_set_fd(ssl, fd);
  if (SSL_accept(ssl) != 1) {
    SSL_free(ssl);
    close(fd);
    SSL_CTX_free(ctx);
    _exit(SERVER_SETUP_FAILED);
  }

  for (i = 0; i < num_records; i++) {
    if (SSL_write(ssl, heartbeat_frame, sizeof(heartbeat_frame)) !=
        (int)sizeof(heartbeat_frame)) {
      SSL_free(ssl);
      close(fd);
      SSL_CTX_free(ctx);
      _exit(SERVER_WRITE_FAILED);
    }
  }

  if (close_immediately) {
    SSL_shutdown(ssl);
    SSL_free(ssl);
    close(fd);
    SSL_CTX_free(ctx);
    if (write(ready_wr, &b, 1) != 1) {
      close(ready_wr);
      close(done_rd);
      _exit(SERVER_WRITE_FAILED);
    }
    close(ready_wr);
    close(done_rd);
    _exit(SERVER_OK);
  }

  if (write(ready_wr, &b, 1) != 1) {
    SSL_free(ssl);
    close(fd);
    SSL_CTX_free(ctx);
    close(ready_wr);
    close(done_rd);
    _exit(SERVER_WRITE_FAILED);
  }
  close(ready_wr);
  while (read(done_rd, &b, 1) > 0) {
  }
  close(done_rd);

  SSL_shutdown(ssl);
  SSL_free(ssl);
  close(fd);
  SSL_CTX_free(ctx);
  _exit(SERVER_OK);
}

static void wait_for_ready_and_bytes(int ready_rd, int sockfd, int min_bytes) {
  struct pollfd pfd;
  char b;
  int tries;
  int prev_avail = -1;
  int stable = 0;

  pfd.fd = ready_rd;
  pfd.events = POLLIN;
  pfd.revents = 0;
  if (poll(&pfd, 1, ACCEPT_TIMEOUT_MS) <= 0 || read(ready_rd, &b, 1) != 1) {
    die("timed out waiting for TLS server ready signal");
  }

  for (tries = 0; tries < 50; tries++) {
    int avail = 0;
    if (ioctl(sockfd, FIONREAD, &avail) == 0 && avail >= min_bytes) {
      if (avail == prev_avail) {
        stable++;
        if (stable >= 2) {
          break;
        }
      } else {
        stable = 0;
        prev_avail = avail;
      }
    }
    usleep(10000);
  }
}

static void run_tls_test(int num_records, int close_immediately) {
  EVP_PKEY *key;
  X509 *cert;
  int listen_fd;
  int port = 0;
  int ready_pipe[2];
  int done_pipe[2];
  pid_t pid;
  int status = 0;
  amqp_connection_state_t conn;
  amqp_socket_t *sock;
  int res;

  listen_fd = listen_loopback(&port);
  if (listen_fd < 0 || pipe(ready_pipe) != 0 || pipe(done_pipe) != 0) {
    die("failed to set up TLS test sockets/pipes");
  }
  key = make_key();
  cert = make_cert(key);

  pid = fork();
  if (pid < 0) {
    die("fork failed");
  }
  if (pid == 0) {
    close(ready_pipe[0]);
    close(done_pipe[1]);
    tls_server(listen_fd, cert, key, ready_pipe[1], done_pipe[0], num_records,
               close_immediately);
  }
  close(listen_fd);
  close(ready_pipe[1]);
  close(done_pipe[0]);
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

  res = amqp_socket_open(sock, "127.0.0.1", port);
  if (res != AMQP_STATUS_OK) {
    fprintf(stderr, "amqp_socket_open failed: %d (%s)\n", res,
            amqp_error_string2(res));
    abort();
  }
  set_conn_idle(conn);

  /* Each 8-byte AMQP heartbeat occupies ~30 bytes in a TLS record; TLS 1.3
   * NewSessionTicket records arrive ahead of them, so waiting for the ready
   * pipe plus a stable FIONREAD count ensures all records have arrived. */
  wait_for_ready_and_bytes(ready_pipe[0], amqp_socket_get_sockfd(sock),
                           num_records * 30);
  close(ready_pipe[0]);

  res = amqp_try_recv(conn);
  if (close_immediately) {
    if (res != AMQP_STATUS_CONNECTION_CLOSED) {
      fprintf(stderr,
              "expected AMQP_STATUS_CONNECTION_CLOSED (%d), got %d (%s)\n",
              AMQP_STATUS_CONNECTION_CLOSED, res, amqp_error_string2(res));
      abort();
    }
  } else {
    if (res != AMQP_STATUS_OK) {
      fprintf(stderr, "expected AMQP_STATUS_OK, got %d (%s)\n", res,
              amqp_error_string2(res));
      abort();
    }
    if (conn->first_queued_frame != NULL) {
      die("expected no queued heartbeat frames after TLS amqp_try_recv");
    }
    res = amqp_try_recv(conn);
    if (res != AMQP_STATUS_TIMEOUT) {
      fprintf(stderr,
              "expected AMQP_STATUS_TIMEOUT on second TLS amqp_try_recv, got "
              "%d (%s)\n",
              res, amqp_error_string2(res));
      abort();
    }
  }

  if (conn->first_queued_frame != NULL) {
    die("expected first_queued_frame to remain NULL");
  }

  close(done_pipe[1]);
  amqp_destroy_connection(conn);

  if (waitpid(pid, &status, 0) != pid) {
    die("waitpid failed");
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != SERVER_OK) {
    fprintf(stderr, "test TLS server failed with status 0x%x\n",
            (unsigned)status);
    abort();
  }
}

#endif /* WITH_SSL && !_WIN32 */

/* Verifies that receiving a heartbeat after a queued channel 0 frame does not
 * recycle channel 0's pool while the queued frame's decoded data is live. A
 * second connection.blocked frame follows the heartbeats so that if the pool
 * were recycled, the second allocation would overwrite the first frame's data
 * or drop the first queued entry. */
static void test_mock_queued_channel0_frame_survives_subsequent_heartbeat(
    void) {
  static const char reason[] = "low memory";
  static const char reason2[] = "XXXXXXXXXX";
  uint8_t blocked[64];
  size_t blocked_len;
  uint8_t blocked2[64];
  size_t blocked2_len;
  uint8_t two_hb[16];
  struct mock_socket_t *sock = NULL;
  amqp_connection_state_t conn = new_mock_conn(&sock);
  amqp_frame_t frame;
  amqp_connection_blocked_t *decoded;
  struct timeval zero_tv = {0, 0};
  int res;

  blocked_len = encode_connection_blocked(blocked, sizeof(blocked), reason);
  blocked2_len = encode_connection_blocked(blocked2, sizeof(blocked2), reason2);
  memcpy(two_hb, heartbeat_frame, 8);
  memcpy(two_hb + 8, heartbeat_frame, 8);

  sock->chunks[0].data = blocked;
  sock->chunks[0].len = blocked_len;
  sock->chunks[1].data = two_hb;
  sock->chunks[1].len = sizeof(two_hb);
  sock->chunks[2].data = blocked2;
  sock->chunks[2].len = blocked2_len;
  sock->num_chunks = 3;

  res = amqp_try_recv(conn);
  if (res != AMQP_STATUS_OK) {
    fprintf(stderr, "expected AMQP_STATUS_OK, got %d (%s)\n", res,
            amqp_error_string2(res));
    abort();
  }
  if (conn->first_queued_frame == NULL ||
      conn->first_queued_frame->next == NULL ||
      conn->first_queued_frame->next->next != NULL) {
    die("expected exactly two queued channel 0 frames");
  }

  res = amqp_simple_wait_frame_noblock(conn, &frame, &zero_tv);
  if (res != AMQP_STATUS_OK || frame.frame_type != AMQP_FRAME_METHOD ||
      frame.payload.method.id != AMQP_CONNECTION_BLOCKED_METHOD) {
    fprintf(stderr, "unexpected first frame: res=%d type=%d id=0x%x\n", res,
            (int)frame.frame_type, (unsigned)frame.payload.method.id);
    abort();
  }
  decoded = frame.payload.method.decoded;
  if (decoded == NULL || decoded->reason.len != sizeof(reason) - 1 ||
      memcmp(decoded->reason.bytes, reason, sizeof(reason) - 1) != 0) {
    die("decoded connection.blocked reason corrupted by heartbeat");
  }

  res = amqp_simple_wait_frame_noblock(conn, &frame, &zero_tv);
  if (res != AMQP_STATUS_OK || frame.frame_type != AMQP_FRAME_METHOD ||
      frame.payload.method.id != AMQP_CONNECTION_BLOCKED_METHOD) {
    fprintf(stderr, "unexpected second frame: res=%d type=%d id=0x%x\n", res,
            (int)frame.frame_type, (unsigned)frame.payload.method.id);
    abort();
  }
  decoded = frame.payload.method.decoded;
  if (decoded == NULL || decoded->reason.len != sizeof(reason2) - 1 ||
      memcmp(decoded->reason.bytes, reason2, sizeof(reason2) - 1) != 0) {
    die("decoded second connection.blocked reason mismatch");
  }

  amqp_destroy_connection(conn);
}

int main(void) {
  test_mock_discards_heartbeats_and_queues_method();
  test_mock_queued_channel0_frame_survives_subsequent_heartbeat();
  test_mock_drain_bounded();
  test_mock_no_data_timeout();
#if defined(WITH_SSL) && !defined(_WIN32)
  run_tls_test(4, 0);
  run_tls_test(1, 1);
#endif
  printf("try_recv tests passed\n");
  return 0;
}
