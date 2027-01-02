// Copyright 2007 - 2021, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

/*
 * RabbitMQ tutorial 5 ("Topics"): the log emitter.
 * https://www.rabbitmq.com/tutorials/tutorial-five-python
 *
 * Publishes a log message to the "topic_logs" topic exchange. The routing key
 * is a dot-separated list of words, e.g. "kern.critical" (facility.severity).
 * Queues bind with patterns where `*` matches exactly one word and `#` matches
 * zero or more words.
 *
 * Usage: topics_emit_log_topic [amqp-url] [routing-key] [message...]
 *   topics_emit_log_topic amqp://guest:guest@localhost:5672/%2F kern.critical \
 *     "A critical kernel error"
 */

#include <stdio.h>
#include <stdlib.h>

#include <rabbitmq-c/amqp.h>

#include "tutorial_common.h"

#define EXCHANGE_NAME "topic_logs"

int main(int argc, char const *const *argv) {
  amqp_connection_state_t conn = NULL;
  char const *routing_key = argc > 2 ? argv[2] : "anonymous.info";
  char *body = NULL;
  int exit_code = EXIT_FAILURE;

  body = tutorial_join_args(3, argc, argv, "Hello World!");
  if (body == NULL) {
    fprintf(stderr, "Out of memory\n");
    return exit_code;
  }

  if (tutorial_connect(tutorial_broker_url(argc, argv), &conn) != TUTORIAL_OK) {
    goto out;
  }

  if (amqp_exchange_declare(conn, TUTORIAL_CHANNEL,
                            amqp_cstring_bytes(EXCHANGE_NAME),
                            amqp_cstring_bytes("topic"), /*passive*/ 0,
                            /*durable*/ 1, /*auto_delete*/ 0, /*internal*/ 0,
                            amqp_empty_table) == NULL) {
    tutorial_check_reply(amqp_get_rpc_reply(conn), "Declaring exchange");
    goto out;
  }

  if (tutorial_check_status(
          amqp_basic_publish(
              conn, TUTORIAL_CHANNEL, amqp_cstring_bytes(EXCHANGE_NAME),
              amqp_cstring_bytes(routing_key),
              /*mandatory*/ 0, /*immediate*/ 0, NULL, amqp_cstring_bytes(body)),
          "Publishing") != TUTORIAL_OK) {
    goto out;
  }

  printf(" [x] Sent %s:'%s'\n", routing_key, body);
  exit_code = EXIT_SUCCESS;

out:
  tutorial_close(conn);
  free(body);
  return exit_code;
}
