// Copyright 2007 - 2021, Alan Antonuk and the rabbitmq-c contributors.
// SPDX-License-Identifier: mit

#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "tutorial_common.h"

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <time.h>
#include <unistd.h>
#endif
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef AMQP_TUTORIALS_HAVE_SSL
#include <rabbitmq-c/ssl_socket.h>
#endif
#include <rabbitmq-c/tcp_socket.h>

#define DEFAULT_URL "amqp://guest:guest@localhost:5672/%2F"
/* Ask the broker to send heartbeats this often (seconds). If the broker or the
 * network disappears, the library notices after ~2 missed heartbeats instead
 * of hanging forever. */
#define HEARTBEAT_SECONDS 30
#define CONNECT_TIMEOUT_SECONDS 10
#define RPC_TIMEOUT_SECONDS 10
#define CLOSE_TIMEOUT_SECONDS 2

static volatile sig_atomic_t interrupted = 0;

static void on_signal(int sig) {
  (void)sig;
  interrupted = 1;
}

static char *dup_string(const char *s) {
  size_t len = strlen(s) + 1;
  char *copy = malloc(len);
  if (copy != NULL) {
    memcpy(copy, s, len);
  }
  return copy;
}

char *tutorial_join_args(int first, int argc, char const *const *argv,
                         const char *fallback) {
  size_t len = 0;
  char *out;
  char *p;
  int i;

  if (first >= argc) {
    return dup_string(fallback);
  }

  for (i = first; i < argc; i++) {
    size_t part_len = strlen(argv[i]);
    if (i > first) {
      if (len == SIZE_MAX) {
        return NULL;
      }
      len++;
    }
    if (part_len > SIZE_MAX - len) {
      return NULL;
    }
    len += part_len;
  }
  if (len == SIZE_MAX) {
    return NULL;
  }

  out = malloc(len + 1);
  if (out == NULL) {
    return NULL;
  }

  p = out;
  for (i = first; i < argc; i++) {
    size_t part_len = strlen(argv[i]);
    if (i > first) {
      *p++ = ' ';
    }
    memcpy(p, argv[i], part_len);
    p += part_len;
  }
  *p = '\0';
  return out;
}

int tutorial_bytes_len(amqp_bytes_t bytes) {
  return bytes.len > (size_t)INT_MAX ? INT_MAX : (int)bytes.len;
}

char const *tutorial_bytes_ptr(amqp_bytes_t bytes) {
  return (bytes.len > 0 && bytes.bytes != NULL) ? (char const *)bytes.bytes
                                                : "";
}

void tutorial_install_signal_handlers(void) {
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
}

int tutorial_interrupted(void) { return interrupted; }

const char *tutorial_broker_url(int argc, char const *const *argv) {
  const char *env;
  if (argc > 1) {
    return argv[1];
  }
  env = getenv("RABBITMQ_URL");
  return (env != NULL && env[0] != '\0') ? env : DEFAULT_URL;
}

int tutorial_check_status(int status, char const *context) {
  if (status < 0) {
    fprintf(stderr, "%s: %s\n", context, amqp_error_string2(status));
    return TUTORIAL_ERROR;
  }
  return TUTORIAL_OK;
}

int tutorial_check_reply(amqp_rpc_reply_t reply, char const *context) {
  switch (reply.reply_type) {
    case AMQP_RESPONSE_NORMAL:
      return TUTORIAL_OK;

    case AMQP_RESPONSE_NONE:
      fprintf(stderr, "%s: missing RPC reply type\n", context);
      break;

    case AMQP_RESPONSE_LIBRARY_EXCEPTION:
      fprintf(stderr, "%s: %s\n", context,
              amqp_error_string2(reply.library_error));
      break;

    case AMQP_RESPONSE_SERVER_EXCEPTION:
      switch (reply.reply.id) {
        case AMQP_CONNECTION_CLOSE_METHOD: {
          amqp_connection_close_t *m =
              (amqp_connection_close_t *)reply.reply.decoded;
          fprintf(stderr, "%s: broker closed the connection: %u %.*s\n",
                  context, (unsigned)m->reply_code,
                  tutorial_bytes_len(m->reply_text),
                  tutorial_bytes_ptr(m->reply_text));
          break;
        }
        case AMQP_CHANNEL_CLOSE_METHOD: {
          amqp_channel_close_t *m = (amqp_channel_close_t *)reply.reply.decoded;
          fprintf(stderr, "%s: broker closed the channel: %u %.*s\n", context,
                  (unsigned)m->reply_code, tutorial_bytes_len(m->reply_text),
                  tutorial_bytes_ptr(m->reply_text));
          break;
        }
        default:
          fprintf(stderr, "%s: unexpected broker reply 0x%08X\n", context,
                  (unsigned)reply.reply.id);
          break;
      }
      break;
  }
  return TUTORIAL_ERROR;
}

int tutorial_connect(const char *url, amqp_connection_state_t *conn_out) {
  struct amqp_connection_info info;
  char *url_copy = NULL;
  amqp_connection_state_t conn = NULL;
  amqp_socket_t *socket = NULL;
  struct timeval timeout;
  int status;

  *conn_out = NULL;

  /* amqp_parse_url() modifies its input and the parsed fields point into it,
   * so it needs a writable copy that outlives the login call below. */
  url_copy = dup_string(url);
  if (url_copy == NULL) {
    fprintf(stderr, "Out of memory\n");
    return TUTORIAL_ERROR;
  }
  status = amqp_parse_url(url_copy, &info);
  if (status != AMQP_STATUS_OK) {
    fprintf(stderr, "Invalid broker URL: %s\n", amqp_error_string2(status));
    goto error;
  }

  conn = amqp_new_connection();
  if (conn == NULL) {
    fprintf(stderr, "Creating connection: out of memory\n");
    goto error;
  }

  timeout.tv_sec = CONNECT_TIMEOUT_SECONDS;
  timeout.tv_usec = 0;
  if (tutorial_check_status(amqp_set_handshake_timeout(conn, &timeout),
                            "Setting handshake timeout") != TUTORIAL_OK) {
    goto error;
  }

  timeout.tv_sec = RPC_TIMEOUT_SECONDS;
  timeout.tv_usec = 0;
  if (tutorial_check_status(amqp_set_rpc_timeout(conn, &timeout),
                            "Setting RPC timeout") != TUTORIAL_OK) {
    goto error;
  }

  if (info.ssl) {
#ifdef AMQP_TUTORIALS_HAVE_SSL
    socket = amqp_ssl_socket_new(conn);
    if (socket == NULL) {
      fprintf(stderr, "Creating socket failed\n");
      goto error;
    }
    /* Load the system CA bundle before opening the socket so peer verification
     * works out of the box. See amqp_ssl_connect.c for custom CA files. */
    status = amqp_ssl_socket_enable_default_verify_paths(socket);
    if (tutorial_check_status(status, "Loading default CA certificates") !=
        TUTORIAL_OK) {
      goto error;
    }
    /* Verify the broker certificate and hostname; never turn this off in
     * production. */
    amqp_ssl_socket_set_verify_peer(socket, 1);
    amqp_ssl_socket_set_verify_hostname(socket, 1);
#else
    fprintf(stderr, "This build of the examples has no TLS support\n");
    goto error;
#endif
  } else {
    socket = amqp_tcp_socket_new(conn);
    if (socket == NULL) {
      fprintf(stderr, "Creating socket failed\n");
      goto error;
    }
  }

  /* Bound the time spent connecting so a black-holed host can't hang us. */
  timeout.tv_sec = CONNECT_TIMEOUT_SECONDS;
  timeout.tv_usec = 0;
  status = amqp_socket_open_noblock(socket, info.host, info.port, &timeout);
  if (status != AMQP_STATUS_OK) {
    fprintf(stderr, "Opening socket to %s:%d: %s\n", info.host, info.port,
            amqp_error_string2(status));
    goto error;
  }

  if (tutorial_check_reply(
          amqp_login(conn, info.vhost, AMQP_DEFAULT_MAX_CHANNELS,
                     AMQP_DEFAULT_FRAME_SIZE, HEARTBEAT_SECONDS,
                     AMQP_SASL_METHOD_PLAIN, info.user, info.password),
          "Logging in") != TUTORIAL_OK) {
    goto error;
  }

  if (amqp_channel_open(conn, TUTORIAL_CHANNEL) == NULL) {
    tutorial_check_reply(amqp_get_rpc_reply(conn), "Opening channel");
    goto error;
  }

  /* The login strings were copied by amqp_login(), the URL buffer is no longer
   * needed. */
  free(url_copy);
  *conn_out = conn;
  return TUTORIAL_OK;

error:
  /* The socket is owned by the connection state and is freed with it. */
  if (conn != NULL) {
    amqp_destroy_connection(conn);
  }
  free(url_copy);
  return TUTORIAL_ERROR;
}

void tutorial_close(amqp_connection_state_t conn) {
  struct timeval timeout;

  if (conn == NULL) {
    return;
  }
  timeout.tv_sec = CLOSE_TIMEOUT_SECONDS;
  timeout.tv_usec = 0;
  amqp_set_rpc_timeout(conn, &timeout);
  /* Closing the connection implicitly closes all channels. Best effort: if the
   * connection is already dead this just fails fast. */
  amqp_connection_close(conn, AMQP_REPLY_SUCCESS);
  amqp_destroy_connection(conn);
}

int tutorial_handle_unexpected_frame(amqp_connection_state_t conn) {
  amqp_frame_t frame;
  int status = amqp_simple_wait_frame(conn, &frame);

  if (tutorial_check_status(status, "Reading frame") != TUTORIAL_OK) {
    return TUTORIAL_ERROR;
  }
  if (frame.frame_type != AMQP_FRAME_METHOD) {
    return TUTORIAL_OK;
  }

  switch (frame.payload.method.id) {
    case AMQP_BASIC_ACK_METHOD:
    case AMQP_BASIC_NACK_METHOD:
      /* Publisher confirmation. Only arrives if confirm.select was used. */
      return TUTORIAL_OK;

    case AMQP_BASIC_RETURN_METHOD: {
      /* An unroutable mandatory message came back; read header fields before
       * amqp_read_message() recycles/advances the frame pool, then drain the
       * returned content frames. */
      amqp_basic_return_t *m =
          (amqp_basic_return_t *)frame.payload.method.decoded;
      amqp_message_t message;
      fprintf(stderr,
              "Message returned as unroutable (routing_key='%.*s'): %u %.*s\n",
              tutorial_bytes_len(m->routing_key),
              tutorial_bytes_ptr(m->routing_key), (unsigned)m->reply_code,
              tutorial_bytes_len(m->reply_text),
              tutorial_bytes_ptr(m->reply_text));
      if (tutorial_check_reply(
              amqp_read_message(conn, frame.channel, &message, 0),
              "Reading returned message") != TUTORIAL_OK) {
        return TUTORIAL_ERROR;
      }
      amqp_destroy_message(&message);
      return TUTORIAL_RETURNED;
    }

    case AMQP_BASIC_CANCEL_METHOD: {
      amqp_basic_cancel_t *m =
          (amqp_basic_cancel_t *)frame.payload.method.decoded;
      fprintf(stderr, "Broker cancelled consumer '%.*s'\n",
              tutorial_bytes_len(m->consumer_tag),
              tutorial_bytes_ptr(m->consumer_tag));
      return TUTORIAL_ERROR;
    }

    case AMQP_CHANNEL_CLOSE_METHOD: {
      /* Channel-level error (e.g. publishing to a missing exchange). Recovery
       * means opening a new channel and redoing declarations/consumers. */
      amqp_channel_close_t *m =
          (amqp_channel_close_t *)frame.payload.method.decoded;
      amqp_channel_close_ok_t ok = {0};
      fprintf(stderr, "Broker closed the channel: %u %.*s\n",
              (unsigned)m->reply_code, tutorial_bytes_len(m->reply_text),
              tutorial_bytes_ptr(m->reply_text));
      amqp_send_method(conn, frame.channel, AMQP_CHANNEL_CLOSE_OK_METHOD, &ok);
      return TUTORIAL_ERROR;
    }

    case AMQP_CONNECTION_CLOSE_METHOD: {
      /* Connection-level error. Reply with connection.close-ok per AMQP 0-9-1
       * so the broker closes promptly. Recovery means reconnecting from
       * scratch. */
      amqp_connection_close_t *m =
          (amqp_connection_close_t *)frame.payload.method.decoded;
      amqp_connection_close_ok_t ok = {0};
      fprintf(stderr, "Broker closed the connection: %u %.*s\n",
              (unsigned)m->reply_code, tutorial_bytes_len(m->reply_text),
              tutorial_bytes_ptr(m->reply_text));
      amqp_send_method(conn, 0, AMQP_CONNECTION_CLOSE_OK_METHOD, &ok);
      return TUTORIAL_ERROR;
    }

    default:
      fprintf(stderr, "Unexpected method 0x%08X from broker\n",
              (unsigned)frame.payload.method.id);
      return TUTORIAL_ERROR;
  }
}

tutorial_wait_result tutorial_wait_for_message(amqp_connection_state_t conn,
                                               amqp_envelope_t *envelope,
                                               int timeout_seconds) {
  struct timeval timeout;
  amqp_rpc_reply_t reply;

  timeout.tv_sec = timeout_seconds;
  timeout.tv_usec = 0;

  /* Returns memory held by the previous message back to the library. */
  amqp_maybe_release_buffers(conn);
  reply = amqp_consume_message(conn, envelope, &timeout, 0);

  if (reply.reply_type == AMQP_RESPONSE_NORMAL) {
    return TUTORIAL_WAIT_MESSAGE;
  }

  if (reply.reply_type == AMQP_RESPONSE_LIBRARY_EXCEPTION) {
    if (reply.library_error == AMQP_STATUS_TIMEOUT) {
      return TUTORIAL_WAIT_IDLE;
    }
    if (reply.library_error == AMQP_STATUS_UNEXPECTED_STATE) {
      int rc = tutorial_handle_unexpected_frame(conn);
      if (rc == TUTORIAL_OK) {
        return TUTORIAL_WAIT_IDLE;
      }
      if (rc == TUTORIAL_RETURNED) {
        return TUTORIAL_WAIT_RETURNED;
      }
      return TUTORIAL_WAIT_FAILED;
    }
  }

  /* Socket closed, heartbeat timeout, ...: fatal for this connection. A long
   * lived service would reconnect here with backoff. */
  tutorial_check_reply(reply, "Consuming");
  return TUTORIAL_WAIT_FAILED;
}

void tutorial_sleep_ms(unsigned int ms) {
#ifdef _WIN32
  Sleep(ms);
#else
  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (long)(ms % 1000) * 1000000L;
  nanosleep(&ts, NULL);
#endif
}

unsigned long tutorial_pid(void) {
#ifdef _WIN32
  return (unsigned long)_getpid();
#else
  return (unsigned long)getpid();
#endif
}
