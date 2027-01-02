// Copyright 2007 - 2021, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

/* Regression tests for connection state bugs in librabbitmq/amqp_socket.c:
 * 1. Client properties must live in properties_pool rather than channel 0's
 *    recycled pool so they are not overwritten by later channel 0 frames or
 *    freed after login when large_blocks are used.
 * 2. amqp_simple_wait_frame_on_channel() must unlink only the matching queued
 *    frame node and keep last_queued_frame consistent.
 * 3. The SASL response must not be left behind in channel 0's pool or in
 *    outbound_buffer after login, whether login succeeds or fails. */

#include "amqp_private.h"
#include "amqp_socket.h"
#include "amqp_table.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char test_password[] = "correct-horse-battery-staple";

struct mock_socket_t {
  const struct amqp_socket_class_t *klass;
  uint8_t *data;
  size_t size;
  size_t offset;
  int password_sent;
  int fail_password_send;
};

static int contains_password(const void *buf, size_t len) {
  const size_t password_len = sizeof(test_password) - 1;
  const char *p = buf;
  size_t i;

  for (i = 0; i + password_len <= len; i++) {
    if (0 == memcmp(p + i, test_password, password_len)) {
      return 1;
    }
  }
  return 0;
}

static ssize_t mock_socket_send(void *base, const void *buf, size_t len,
                                AMQP_UNUSED int flags) {
  struct mock_socket_t *self = (struct mock_socket_t *)base;

  if (contains_password(buf, len)) {
    self->password_sent = 1;
    if (self->fail_password_send) {
      return AMQP_STATUS_SOCKET_CLOSED;
    }
  }
  return (ssize_t)len;
}

static ssize_t mock_socket_recv(void *base, void *buf, size_t len,
                                AMQP_UNUSED int flags) {
  struct mock_socket_t *self = (struct mock_socket_t *)base;
  size_t remaining = self->size - self->offset;
  size_t count;

  if (0 == remaining) {
    return AMQP_STATUS_CONNECTION_CLOSED;
  }

  count = remaining < len ? remaining : len;
  memcpy(buf, self->data + self->offset, count);
  self->offset += count;
  return (ssize_t)count;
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

static int mock_socket_get_sockfd(AMQP_UNUSED void *base) { return -1; }

static void mock_socket_delete(void *base) {
  struct mock_socket_t *self = (struct mock_socket_t *)base;
  if (self != NULL) {
    free(self->data);
    free(self);
  }
}

static const struct amqp_socket_class_t mock_socket_class = {
    mock_socket_send,  mock_socket_recv,       mock_socket_open,
    mock_socket_close, mock_socket_get_sockfd, mock_socket_delete};

static void append_bytes(uint8_t **buf, size_t *len, size_t *cap,
                         const void *src, size_t n) {
  if (*len + n > *cap) {
    size_t new_cap = (*cap == 0) ? 1024 : *cap;
    uint8_t *new_buf;
    while (new_cap < *len + n) {
      new_cap *= 2;
    }
    new_buf = realloc(*buf, new_cap);
    if (new_buf == NULL) {
      fprintf(stderr, "realloc failed\n");
      abort();
    }
    *buf = new_buf;
    *cap = new_cap;
  }
  memcpy(*buf + *len, src, n);
  *len += n;
}

static void append_method_frame(uint8_t **buf, size_t *len, size_t *cap,
                                uint32_t method_id, const uint8_t *args,
                                uint32_t args_len) {
  uint8_t header[11];
  uint8_t footer = AMQP_FRAME_END;

  header[0] = AMQP_FRAME_METHOD;
  amqp_e16(0, header + 1);
  amqp_e32(4u + args_len, header + 3);
  amqp_e32(method_id, header + 7);

  append_bytes(buf, len, cap, header, sizeof(header));
  if (args_len > 0) {
    append_bytes(buf, len, cap, args, args_len);
  }
  append_bytes(buf, len, cap, &footer, 1);
}

/* Builds a broker stream: connection.start, connection.tune,
 * connection.open-ok, and a large unknown method frame on channel 0 filled
 * with 'B' bytes to overwrite channel 0's recycled pool page. */
static struct mock_socket_t *new_mock_broker_socket(void) {
  struct mock_socket_t *sock;
  uint8_t *buf = NULL;
  size_t len = 0;
  size_t cap = 0;
  uint8_t start_args[24];
  size_t off = 0;
  uint8_t tune_args[8] = {0, 0, 0, 2, 0, 0, 0, 0};
  uint8_t open_ok_args[1] = {0};
  uint8_t *big;

  /* connection.start: version 0.9, empty table, "PLAIN", "en_US" */
  start_args[off++] = 0;
  start_args[off++] = 9;
  amqp_e32(0, start_args + off);
  off += 4;
  amqp_e32(5, start_args + off);
  off += 4;
  memcpy(start_args + off, "PLAIN", 5);
  off += 5;
  amqp_e32(5, start_args + off);
  off += 4;
  memcpy(start_args + off, "en_US", 5);
  off += 5;
  append_method_frame(&buf, &len, &cap, AMQP_CONNECTION_START_METHOD,
                      start_args, (uint32_t)off);

  /* connection.tune: channel_max=0, frame_max=131072, heartbeat=0 */
  append_method_frame(&buf, &len, &cap, AMQP_CONNECTION_TUNE_METHOD, tune_args,
                      (uint32_t)sizeof(tune_args));

  /* connection.open-ok */
  append_method_frame(&buf, &len, &cap, AMQP_CONNECTION_OPEN_OK_METHOD,
                      open_ok_args, (uint32_t)sizeof(open_ok_args));

  /* Large unknown method frame on channel 0 */
  big = malloc(8000);
  if (big == NULL) {
    fprintf(stderr, "malloc failed\n");
    abort();
  }
  memset(big, 'B', 8000);
  append_method_frame(&buf, &len, &cap, (99u << 16) | 99u, big, 8000);
  free(big);

  sock = calloc(1, sizeof(*sock));
  if (sock == NULL) {
    fprintf(stderr, "calloc failed\n");
    abort();
  }
  sock->klass = &mock_socket_class;
  sock->data = buf;
  sock->size = len;
  sock->offset = 0;
  return sock;
}

static amqp_connection_state_t new_mock_connection(void) {
  amqp_connection_state_t conn = amqp_new_connection();
  struct mock_socket_t *sock;
  if (conn == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }
  sock = new_mock_broker_socket();
  amqp_set_socket(conn, (amqp_socket_t *)sock);
  return conn;
}

static void expect_unknown_channel0_frame(amqp_connection_state_t conn) {
  amqp_frame_t frame;
  struct timeval tv;
  int res;

  memset(&frame, 0, sizeof(frame));
  tv.tv_sec = 2;
  tv.tv_usec = 0;
  res = amqp_simple_wait_frame_noblock(conn, &frame, &tv);
  if (res != AMQP_STATUS_UNKNOWN_METHOD) {
    fprintf(stderr, "expected AMQP_STATUS_UNKNOWN_METHOD (%d), got %d\n",
            AMQP_STATUS_UNKNOWN_METHOD, res);
    abort();
  }
}

static void test_client_properties_survive_channel0_overwrite(void) {
  amqp_connection_state_t conn = new_mock_connection();
  amqp_table_entry_t entry;
  amqp_table_t props;
  amqp_rpc_reply_t reply;
  amqp_table_t *cp;

  entry = amqp_table_construct_utf8_entry("custom", "value");
  memset(&props, 0, sizeof(props));
  props.num_entries = 1;
  props.entries = &entry;

  reply = amqp_login_with_properties(conn, "/", 0, 131072, 0, &props,
                                     AMQP_SASL_METHOD_PLAIN, "guest", "guest");
  if (reply.reply_type != AMQP_RESPONSE_NORMAL) {
    fprintf(stderr, "login failed: reply_type=%d library_error=%d\n",
            (int)reply.reply_type, reply.library_error);
    abort();
  }

  expect_unknown_channel0_frame(conn);

  cp = amqp_get_client_properties(conn);
  if (cp == NULL || cp->num_entries != 7) {
    fprintf(stderr, "expected 7 client properties, got %d\n",
            cp ? cp->num_entries : -1);
    abort();
  }
  if (!amqp_bytes_equal(cp->entries[0].key, amqp_literal_bytes("product")) ||
      cp->entries[0].value.kind != AMQP_FIELD_KIND_UTF8 ||
      !amqp_bytes_equal(cp->entries[0].value.value.bytes,
                        amqp_literal_bytes("rabbitmq-c"))) {
    fprintf(stderr, "client property entry 0 was corrupted\n");
    abort();
  }
  if (!amqp_bytes_equal(cp->entries[6].key, amqp_literal_bytes("custom")) ||
      cp->entries[6].value.kind != AMQP_FIELD_KIND_UTF8 ||
      !amqp_bytes_equal(cp->entries[6].value.value.bytes,
                        amqp_literal_bytes("value"))) {
    fprintf(stderr, "client property entry 6 was corrupted\n");
    abort();
  }

  amqp_destroy_connection(conn);
}

static void test_client_properties_survive_many_entries(void) {
  /* (4000 + 6) * sizeof(amqp_table_entry_t) exceeds the 65,536-byte initial
   * pool page size even on 32-bit ILP32 targets (sizeof == 20), while the ~28
   * KB wire encoding still fits in the 65,536-byte initial outbound buffer. */
  const int n = 4000;
  amqp_connection_state_t conn = new_mock_connection();
  amqp_table_entry_t *entries;
  char *keys;
  amqp_table_t props;
  amqp_rpc_reply_t reply;
  amqp_table_t *cp;
  int i;

  entries = calloc((size_t)n, sizeof(*entries));
  /* 16-byte stride avoids -Wformat-truncation warnings for "k%04d". */
  keys = calloc((size_t)n, 16);
  if (entries == NULL || keys == NULL) {
    fprintf(stderr, "calloc failed\n");
    abort();
  }
  for (i = 0; i < n; i++) {
    snprintf(keys + (size_t)i * 16, 16, "k%04d", i);
    entries[i].key.len = 5;
    entries[i].key.bytes = keys + (size_t)i * 16;
    entries[i].value.kind = AMQP_FIELD_KIND_VOID;
  }

  memset(&props, 0, sizeof(props));
  props.num_entries = n;
  props.entries = entries;

  reply = amqp_login_with_properties(conn, "/", 0, 131072, 0, &props,
                                     AMQP_SASL_METHOD_PLAIN, "guest", "guest");
  if (reply.reply_type != AMQP_RESPONSE_NORMAL) {
    fprintf(stderr, "login failed: reply_type=%d library_error=%d\n",
            (int)reply.reply_type, reply.library_error);
    abort();
  }

  expect_unknown_channel0_frame(conn);

  cp = amqp_get_client_properties(conn);
  if (cp == NULL || cp->num_entries != n + 6) {
    fprintf(stderr, "expected %d client properties, got %d\n", n + 6,
            cp ? cp->num_entries : -1);
    abort();
  }
  if (!amqp_bytes_equal(cp->entries[0].key, amqp_literal_bytes("product"))) {
    fprintf(stderr, "client property entry 0 was corrupted\n");
    abort();
  }
  for (i = 0; i < n; i++) {
    char expected[16];
    amqp_table_entry_t *e = &cp->entries[6 + i];
    snprintf(expected, sizeof(expected), "k%04d", i);
    if (e->value.kind != AMQP_FIELD_KIND_VOID ||
        !amqp_bytes_equal(e->key, amqp_cstring_bytes(expected))) {
      fprintf(stderr, "client property entry %d was corrupted\n", 6 + i);
      abort();
    }
  }

  free(entries);
  free(keys);
  amqp_destroy_connection(conn);
}

static void expect_no_password_in_channel0_pool(amqp_connection_state_t conn) {
  amqp_pool_t *pool = amqp_get_channel_pool(conn, 0);
  int i;

  if (pool == NULL || pool->pages.num_blocks == 0) {
    fprintf(stderr, "expected channel 0 to have a pool page\n");
    abort();
  }
  for (i = 0; i < pool->pages.num_blocks; i++) {
    if (contains_password(pool->pages.blocklist[i], pool->pagesize)) {
      fprintf(stderr, "password left in channel 0 pool page %d\n", i);
      abort();
    }
  }
}

static void test_login_clears_credentials(int fail_send) {
  amqp_connection_state_t conn = new_mock_connection();
  struct mock_socket_t *sock = (struct mock_socket_t *)amqp_get_socket(conn);
  amqp_rpc_reply_t reply;

  sock->fail_password_send = fail_send;

  /* frame_max matches the initial outbound_buffer size, so that tuning the
   * connection does not add uninitialized bytes to it. */
  reply = amqp_login(conn, "/", 0, 65536, 0, AMQP_SASL_METHOD_PLAIN, "guest",
                     test_password);
  if (fail_send) {
    if (reply.reply_type != AMQP_RESPONSE_LIBRARY_EXCEPTION ||
        reply.library_error != AMQP_STATUS_SOCKET_CLOSED) {
      fprintf(stderr,
              "expected AMQP_STATUS_SOCKET_CLOSED (%d), got reply_type=%d "
              "library_error=%d\n",
              AMQP_STATUS_SOCKET_CLOSED, (int)reply.reply_type,
              reply.library_error);
      abort();
    }
  } else if (reply.reply_type != AMQP_RESPONSE_NORMAL) {
    fprintf(stderr, "login failed: reply_type=%d library_error=%d\n",
            (int)reply.reply_type, reply.library_error);
    abort();
  }

  if (!sock->password_sent) {
    fprintf(stderr, "password was not seen in the outgoing frames\n");
    abort();
  }
  if (contains_password(conn->outbound_buffer.bytes,
                        conn->outbound_buffer.len)) {
    fprintf(stderr, "password left in outbound_buffer\n");
    abort();
  }
  expect_no_password_in_channel0_pool(conn);

  amqp_destroy_connection(conn);
}

static void test_client_properties_empty_on_invalid_property(void) {
  amqp_connection_state_t conn = new_mock_connection();
  amqp_table_entry_t entries[2];
  amqp_table_t props;
  amqp_rpc_reply_t reply;
  amqp_table_t *cp;

  entries[0] = amqp_table_construct_utf8_entry("custom", "value");
  entries[1] = amqp_table_construct_utf8_entry("", "invalid");
  memset(&props, 0, sizeof(props));
  props.num_entries = 2;
  props.entries = entries;

  reply = amqp_login_with_properties(conn, "/", 0, 131072, 0, &props,
                                     AMQP_SASL_METHOD_PLAIN, "guest",
                                     test_password);
  if (reply.reply_type != AMQP_RESPONSE_LIBRARY_EXCEPTION ||
      reply.library_error != AMQP_STATUS_INVALID_PARAMETER) {
    fprintf(stderr,
            "expected AMQP_STATUS_INVALID_PARAMETER (%d), got reply_type=%d "
            "library_error=%d\n",
            AMQP_STATUS_INVALID_PARAMETER, (int)reply.reply_type,
            reply.library_error);
    abort();
  }

  cp = amqp_get_client_properties(conn);
  if (cp == NULL || cp->num_entries != 0 || cp->entries != NULL) {
    fprintf(stderr,
            "expected empty client properties on failure, got num_entries=%d "
            "entries=%p\n",
            cp ? cp->num_entries : -1, cp ? (void *)cp->entries : NULL);
    abort();
  }

  expect_no_password_in_channel0_pool(conn);

  amqp_destroy_connection(conn);
}

static void queue_method_frame(amqp_connection_state_t conn, amqp_channel_t ch,
                               amqp_method_number_t id) {
  amqp_frame_t frame;
  memset(&frame, 0, sizeof(frame));
  frame.frame_type = AMQP_FRAME_METHOD;
  frame.channel = ch;
  frame.payload.method.id = id;
  if (amqp_queue_frame(conn, &frame) != AMQP_STATUS_OK) {
    fprintf(stderr, "amqp_queue_frame failed for channel %u\n", (unsigned)ch);
    abort();
  }
}

static void expect_wait_on_channel(amqp_connection_state_t conn,
                                   amqp_channel_t ch,
                                   amqp_method_number_t expected_id) {
  amqp_frame_t out;
  memset(&out, 0, sizeof(out));
  if (amqp_simple_wait_frame_on_channel(conn, ch, &out) != AMQP_STATUS_OK ||
      out.channel != ch || out.payload.method.id != expected_id) {
    fprintf(stderr, "expected channel %u id %u, got channel %u id %u\n",
            (unsigned)ch, (unsigned)expected_id, (unsigned)out.channel,
            (unsigned)out.payload.method.id);
    abort();
  }
}

static void expect_next_queued(amqp_connection_state_t conn,
                               amqp_channel_t expected_ch,
                               amqp_method_number_t expected_id) {
  amqp_frame_t out;
  struct timeval tv;
  int res;

  if (!amqp_frames_enqueued(conn)) {
    fprintf(stderr, "expected queued frame ch=%u id=%u, but queue is empty\n",
            (unsigned)expected_ch, (unsigned)expected_id);
    abort();
  }

  memset(&out, 0, sizeof(out));
  tv.tv_sec = 0;
  tv.tv_usec = 100000;
  res = amqp_simple_wait_frame_noblock(conn, &out, &tv);
  if (res != AMQP_STATUS_OK || out.channel != expected_ch ||
      out.payload.method.id != expected_id) {
    fprintf(stderr,
            "expected queued frame ch=%u id=%u, got res=%d ch=%u id=%u\n",
            (unsigned)expected_ch, (unsigned)expected_id, res,
            (unsigned)out.channel, (unsigned)out.payload.method.id);
    abort();
  }
}

static void test_queued_frames_preserved(void) {
  amqp_connection_state_t conn;

  /* Middle unlink: [1, 2, 3], wait on 2 -> [1, 3] */
  conn = amqp_new_connection();
  if (conn == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }
  queue_method_frame(conn, 1, 1001);
  queue_method_frame(conn, 2, 1002);
  queue_method_frame(conn, 3, 1003);
  expect_wait_on_channel(conn, 2, 1002);
  expect_next_queued(conn, 1, 1001);
  expect_next_queued(conn, 3, 1003);
  if (conn->first_queued_frame != NULL || conn->last_queued_frame != NULL) {
    fprintf(stderr, "queue pointers not cleared after middle unlink test\n");
    abort();
  }
  amqp_destroy_connection(conn);

  /* Tail unlink + re-enqueue: [1, 2, 3], wait on 3, queue 4 -> [1, 2, 4] */
  conn = amqp_new_connection();
  if (conn == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }
  queue_method_frame(conn, 1, 1001);
  queue_method_frame(conn, 2, 1002);
  queue_method_frame(conn, 3, 1003);
  expect_wait_on_channel(conn, 3, 1003);
  queue_method_frame(conn, 4, 1004);
  expect_next_queued(conn, 1, 1001);
  expect_next_queued(conn, 2, 1002);
  expect_next_queued(conn, 4, 1004);
  if (conn->first_queued_frame != NULL || conn->last_queued_frame != NULL) {
    fprintf(stderr, "queue pointers not cleared after tail unlink test\n");
    abort();
  }
  amqp_destroy_connection(conn);

  /* Head unlink: [1, 2], wait on 1 -> [2] */
  conn = amqp_new_connection();
  if (conn == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }
  queue_method_frame(conn, 1, 1001);
  queue_method_frame(conn, 2, 1002);
  expect_wait_on_channel(conn, 1, 1001);
  expect_next_queued(conn, 2, 1002);
  if (conn->first_queued_frame != NULL || conn->last_queued_frame != NULL) {
    fprintf(stderr, "queue pointers not cleared after head unlink test\n");
    abort();
  }
  amqp_destroy_connection(conn);

  /* Single-node unlink + re-enqueue: [1], wait on 1, queue 5 -> [5] */
  conn = amqp_new_connection();
  if (conn == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }
  queue_method_frame(conn, 1, 1001);
  expect_wait_on_channel(conn, 1, 1001);
  if (conn->first_queued_frame != NULL || conn->last_queued_frame != NULL) {
    fprintf(stderr, "queue pointers not cleared after single-node unlink\n");
    abort();
  }
  queue_method_frame(conn, 5, 1005);
  expect_next_queued(conn, 5, 1005);
  if (conn->first_queued_frame != NULL || conn->last_queued_frame != NULL) {
    fprintf(stderr, "queue pointers not cleared after re-enqueue test\n");
    abort();
  }
  amqp_destroy_connection(conn);

  /* Interleaved duplicate-channel FIFO: [1(1001), 2(1002), 1(1003), 2(1004)]
   * -> wait on 2 twice yields 1002 then 1004; remaining queue is [1(1001),
   * 1(1003)]. */
  conn = amqp_new_connection();
  if (conn == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }
  queue_method_frame(conn, 1, 1001);
  queue_method_frame(conn, 2, 1002);
  queue_method_frame(conn, 1, 1003);
  queue_method_frame(conn, 2, 1004);
  expect_wait_on_channel(conn, 2, 1002);
  expect_wait_on_channel(conn, 2, 1004);
  expect_next_queued(conn, 1, 1001);
  expect_next_queued(conn, 1, 1003);
  if (conn->first_queued_frame != NULL || conn->last_queued_frame != NULL) {
    fprintf(stderr,
            "queue pointers not cleared after interleaved duplicate test\n");
    abort();
  }
  amqp_destroy_connection(conn);
}

int main(void) {
  test_client_properties_survive_channel0_overwrite();
  test_client_properties_survive_many_entries();
  test_client_properties_empty_on_invalid_property();
  test_login_clears_credentials(0);
  test_login_clears_credentials(1);
  test_queued_frames_preserved();
  return 0;
}
