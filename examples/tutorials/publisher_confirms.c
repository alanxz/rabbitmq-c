// Copyright 2007 - 2021, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

/*
 * RabbitMQ tutorial 7 ("Publisher Confirms").
 * https://www.rabbitmq.com/tutorials/tutorial-seven-java
 *
 * Without confirms, amqp_basic_publish() returning success only means the bytes
 * were written to the socket. With confirms the broker acknowledges (basic.ack)
 * each message once it has taken responsibility for it, or rejects it
 * (basic.nack) if it could not. This example publishes messages in batches and
 * waits for every message in a batch to be confirmed before sending the next,
 * which bounds how many messages can be in doubt at once.
 *
 * Handles all the outcomes a publisher must be prepared for:
 *  - ack (single and "multiple"): the message is safe
 *  - nack: the broker could not handle it; the caller decides whether to retry
 *  - basic.return: mandatory message was unroutable (an ack still follows)
 *  - no confirmation within the timeout, or the channel/connection closing
 *
 * Usage: publisher_confirms [amqp-url] [message-count]
 */

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <rabbitmq-c/amqp.h>

#include "tutorial_common.h"

#define QUEUE_NAME "confirm_queue"
#define BATCH_SIZE 100
#define DEFAULT_MESSAGE_COUNT 1000
#define CONFIRM_TIMEOUT_SECONDS 10

typedef struct {
  uint64_t published; /* delivery tags handed out so far (tags start at 1) */
  uint64_t acked;
  uint64_t nacked;
  uint64_t returned;
} confirm_state;

/* Records a confirmation for `tag`; if `multiple`, for every unsettled tag in
 * the current batch up to `tag`. */
static void settle_batch(confirm_state *st, uint64_t batch_start,
                         size_t batch_len, uint8_t *pending, size_t *remaining,
                         uint64_t tag, int multiple, int nack) {
  uint64_t batch_end;

  if (tag < batch_start) {
    return;
  }
  batch_end = batch_start + (uint64_t)batch_len - 1;

  if (multiple) {
    uint64_t end = tag < batch_end ? tag : batch_end;
    uint64_t t;
    for (t = batch_start; t <= end; t++) {
      if (pending[t - batch_start]) {
        pending[t - batch_start] = 0;
        (*remaining)--;
        if (nack) {
          st->nacked++;
        } else {
          st->acked++;
        }
      }
    }
  } else if (tag <= batch_end && pending[tag - batch_start]) {
    pending[tag - batch_start] = 0;
    (*remaining)--;
    if (nack) {
      st->nacked++;
    } else {
      st->acked++;
    }
  }
}

/* Blocks until every message in [batch_start, batch_start + batch_len - 1] has
 * been confirmed or the per-batch deadline expires. */
static int wait_for_confirms(amqp_connection_state_t conn, confirm_state *st,
                             uint64_t batch_start, size_t batch_len) {
  uint8_t pending[BATCH_SIZE];
  size_t remaining = batch_len;
  time_t deadline = time(NULL) + CONFIRM_TIMEOUT_SECONDS;

  memset(pending, 1, batch_len);

  while (remaining > 0) {
    time_t now = time(NULL);
    struct timeval timeout;
    amqp_frame_t frame;
    int status;

    if (now >= deadline) {
      fprintf(stderr, "Timed out: %zu message(s) never confirmed\n", remaining);
      return TUTORIAL_ERROR;
    }
    timeout.tv_sec = (long)(deadline - now);
    timeout.tv_usec = 0;

    amqp_maybe_release_buffers(conn);
    status = amqp_simple_wait_frame_noblock(conn, &frame, &timeout);

    if (status == AMQP_STATUS_TIMEOUT) {
      fprintf(stderr, "Timed out: %zu message(s) never confirmed\n", remaining);
      return TUTORIAL_ERROR;
    }
    if (tutorial_check_status(status, "Waiting for confirms") != TUTORIAL_OK) {
      return TUTORIAL_ERROR;
    }
    if (frame.frame_type != AMQP_FRAME_METHOD) {
      continue;
    }

    switch (frame.payload.method.id) {
      case AMQP_BASIC_ACK_METHOD: {
        amqp_basic_ack_t *ack =
            (amqp_basic_ack_t *)frame.payload.method.decoded;
        settle_batch(st, batch_start, batch_len, pending, &remaining,
                     ack->delivery_tag, ack->multiple, /*nack*/ 0);
        break;
      }
      case AMQP_BASIC_NACK_METHOD: {
        amqp_basic_nack_t *nack =
            (amqp_basic_nack_t *)frame.payload.method.decoded;
        settle_batch(st, batch_start, batch_len, pending, &remaining,
                     nack->delivery_tag, nack->multiple, /*nack*/ 1);
        break;
      }
      case AMQP_BASIC_RETURN_METHOD: {
        /* The returned message's header and body frames follow and must be
         * consumed to keep the connection in sync. */
        amqp_message_t returned;
        if (tutorial_check_reply(
                amqp_read_message(conn, frame.channel, &returned, 0),
                "Reading returned message") != TUTORIAL_OK) {
          return TUTORIAL_ERROR;
        }
        amqp_destroy_message(&returned);
        st->returned++;
        break;
      }
      case AMQP_CHANNEL_CLOSE_METHOD: {
        amqp_rpc_reply_t reply;
        amqp_channel_close_ok_t ok = {0};
        memset(&reply, 0, sizeof(reply));
        reply.reply_type = AMQP_RESPONSE_SERVER_EXCEPTION;
        reply.reply = frame.payload.method;
        tutorial_check_reply(reply, "Publishing");
        amqp_send_method(conn, frame.channel, AMQP_CHANNEL_CLOSE_OK_METHOD,
                         &ok);
        return TUTORIAL_ERROR;
      }
      case AMQP_CONNECTION_CLOSE_METHOD: {
        amqp_rpc_reply_t reply;
        amqp_connection_close_ok_t ok = {0};
        memset(&reply, 0, sizeof(reply));
        reply.reply_type = AMQP_RESPONSE_SERVER_EXCEPTION;
        reply.reply = frame.payload.method;
        tutorial_check_reply(reply, "Publishing");
        amqp_send_method(conn, 0, AMQP_CONNECTION_CLOSE_OK_METHOD, &ok);
        return TUTORIAL_ERROR;
      }
      default:
        fprintf(stderr, "Unexpected method 0x%08X while waiting for confirms\n",
                (unsigned)frame.payload.method.id);
        return TUTORIAL_ERROR;
    }
  }
  return TUTORIAL_OK;
}

int main(int argc, char const *const *argv) {
  amqp_connection_state_t conn = NULL;
  confirm_state st;
  uint64_t batch_start = 1;
  unsigned long count = DEFAULT_MESSAGE_COUNT;
  unsigned long i;
  int exit_code = EXIT_FAILURE;

  memset(&st, 0, sizeof(st));

  if (argc > 2) {
    char *end;
    if (argv[2][0] < '0' || argv[2][0] > '9') {
      fprintf(stderr, "Usage: %s [amqp-url] [message-count]\n", argv[0]);
      return exit_code;
    }
    errno = 0;
    count = strtoul(argv[2], &end, 10);
    if (errno != 0 || end == argv[2] || *end != '\0' || count == 0) {
      fprintf(stderr, "Usage: %s [amqp-url] [message-count]\n", argv[0]);
      return exit_code;
    }
  }

  if (tutorial_connect(tutorial_broker_url(argc, argv), &conn) != TUTORIAL_OK) {
    return exit_code;
  }

  if (amqp_queue_declare(conn, TUTORIAL_CHANNEL, amqp_cstring_bytes(QUEUE_NAME),
                         /*passive*/ 0, /*durable*/ 1, /*exclusive*/ 0,
                         /*auto_delete*/ 0, amqp_empty_table) == NULL) {
    tutorial_check_reply(amqp_get_rpc_reply(conn), "Declaring queue");
    goto out;
  }

  /* Puts the channel in confirm mode. Irreversible for the channel's life. */
  if (amqp_confirm_select(conn, TUTORIAL_CHANNEL) == NULL) {
    tutorial_check_reply(amqp_get_rpc_reply(conn), "Enabling confirms");
    goto out;
  }

  for (i = 0; i < count; i++) {
    char body[32];
    amqp_basic_properties_t props;

    snprintf(body, sizeof(body), "message %lu", i + 1);
    memset(&props, 0, sizeof(props));
    props._flags = AMQP_BASIC_CONTENT_TYPE_FLAG | AMQP_BASIC_DELIVERY_MODE_FLAG;
    props.content_type = amqp_cstring_bytes("text/plain");
    props.delivery_mode = AMQP_DELIVERY_PERSISTENT;

    if (tutorial_check_status(
            amqp_basic_publish(conn, TUTORIAL_CHANNEL, amqp_empty_bytes,
                               amqp_cstring_bytes(QUEUE_NAME),
                               /*mandatory*/ 1, /*immediate*/ 0, &props,
                               amqp_cstring_bytes(body)),
            "Publishing") != TUTORIAL_OK) {
      goto out;
    }
    st.published++;

    if (st.published % BATCH_SIZE == 0 || i + 1 == count) {
      size_t batch_len = (size_t)(st.published - batch_start + 1);
      if (wait_for_confirms(conn, &st, batch_start, batch_len) != TUTORIAL_OK) {
        goto out;
      }
      batch_start = st.published + 1;
    }
  }

  printf(" [x] Published %" PRIu64 " messages: %" PRIu64 " acked, %" PRIu64
         " nacked, %" PRIu64 " returned as unroutable\n",
         st.published, st.acked, st.nacked, st.returned);
  /* A nack or a return means at least one message was not safely delivered. */
  exit_code =
      (st.nacked == 0 && st.returned == 0) ? EXIT_SUCCESS : EXIT_FAILURE;

out:
  tutorial_close(conn);
  return exit_code;
}
