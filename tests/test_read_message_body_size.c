// Copyright 2007 - 2021, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

/* Regression test for a client-side memory-exhaustion DoS: amqp_read_message()
 * allocated the full content-header body_size before any body fragment
 * arrived, so a peer could force a multi-gigabyte allocation with a single
 * small header frame and then never send the body. The body buffer must
 * instead grow only as fragments are actually received. */

#include "amqp_private.h"
#include "amqp_socket.h"
#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/framing.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static amqp_basic_properties_t test_properties;

static void queue_header(amqp_connection_state_t state, uint64_t body_size) {
  amqp_frame_t frame;

  memset(&frame, 0, sizeof(frame));
  frame.frame_type = AMQP_FRAME_HEADER;
  frame.channel = 1;
  frame.payload.properties.class_id = AMQP_BASIC_CLASS;
  frame.payload.properties.body_size = body_size;
  frame.payload.properties.decoded = &test_properties;

  if (amqp_queue_frame(state, &frame) != AMQP_STATUS_OK) {
    fprintf(stderr, "amqp_queue_frame(header) failed\n");
    abort();
  }
}

static void queue_body(amqp_connection_state_t state, const char *data,
                       size_t len) {
  amqp_frame_t frame;

  memset(&frame, 0, sizeof(frame));
  frame.frame_type = AMQP_FRAME_BODY;
  frame.channel = 1;
  frame.payload.body_fragment.bytes = (void *)data;
  frame.payload.body_fragment.len = len;

  if (amqp_queue_frame(state, &frame) != AMQP_STATUS_OK) {
    fprintf(stderr, "amqp_queue_frame(body) failed\n");
    abort();
  }
}

static void queue_channel_close(amqp_connection_state_t state) {
  amqp_frame_t frame;

  memset(&frame, 0, sizeof(frame));
  frame.frame_type = AMQP_FRAME_METHOD;
  frame.channel = 1;
  frame.payload.method.id = AMQP_CHANNEL_CLOSE_METHOD;
  frame.payload.method.decoded = NULL;

  if (amqp_queue_frame(state, &frame) != AMQP_STATUS_OK) {
    fprintf(stderr, "amqp_queue_frame(channel.close) failed\n");
    abort();
  }
}

/* A header claiming an impossible body_size, one small fragment, then a
 * channel.close: reading must reach the close frame instead of failing with
 * AMQP_STATUS_NO_MEMORY from trying to allocate the claimed size. */
static void test_oversized_body_size_not_allocated_up_front(void) {
  amqp_connection_state_t state = amqp_new_connection();
  amqp_message_t message;
  amqp_rpc_reply_t reply;
  static const char fragment[] = "hello";

  if (state == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }
  memset(&test_properties, 0, sizeof(test_properties));

  queue_header(state, SIZE_MAX);
  queue_body(state, fragment, sizeof(fragment) - 1);
  queue_channel_close(state);

  reply = amqp_read_message(state, 1, &message, 0);
  if (reply.reply_type != AMQP_RESPONSE_SERVER_EXCEPTION) {
    fprintf(stderr,
            "expected AMQP_RESPONSE_SERVER_EXCEPTION (%d), got reply_type=%d "
            "library_error=%d\n",
            AMQP_RESPONSE_SERVER_EXCEPTION, (int)reply.reply_type,
            reply.library_error);
    abort();
  }

  amqp_destroy_connection(state);
}

/* A body larger than the initial buffer, delivered in several fragments,
 * must still be reassembled exactly. */
static void test_large_body_reassembled_across_fragments(void) {
  enum { BODY_SIZE = 400000, FRAGMENT_SIZE = 70000 };
  amqp_connection_state_t state = amqp_new_connection();
  amqp_message_t message;
  amqp_rpc_reply_t reply;
  char *expected = malloc(BODY_SIZE);
  size_t i;

  if (state == NULL || expected == NULL) {
    fprintf(stderr, "allocation failed\n");
    abort();
  }
  memset(&test_properties, 0, sizeof(test_properties));
  for (i = 0; i < BODY_SIZE; i++) {
    expected[i] = (char)(i % 251);
  }

  queue_header(state, BODY_SIZE);
  for (i = 0; i < BODY_SIZE; i += FRAGMENT_SIZE) {
    size_t chunk =
        BODY_SIZE - i < FRAGMENT_SIZE ? BODY_SIZE - i : FRAGMENT_SIZE;
    queue_body(state, expected + i, chunk);
  }

  reply = amqp_read_message(state, 1, &message, 0);
  if (reply.reply_type != AMQP_RESPONSE_NORMAL) {
    fprintf(stderr,
            "expected AMQP_RESPONSE_NORMAL (%d), got reply_type=%d "
            "library_error=%d\n",
            AMQP_RESPONSE_NORMAL, (int)reply.reply_type, reply.library_error);
    abort();
  }
  if (message.body.len != BODY_SIZE ||
      memcmp(message.body.bytes, expected, BODY_SIZE) != 0) {
    fprintf(stderr, "reassembled body does not match the fragments sent\n");
    abort();
  }

  amqp_destroy_message(&message);
  amqp_destroy_connection(state);
  free(expected);
}

/* A zero-byte body needs no body frames and must succeed immediately. */
static void test_zero_byte_body(void) {
  amqp_connection_state_t state = amqp_new_connection();
  amqp_message_t message;
  amqp_rpc_reply_t reply;

  if (state == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }
  memset(&test_properties, 0, sizeof(test_properties));

  queue_header(state, 0);

  reply = amqp_read_message(state, 1, &message, 0);
  if (reply.reply_type != AMQP_RESPONSE_NORMAL || message.body.len != 0) {
    fprintf(stderr,
            "expected AMQP_RESPONSE_NORMAL (%d) with empty body, got "
            "reply_type=%d library_error=%d body.len=%zu\n",
            AMQP_RESPONSE_NORMAL, (int)reply.reply_type, reply.library_error,
            message.body.len);
    abort();
  }

  amqp_destroy_message(&message);
  amqp_destroy_connection(state);
}

/* A fragment larger than the declared body_size is a protocol error. */
static void test_fragment_exceeding_declared_body_size(void) {
  amqp_connection_state_t state = amqp_new_connection();
  amqp_message_t message;
  amqp_rpc_reply_t reply;
  static const char fragment[] = "hello world";

  if (state == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }
  memset(&test_properties, 0, sizeof(test_properties));

  queue_header(state, 5);
  queue_body(state, fragment, sizeof(fragment) - 1);

  reply = amqp_read_message(state, 1, &message, 0);
  if (reply.reply_type != AMQP_RESPONSE_LIBRARY_EXCEPTION ||
      reply.library_error != AMQP_STATUS_BAD_AMQP_DATA) {
    fprintf(stderr,
            "expected AMQP_STATUS_BAD_AMQP_DATA (%d), got reply_type=%d "
            "library_error=%d\n",
            AMQP_STATUS_BAD_AMQP_DATA, (int)reply.reply_type,
            reply.library_error);
    abort();
  }

  amqp_destroy_connection(state);
}

/* A 0-length body frame before any non-empty fragment must be skipped:
 * the body buffer is still unallocated at that point, so falling through
 * to memcpy(NULL, ..., 0) would be undefined behaviour. */
static void test_zero_length_fragment_before_body(void) {
  amqp_connection_state_t state = amqp_new_connection();
  amqp_message_t message;
  amqp_rpc_reply_t reply;
  static const char body[] = "hello";

  if (state == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }
  memset(&test_properties, 0, sizeof(test_properties));

  queue_header(state, sizeof(body) - 1);
  queue_body(state, body, 0);
  queue_body(state, body, sizeof(body) - 1);

  reply = amqp_read_message(state, 1, &message, 0);
  if (reply.reply_type != AMQP_RESPONSE_NORMAL ||
      message.body.len != sizeof(body) - 1 ||
      memcmp(message.body.bytes, body, sizeof(body) - 1) != 0) {
    fprintf(stderr,
            "expected AMQP_RESPONSE_NORMAL (%d) with body \"hello\", got "
            "reply_type=%d library_error=%d body.len=%zu\n",
            AMQP_RESPONSE_NORMAL, (int)reply.reply_type, reply.library_error,
            message.body.len);
    abort();
  }

  amqp_destroy_message(&message);
  amqp_destroy_connection(state);
}

int main(void) {
  test_oversized_body_size_not_allocated_up_front();
  test_large_body_reassembled_across_fragments();
  test_zero_byte_body();
  test_fragment_exceeding_declared_body_size();
  test_zero_length_fragment_before_body();
  return 0;
}
