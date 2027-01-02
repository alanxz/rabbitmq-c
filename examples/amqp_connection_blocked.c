// Copyright 2007 - 2027, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

/* Demonstrates opting into RabbitMQ's connection.blocked /
 * connection.unblocked notifications via amqp_login_with_properties() and
 * reading them with amqp_simple_wait_frame_noblock().
 *
 * The example publishes an initial probe and periodically re-publishes while
 * unblocked so resource alarms active at startup or triggered during the 60 s
 * wait are observed.
 *
 * Note: Because rabbitmq-c uses a synchronous API, RPC calls such as
 * amqp_queue_declare() will wait while the broker has blocked the connection
 * unless amqp_set_rpc_timeout() is configured. RabbitMQ only emits
 * connection.blocked to connections that publish while a resource alarm
 * (memory or disk) is active. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/tcp_socket.h>

#include "utils.h"

#if ((defined(_WIN32)) || (defined(__MINGW32__)) || (defined(__MINGW64__)))
#ifndef WINVER
#define WINVER 0x0502
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#else
#include <sys/time.h>
#endif

int main(int argc, char const *const *argv) {
  char const *hostname;
  int port, status;
  amqp_socket_t *socket = NULL;
  amqp_connection_state_t conn;
  amqp_table_entry_t cap_entries[1];
  amqp_table_t cap_table;
  amqp_table_entry_t prop_entries[1];
  amqp_table_t client_props;
  struct timeval rpc_timeout;
  struct timeval wait_timeout;
  amqp_bytes_t probe_body = amqp_literal_bytes("probe");
  amqp_frame_t frame;
  amqp_rpc_reply_t reply;
  int is_blocked = 0;
  int server_closed = 0;
  uint64_t start, deadline, next_probe;

  if (argc < 3) {
    fprintf(stderr, "Usage: amqp_connection_blocked host port\n");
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

  /* Advertise the connection.blocked capability in client properties. */
  cap_entries[0].key = amqp_literal_bytes("connection.blocked");
  cap_entries[0].value.kind = AMQP_FIELD_KIND_BOOLEAN;
  cap_entries[0].value.value.boolean = 1;
  cap_table.num_entries = 1;
  cap_table.entries = cap_entries;

  prop_entries[0].key = amqp_literal_bytes("capabilities");
  prop_entries[0].value.kind = AMQP_FIELD_KIND_TABLE;
  prop_entries[0].value.value.table = cap_table;
  client_props.num_entries = 1;
  client_props.entries = prop_entries;

  die_on_amqp_error(
      amqp_login_with_properties(conn, "/", 0, 131072, 0, &client_props,
                                 AMQP_SASL_METHOD_PLAIN, "guest", "guest"),
      "Logging in");

  /* Bound synchronous RPC calls in case the broker blocks this connection. */
  rpc_timeout.tv_sec = 5;
  rpc_timeout.tv_usec = 0;
  die_on_error(amqp_set_rpc_timeout(conn, &rpc_timeout), "Setting RPC timeout");

  amqp_channel_open(conn, 1);
  die_on_amqp_error(amqp_get_rpc_reply(conn), "Opening channel");

  /* RabbitMQ sends connection.blocked after a publish while an alarm is set. */
  die_on_error(amqp_basic_publish(conn, 1, amqp_literal_bytes("amq.direct"),
                                  amqp_literal_bytes("blocked-probe"), 0, 0,
                                  NULL, probe_body),
               "Publishing probe message");

  printf("Waiting for connection.blocked/unblocked notifications...\n");
  start = now_microseconds();
  deadline = start + 60ULL * 1000000ULL;
  next_probe = start + 5ULL * 1000000ULL;
  for (;;) {
    uint64_t now = now_microseconds();
    uint64_t remaining_us;
    if (now >= deadline) {
      break;
    }
    remaining_us = deadline - now;
    if (remaining_us >= 1000000ULL) {
      wait_timeout.tv_sec = 1;
      wait_timeout.tv_usec = 0;
    } else {
      wait_timeout.tv_sec = 0;
      wait_timeout.tv_usec = (long)remaining_us;
    }

    amqp_maybe_release_buffers(conn);
    status = amqp_simple_wait_frame_noblock(conn, &frame, &wait_timeout);
    if (status == AMQP_STATUS_TIMEOUT) {
      now = now_microseconds();
      if (!is_blocked && now >= next_probe && now < deadline) {
        die_on_error(
            amqp_basic_publish(conn, 1, amqp_literal_bytes("amq.direct"),
                               amqp_literal_bytes("blocked-probe"), 0, 0, NULL,
                               probe_body),
            "Publishing probe message");
        next_probe = now + 5ULL * 1000000ULL;
      }
      continue;
    }
    die_on_error(status, "Waiting for frame");

    if (frame.frame_type == AMQP_FRAME_METHOD) {
      switch (frame.payload.method.id) {
        case AMQP_CONNECTION_BLOCKED_METHOD: {
          amqp_connection_blocked_t *blocked =
              (amqp_connection_blocked_t *)frame.payload.method.decoded;
          is_blocked = 1;
          printf("Connection blocked: %.*s\n", (int)blocked->reason.len,
                 (char *)blocked->reason.bytes);
          break;
        }
        case AMQP_CONNECTION_UNBLOCKED_METHOD:
          is_blocked = 0;
          printf("Connection unblocked\n");
          break;
        case AMQP_CONNECTION_CLOSE_METHOD: {
          amqp_connection_close_t *close =
              (amqp_connection_close_t *)frame.payload.method.decoded;
          amqp_connection_close_ok_t close_ok = {0};
          fprintf(stderr, "Connection closed by broker (%u): %.*s\n",
                  (unsigned)close->reply_code, (int)close->reply_text.len,
                  (char *)close->reply_text.bytes);
          status = amqp_send_method(conn, 0, AMQP_CONNECTION_CLOSE_OK_METHOD,
                                    &close_ok);
          if (status < 0) {
            fprintf(stderr, "Failed to send connection.close-ok: %s\n",
                    amqp_error_string2(status));
          }
          server_closed = 1;
          break;
        }
        default:
          fprintf(stderr, "Unexpected method received: %s (0x%08x)\n",
                  amqp_method_name(frame.payload.method.id),
                  (unsigned)frame.payload.method.id);
          break;
      }
      if (server_closed) {
        break;
      }
    }
  }

  if (server_closed) {
    amqp_destroy_connection(conn);
    return 1;
  }

  if (is_blocked) {
    printf("Connection is still blocked; attempting to close...\n");
  }

  reply = amqp_channel_close(conn, 1, AMQP_REPLY_SUCCESS);
  if (reply.reply_type == AMQP_RESPONSE_LIBRARY_EXCEPTION &&
      reply.library_error == AMQP_STATUS_TIMEOUT) {
    fprintf(stderr, "Closing channel timed out%s\n",
            is_blocked ? " because the broker is still blocking the connection"
                       : "");
    amqp_destroy_connection(conn);
    return 1;
  }
  die_on_amqp_error(reply, "Closing channel");

  reply = amqp_connection_close(conn, AMQP_REPLY_SUCCESS);
  if (reply.reply_type == AMQP_RESPONSE_LIBRARY_EXCEPTION &&
      reply.library_error == AMQP_STATUS_TIMEOUT) {
    fprintf(stderr, "Closing connection timed out%s\n",
            is_blocked ? " because the broker is still blocking the connection"
                       : "");
    amqp_destroy_connection(conn);
    return 1;
  }
  die_on_amqp_error(reply, "Closing connection");
  die_on_error(amqp_destroy_connection(conn), "Ending connection");

  return 0;
}
