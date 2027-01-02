// Copyright 2007 - 2027, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

/* Demonstrates configuring a dead-letter exchange (DLX) and dead-letter queue
 * (DLQ) using amqp_table_t arguments in amqp_queue_declare(), rejecting a
 * message with requeue=0 via amqp_basic_nack(), and consuming the dead-lettered
 * message from the DLQ. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/tcp_socket.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#else
#include <sys/time.h>
#endif

#include "utils.h"

static void print_x_death_header(const amqp_basic_properties_t *props) {
  int i, j, k;
  const amqp_bytes_t x_death_key = amqp_literal_bytes("x-death");

  if (!(props->_flags & AMQP_BASIC_HEADERS_FLAG)) {
    return;
  }

  for (i = 0; i < props->headers.num_entries; i++) {
    const amqp_table_entry_t *entry = &props->headers.entries[i];
    if (entry->key.len != x_death_key.len ||
        memcmp(entry->key.bytes, x_death_key.bytes, x_death_key.len) != 0 ||
        entry->value.kind != AMQP_FIELD_KIND_ARRAY) {
      continue;
    }

    for (j = 0; j < entry->value.value.array.num_entries; j++) {
      const amqp_field_value_t *item = &entry->value.value.array.entries[j];
      if (item->kind != AMQP_FIELD_KIND_TABLE) {
        continue;
      }

      printf("x-death[%d]:\n", j);
      for (k = 0; k < item->value.table.num_entries; k++) {
        const amqp_table_entry_t *field = &item->value.table.entries[k];
        printf("  %.*s: ", (int)field->key.len, (const char *)field->key.bytes);
        switch (field->value.kind) {
          case AMQP_FIELD_KIND_UTF8:
            printf("%.*s\n", (int)field->value.value.bytes.len,
                   (const char *)field->value.value.bytes.bytes);
            break;
          case AMQP_FIELD_KIND_I64:
            printf("%lld\n", (long long)field->value.value.i64);
            break;
          case AMQP_FIELD_KIND_I32:
            printf("%ld\n", (long)field->value.value.i32);
            break;
          case AMQP_FIELD_KIND_U64:
          case AMQP_FIELD_KIND_TIMESTAMP:
            printf("%llu\n", (unsigned long long)field->value.value.u64);
            break;
          case AMQP_FIELD_KIND_ARRAY: {
            int m;
            printf("[");
            for (m = 0; m < field->value.value.array.num_entries; m++) {
              const amqp_field_value_t *elem =
                  &field->value.value.array.entries[m];
              if (m > 0) {
                printf(", ");
              }
              if (elem->kind == AMQP_FIELD_KIND_UTF8) {
                printf("%.*s", (int)elem->value.bytes.len,
                       (const char *)elem->value.bytes.bytes);
              } else {
                printf("<kind %c>", elem->kind);
              }
            }
            printf("]\n");
            break;
          }
          default:
            printf("<kind %c>\n", field->value.kind);
            break;
        }
      }
    }
    break;
  }
}

int main(int argc, char const *const *argv) {
  char const *hostname;
  int port, status;
  amqp_socket_t *socket = NULL;
  amqp_connection_state_t conn;
  amqp_table_entry_t queue_arg_entries[2];
  amqp_table_t queue_args;
  amqp_bytes_t dlx_name = amqp_literal_bytes("dlx.example");
  amqp_bytes_t dlq_name = amqp_literal_bytes("dlq.example");
  amqp_bytes_t dlq_key = amqp_literal_bytes("dlq.key");
  amqp_bytes_t work_queue = amqp_literal_bytes("work.example");
  amqp_bytes_t body = amqp_literal_bytes("dead letter test");
  struct timeval timeout;
  amqp_envelope_t envelope;
  amqp_rpc_reply_t res;

  if (argc < 3) {
    fprintf(stderr, "Usage: amqp_dead_letter host port\n");
    return 1;
  }

  hostname = argv[1];
  port = atoi(argv[2]);

  conn = amqp_new_connection();
  socket = amqp_tcp_socket_new(conn);
  if (!socket) {
    die("creating TCP socket");
  }

  status = amqp_socket_open(socket, hostname, port);
  die_on_error(status, "opening TCP socket");

  die_on_amqp_error(amqp_login(conn, "/", 0, 131072, 0, AMQP_SASL_METHOD_PLAIN,
                               "guest", "guest"),
                    "Logging in");
  amqp_channel_open(conn, 1);
  die_on_amqp_error(amqp_get_rpc_reply(conn), "Opening channel");

  /* Declare the dead-letter exchange and queue, then bind them together. */
  amqp_exchange_declare(conn, 1, dlx_name, amqp_literal_bytes("direct"), 0, 0,
                        0, 0, amqp_empty_table);
  die_on_amqp_error(amqp_get_rpc_reply(conn), "Declaring dead-letter exchange");

  amqp_queue_declare(conn, 1, dlq_name, 0, 0, 0, 1, amqp_empty_table);
  die_on_amqp_error(amqp_get_rpc_reply(conn), "Declaring dead-letter queue");

  amqp_queue_bind(conn, 1, dlq_name, dlx_name, dlq_key, amqp_empty_table);
  die_on_amqp_error(amqp_get_rpc_reply(conn), "Binding dead-letter queue");

  /* Build queue arguments directing rejected messages to the DLX/DLQ. */
  queue_arg_entries[0].key = amqp_literal_bytes("x-dead-letter-exchange");
  queue_arg_entries[0].value.kind = AMQP_FIELD_KIND_UTF8;
  queue_arg_entries[0].value.value.bytes = dlx_name;

  queue_arg_entries[1].key = amqp_literal_bytes("x-dead-letter-routing-key");
  queue_arg_entries[1].value.kind = AMQP_FIELD_KIND_UTF8;
  queue_arg_entries[1].value.value.bytes = dlq_key;

  queue_args.num_entries = 2;
  queue_args.entries = queue_arg_entries;

  amqp_queue_declare(conn, 1, work_queue, 0, 0, 0, 1, queue_args);
  die_on_amqp_error(amqp_get_rpc_reply(conn), "Declaring work queue");

  die_on_error(amqp_basic_publish(conn, 1, amqp_empty_bytes, work_queue, 0, 0,
                                  NULL, body),
               "Publishing");

  /* Consume the message from the work queue and nack it without requeue. */
  amqp_basic_consume(conn, 1, work_queue, amqp_empty_bytes, 0, 0, 0,
                     amqp_empty_table);
  die_on_amqp_error(amqp_get_rpc_reply(conn), "Consuming work queue");

  timeout.tv_sec = 5;
  timeout.tv_usec = 0;
  amqp_maybe_release_buffers(conn);
  /* Non-deliver frames (e.g. channel.close) return
   * AMQP_STATUS_UNEXPECTED_STATE; see examples/amqp_consumer.c for handling
   * them. */
  res = amqp_consume_message(conn, &envelope, &timeout, 0);
  die_on_amqp_error(res, "Receiving message from work queue");

  printf("Rejecting delivery %llu from work queue (requeue=0)\n",
         (unsigned long long)envelope.delivery_tag);
  die_on_error(amqp_basic_nack(conn, 1, envelope.delivery_tag, 0, 0),
               "Rejecting message");

  /* Cancel before destroying envelope so envelope.consumer_tag stays valid. */
  amqp_basic_cancel(conn, 1, envelope.consumer_tag);
  die_on_amqp_error(amqp_get_rpc_reply(conn), "Canceling work queue consumer");
  amqp_destroy_envelope(&envelope);

  /* Consume the dead-lettered message from the DLQ and acknowledge it. */
  amqp_basic_consume(conn, 1, dlq_name, amqp_empty_bytes, 0, 0, 0,
                     amqp_empty_table);
  die_on_amqp_error(amqp_get_rpc_reply(conn), "Consuming dead-letter queue");

  timeout.tv_sec = 5;
  timeout.tv_usec = 0;
  amqp_maybe_release_buffers(conn);
  res = amqp_consume_message(conn, &envelope, &timeout, 0);
  die_on_amqp_error(res, "Receiving message from dead-letter queue");

  if (envelope.message.body.len != body.len ||
      memcmp(envelope.message.body.bytes, body.bytes, body.len) != 0) {
    printf(
        "Note: received message body differs from what this run published "
        "(possibly a stale message from a prior interrupted run).\n");
  }

  printf("Received dead-lettered message:\n");
  amqp_dump(envelope.message.body.bytes, envelope.message.body.len);
  print_x_death_header(&envelope.message.properties);

  die_on_error(amqp_basic_ack(conn, 1, envelope.delivery_tag, 0),
               "Acknowledging dead-lettered message");
  amqp_destroy_envelope(&envelope);

  die_on_amqp_error(amqp_channel_close(conn, 1, AMQP_REPLY_SUCCESS),
                    "Closing channel");
  die_on_amqp_error(amqp_connection_close(conn, AMQP_REPLY_SUCCESS),
                    "Closing connection");
  die_on_error(amqp_destroy_connection(conn), "Ending connection");

  return 0;
}
