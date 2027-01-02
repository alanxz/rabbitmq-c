# Copyright 2007 - 2021, Alan Antonuk and the rabbitmq-c contributors.
# SPDX-License-Identifier: mit

include_directories(
  ${LIBRABBITMQ_INCLUDE_DIRS}
  ${CMAKE_CURRENT_BINARY_DIR}/../librabbitmq/
  ${CMAKE_CURRENT_SOURCE_DIR}/../librabbitmq/)

add_definitions(-DHAVE_CONFIG_H)
add_definitions(-DAMQP_STATIC)

add_executable(test_parse_url test_parse_url.c)
target_link_libraries(test_parse_url rabbitmq-static)
add_test(parse_url test_parse_url)

add_executable(test_tables test_tables.c)
target_link_libraries(test_tables rabbitmq-static)
add_test(tables test_tables)
configure_file(test_tables.expected ${CMAKE_CURRENT_BINARY_DIR}/tests/test_tables.expected COPYONLY)

add_executable(test_status_enum
               test_status_enum.c)
target_link_libraries(test_status_enum rabbitmq-static)
add_test(status_enum test_status_enum)

add_executable(test_tune_connection test_tune_connection.c)
target_link_libraries(test_tune_connection rabbitmq-static)
add_test(tune_connection test_tune_connection)

add_executable(test_basic
               test_basic.c)
target_link_libraries(test_basic rabbitmq-static)

if (RUN_SYSTEM_TESTS)
  if (NOT APPLE)
    add_test(basic test_basic)
  endif()
endif(RUN_SYSTEM_TESTS)

add_executable(test_sasl_mechanism test_sasl_mechanism.c)
target_link_libraries(test_sasl_mechanism rabbitmq-static)
add_test(sasl_mechanism test_sasl_mechanism)

add_executable(test_merge_capabilities test_merge_capabilities.c)
target_link_libraries(test_merge_capabilities rabbitmq-static)
add_test(merge_capabilities test_merge_capabilities)

add_executable(test_send_frame test_send_frame.c)
target_link_libraries(test_send_frame rabbitmq-static)
add_test(send_frame test_send_frame)

add_executable(test_decode_bytes test_decode_bytes.c)
target_link_libraries(test_decode_bytes rabbitmq-static)
add_test(decode_bytes test_decode_bytes)

add_executable(test_handle_input_frame_validation test_handle_input_frame_validation.c)
target_link_libraries(test_handle_input_frame_validation rabbitmq-static)
add_test(handle_input_frame_validation test_handle_input_frame_validation)

add_executable(test_connection_state test_connection_state.c)
target_link_libraries(test_connection_state rabbitmq-static)
add_test(connection_state test_connection_state)

add_executable(test_read_message_body_size test_read_message_body_size.c)
target_link_libraries(test_read_message_body_size rabbitmq-static)
add_test(read_message_body_size test_read_message_body_size)

if (NOT WIN32)
  add_executable(test_socket_close test_socket_close.c)
  target_link_libraries(test_socket_close rabbitmq-static)
  if (ENABLE_SSL_SUPPORT)
    target_link_libraries(test_socket_close OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(test_socket_close PRIVATE WITH_SSL=1)
  endif()
  add_test(socket_close test_socket_close)
endif()

add_executable(test_consumer_cleanup test_consumer_cleanup.c)
target_link_libraries(test_consumer_cleanup rabbitmq-static)
add_test(consumer_cleanup test_consumer_cleanup)

add_executable(test_try_recv test_try_recv.c)
target_link_libraries(test_try_recv rabbitmq-static)
if (ENABLE_SSL_SUPPORT)
  target_link_libraries(test_try_recv OpenSSL::SSL OpenSSL::Crypto)
  target_compile_definitions(test_try_recv PRIVATE WITH_SSL=1)
endif()
add_test(try_recv test_try_recv)

if (ENABLE_SSL_SUPPORT)
  add_executable(test_ssl_hostname test_ssl_hostname.c)
  target_link_libraries(test_ssl_hostname rabbitmq-static OpenSSL::SSL
                        OpenSSL::Crypto)
  add_test(ssl_hostname test_ssl_hostname)
endif()
