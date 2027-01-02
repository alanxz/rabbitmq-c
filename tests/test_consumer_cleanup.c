// Copyright 2007 - 2021, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

/* Regression tests ensuring amqp_consume_message(), amqp_read_message(),
 * amqp_destroy_envelope(), and amqp_destroy_message() reset freed
 * amqp_bytes_t fields so cleanup on error paths or repeated destroy calls
 * cannot trigger a double-free. */

#include "amqp_private.h"
#include "amqp_socket.h" /* for private amqp_queue_frame() helper */
#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/framing.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static amqp_basic_properties_t test_properties;
static amqp_basic_deliver_t test_deliver;

static void queue_deliver(amqp_connection_state_t state) {
  amqp_frame_t frame;

  memset(&test_deliver, 0, sizeof(test_deliver));
  test_deliver.consumer_tag = amqp_literal_bytes("ctag-1");
  test_deliver.delivery_tag = 1;
  test_deliver.redelivered = 0;
  test_deliver.exchange = amqp_literal_bytes("exch");
  test_deliver.routing_key = amqp_literal_bytes("rk");

  memset(&frame, 0, sizeof(frame));
  frame.frame_type = AMQP_FRAME_METHOD;
  frame.channel = 1;
  frame.payload.method.id = AMQP_BASIC_DELIVER_METHOD;
  frame.payload.method.decoded = &test_deliver;

  if (amqp_queue_frame(state, &frame) != AMQP_STATUS_OK) {
    fprintf(stderr, "amqp_queue_frame(deliver) failed\n");
    abort();
  }
}

static void queue_header(amqp_connection_state_t state, uint64_t body_size) {
  amqp_frame_t frame;

  memset(&test_properties, 0, sizeof(test_properties));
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

static void assert_bytes_empty(const char *name, amqp_bytes_t b) {
  if (b.bytes != NULL || b.len != 0) {
    fprintf(stderr, "expected %s to be empty, got bytes=%p len=%zu\n", name,
            b.bytes, b.len);
    abort();
  }
}

static void test_consume_message_error_clears_envelope(void) {
  amqp_connection_state_t state = amqp_new_connection();
  amqp_envelope_t envelope;
  amqp_rpc_reply_t reply;
  static const char partial[] = "hello";

  if (state == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }

  queue_deliver(state);
  queue_header(state, 100);
  queue_body(state, partial, sizeof(partial) - 1);
  queue_channel_close(state);

  reply = amqp_consume_message(state, &envelope, NULL, 0);
  if (reply.reply_type != AMQP_RESPONSE_SERVER_EXCEPTION) {
    fprintf(stderr, "expected AMQP_RESPONSE_SERVER_EXCEPTION, got %d\n",
            (int)reply.reply_type);
    abort();
  }

  assert_bytes_empty("envelope.consumer_tag", envelope.consumer_tag);
  assert_bytes_empty("envelope.exchange", envelope.exchange);
  assert_bytes_empty("envelope.routing_key", envelope.routing_key);
  assert_bytes_empty("envelope.message.body", envelope.message.body);

  amqp_destroy_envelope(&envelope);
  amqp_destroy_envelope(&envelope);
  amqp_destroy_connection(state);
}

static void test_read_message_error_clears_body(void) {
  amqp_connection_state_t state = amqp_new_connection();
  amqp_message_t message;
  amqp_rpc_reply_t reply;
  static const char partial[] = "hello";
  static const char oversized[] = "world!";

  if (state == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }

  queue_header(state, 8);
  queue_body(state, partial, sizeof(partial) - 1);
  queue_body(state, oversized, sizeof(oversized) - 1);

  reply = amqp_read_message(state, 1, &message, 0);
  if (reply.reply_type != AMQP_RESPONSE_LIBRARY_EXCEPTION ||
      reply.library_error != AMQP_STATUS_BAD_AMQP_DATA) {
    fprintf(stderr,
            "expected AMQP_STATUS_BAD_AMQP_DATA, got reply_type=%d err=%d\n",
            (int)reply.reply_type, reply.library_error);
    abort();
  }

  assert_bytes_empty("message.body", message.body);

  amqp_destroy_message(&message);
  amqp_destroy_message(&message);
  amqp_destroy_connection(state);
}

static void test_destroy_envelope_twice_after_success(void) {
  amqp_connection_state_t state = amqp_new_connection();
  amqp_envelope_t envelope;
  amqp_rpc_reply_t reply;
  static const char body[] = "payload";

  if (state == NULL) {
    fprintf(stderr, "amqp_new_connection failed\n");
    abort();
  }

  queue_deliver(state);
  queue_header(state, sizeof(body) - 1);
  queue_body(state, body, sizeof(body) - 1);

  reply = amqp_consume_message(state, &envelope, NULL, 0);
  if (reply.reply_type != AMQP_RESPONSE_NORMAL) {
    fprintf(stderr, "expected AMQP_RESPONSE_NORMAL, got %d\n",
            (int)reply.reply_type);
    abort();
  }

  amqp_destroy_envelope(&envelope);
  assert_bytes_empty("envelope.consumer_tag", envelope.consumer_tag);
  assert_bytes_empty("envelope.exchange", envelope.exchange);
  assert_bytes_empty("envelope.routing_key", envelope.routing_key);
  assert_bytes_empty("envelope.message.body", envelope.message.body);
  amqp_destroy_envelope(&envelope);

  amqp_destroy_connection(state);
}

int main(void) {
  test_consume_message_error_clears_envelope();
  test_read_message_error_clears_body();
  test_destroy_envelope_twice_after_success();
  printf("consumer cleanup tests passed\n");
  return 0;
}
