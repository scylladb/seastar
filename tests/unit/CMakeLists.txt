#
# This file is open source software, licensed to you under the terms
# of the Apache License, Version 2.0 (the "License").  See the NOTICE file
# distributed with this work for additional information regarding copyright
# ownership.  You may not use this file except in compliance with the License.
#
# You may obtain a copy of the License at
#
#   http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing,
# software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
# KIND, either express or implied.  See the License for the
# specific language governing permissions and limitations
# under the License.
#

#
# Copyright (C) 2018 Scylladb, Ltd.
#

# Logical target for all unit tests.
add_custom_target (unit_tests)

set (Seastar_UNIT_TEST_SMP
  2
  CACHE
  STRING
  "Run unit tests with this many cores.")

# Check if the compiler supports -fsanitize=fuzzer (compile and link)
include (CheckCXXSourceCompiles)
include (CMakePushCheckState)
cmake_push_check_state ()
set (CMAKE_REQUIRED_FLAGS "-fsanitize=fuzzer")
set (CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=fuzzer")
check_cxx_source_compiles ("
extern \"C\" int LLVMFuzzerTestOneInput(const char*, long) { return 0; }
" Seastar_FUZZER_SUPPORTED)
cmake_pop_check_state ()

if (Seastar_FUZZER_SUPPORTED)
  # Logical target for all fuzz tests.
  add_custom_target (fuzz_tests)

  # Maximum time in seconds for each fuzz test when run via ctest.
  # Default to 1 minute in Fuzz mode, 1 second otherwise.
  if (CMAKE_BUILD_TYPE STREQUAL "Fuzz")
    set (default_fuzz_time 60)
  else ()
    set (default_fuzz_time 1)
  endif ()
  set (Seastar_FUZZ_MAX_TIME ${default_fuzz_time} CACHE STRING "Maximum time in seconds for fuzz tests")
endif ()

#
# Define a new unit test with the given name.
#
# seastar_add_test (name
#   [KIND {SEASTAR,BOOST,CUSTOM,FUZZ}]
#   [SOURCES source1 source2 ... sourcen]
#   [WORKING_DIRECTORY dir]
#   [LIBRARIES library1 library2 ... libraryn]
#   [RUN_ARGS arg1 arg2 ... argn])
#
# There are four kinds of test we support (the KIND parameter):
#
# - SEASTAR: Unit tests which use macros like `SEASTAR_TEST_CASE`
# - BOOST: Unit tests which use macros like `BOOST_AUTO_TEST_CASE`
# - CUSTOM: Custom tests which need to be specified
# - FUZZ: Fuzz tests using libFuzzer (requires compiler support)
#
# SEASTAR and BOOST tests will have their output saved for interpretation by the Jenkins continuous integration service
# if this is configured for the build.
#
# KIND can be omitted, in which case it is assumed to be SEASTAR.
#
# If SOURCES is provided, then the test files are first compiled into an executable which has the same name as the test
# but with a suffix ("_test", or "_fuzz" for FUZZ tests).
#
# WORKING_DIRECTORY can be optionally provided to choose where the test is executed.
#
# If LIBRARIES is provided along with SOURCES, then the executable is additionally linked with these libraries.
#
# RUN_ARGS are optional additional arguments to pass to the executable. For SEASTAR tests, these come after `--`. For
# CUSTOM tests with no SOURCES, this parameter can be used to specify the executable name as well as its arguments since
# no executable is compiled. For FUZZ tests, these are passed directly to libFuzzer (e.g., -max_len=100).
#
function (seastar_add_test name)
  set (test_kinds
    SEASTAR
    BOOST
    CUSTOM
    FUZZ)

  cmake_parse_arguments (parsed_args
    ""
    "WORKING_DIRECTORY;KIND;FILTER;TARGET"
    "RUN_ARGS;SOURCES;LIBRARIES;DEPENDS"
    ${ARGN})

  if (NOT parsed_args_KIND)
    set (parsed_args_KIND SEASTAR)
  elseif (NOT (parsed_args_KIND IN_LIST test_kinds))
    message (FATAL_ERROR "Invalid test kind. KIND must be one of ${test_kinds}")
  endif ()

  # FUZZ tests require compiler support
  if (parsed_args_KIND STREQUAL "FUZZ" AND NOT Seastar_FUZZER_SUPPORTED)
    message (STATUS "Skipping fuzz test ${name}: compiler does not support -fsanitize=fuzzer")
    return ()
  endif ()

  if (parsed_args_TARGET)
    # Run a filtered subset of cases from another test's already-built
    # executable, so independent subsets can execute concurrently without
    # rebuilding the shared binary.
    if (NOT parsed_args_FILTER)
      message (FATAL_ERROR "TARGET requires FILTER for ${name}")
    endif ()

    set (executable_target test_unit_${parsed_args_TARGET})
    set (test_name_prefix Seastar.unit)
  elseif (parsed_args_SOURCES)
    # These may be unused.
    seastar_jenkins_arguments (${name} jenkins_args)

    #
    # Each kind of test must populate the `args` and `libraries` lists.
    #

    set (libraries "${parsed_args_LIBRARIES}")

    set (args "")
    if (parsed_args_KIND STREQUAL "SEASTAR")
      list (APPEND libraries
        seastar_testing
        seastar_private)

      if (NOT (Seastar_JENKINS STREQUAL ""))
        list (APPEND args ${jenkins_args})
      endif ()

      list (APPEND args -- -c ${Seastar_UNIT_TEST_SMP})
    elseif (parsed_args_KIND STREQUAL "BOOST")
      list (APPEND libraries
        Boost::unit_test_framework
        Boost::dynamic_linking
        seastar_private)

      if (NOT (Seastar_JENKINS STREQUAL ""))
        list (APPEND args ${jenkins_args})
      endif ()
    elseif (parsed_args_KIND STREQUAL "FUZZ")
      list (APPEND libraries seastar_private)
      # Fuzz tests get -max_total_time automatically
      list (APPEND args -max_total_time=${Seastar_FUZZ_MAX_TIME})
    endif ()

    list (APPEND args ${parsed_args_RUN_ARGS})

    # Set up target name and output name based on test kind
    if (parsed_args_KIND STREQUAL "FUZZ")
      set (executable_target fuzz_${name})
      set (output_name ${name}_fuzz)
      set (test_group fuzz_tests)
      set (test_name_prefix Seastar.fuzz)
    else ()
      set (executable_target test_unit_${name})
      set (output_name ${name}_test)
      set (test_group unit_tests)
      set (test_name_prefix Seastar.unit)
    endif ()

    add_executable (${executable_target} ${parsed_args_SOURCES})

    target_link_libraries (${executable_target}
      PRIVATE ${libraries})

    # FUZZ tests use libFuzzer which provides its own main
    if (parsed_args_KIND STREQUAL "FUZZ")
      target_compile_options (${executable_target}
        PRIVATE -fsanitize=fuzzer)
      target_link_options (${executable_target}
        PRIVATE -fsanitize=fuzzer)
    else ()
      target_compile_definitions (${executable_target}
        PRIVATE
          SEASTAR_TESTING_MAIN
          SEASTAR_TESTING_WITH_NETWORKING=$<BOOL:${Seastar_ENABLE_TESTS_ACCESSING_INTERNET}>)

      if ((Seastar_STACK_GUARDS STREQUAL "ON") OR
          ((Seastar_STACK_GUARDS STREQUAL "DEFAULT") AND
           (CMAKE_BUILD_TYPE IN_LIST Seastar_STACK_GUARD_MODES)))
        target_compile_definitions (${executable_target}
          PRIVATE
            SEASTAR_THREAD_STACK_GUARDS)
      endif ()

      if (Seastar_HEAP_PROFILING)
        target_compile_definitions (${executable_target}
          PRIVATE
            SEASTAR_HEAPPROF)
      endif ()
    endif ()

    target_include_directories (${executable_target}
      PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${Seastar_SOURCE_DIR}/src)

    set_target_properties (${executable_target}
      PROPERTIES
        OUTPUT_NAME ${output_name})

    add_dependencies (${test_group} ${executable_target})
    set (forwarded_args COMMAND ${CMAKE_COMMAND} -E env "${Seastar_TEST_ENVIRONMENT}" $<TARGET_FILE:${executable_target}> ${args})
  else ()
    if (NOT (parsed_args_KIND STREQUAL "CUSTOM"))
      message (FATAL_ERROR "SOURCES are required for ${parsed_args_KIND} tests")
    endif ()

    set (executable_target test_unit_${name})
    set (test_name_prefix Seastar.unit)
    set (forwarded_args COMMAND ${CMAKE_COMMAND} -E env "${Seastar_TEST_ENVIRONMENT}" ${parsed_args_RUN_ARGS})
  endif ()

  if (parsed_args_FILTER)
    # Build the (possibly shared) executable once via a fixture, so shards
    # that reuse it via TARGET don't race to rebuild it concurrently.
    set (build_test Seastar.unit.${executable_target}_build)
    set (build_fixture ${executable_target}_ctest_build)
    if (NOT TEST ${build_test})
      add_test (
        NAME ${build_test}
        COMMAND ${CMAKE_COMMAND} --build ${Seastar_BINARY_DIR} --target ${executable_target} --parallel 4)
      set_tests_properties (${build_test}
        PROPERTIES
          FIXTURES_SETUP ${build_fixture}
          TIMEOUT 1800
          PROCESSORS 4)
    endif ()

    add_test (
      NAME ${test_name_prefix}.${name}
      # Unquoted: Seastar_TEST_ENVIRONMENT is a ;-separated list that must
      # expand to multiple `-E env` arguments, not a single literal string.
      COMMAND ${CMAKE_COMMAND} -E env ${Seastar_TEST_ENVIRONMENT}
        $<TARGET_FILE:${executable_target}>
        --run_test=${parsed_args_FILTER}
        -- -c ${Seastar_UNIT_TEST_SMP})

    set_tests_properties (${test_name_prefix}.${name}
      PROPERTIES
        FIXTURES_REQUIRED ${build_fixture}
        TIMEOUT ${Seastar_TEST_TIMEOUT})
    return ()
  endif ()

  #
  # We expect `forwarded_args` to be populated correctly at this point.
  #

  set (target ${executable_target}_run)

  if (parsed_args_WORKING_DIRECTORY)
    list (APPEND forwarded_args WORKING_DIRECTORY ${parsed_args_WORKING_DIRECTORY})
  endif ()

  if (parsed_args_DEPENDS)
    add_dependencies(${executable_target} ${parsed_args_DEPENDS})
  endif()

  add_custom_target (${target}
    ${forwarded_args}
    USES_TERMINAL)

  add_test (
    NAME ${test_name_prefix}.${name}
    COMMAND ${CMAKE_COMMAND} --build ${Seastar_BINARY_DIR} --target ${target})

  set_tests_properties (${test_name_prefix}.${name}
    PROPERTIES
      TIMEOUT ${Seastar_TEST_TIMEOUT})
endfunction ()

#
# Define a new custom unit test whose entry point is a Seastar application.
#
# seastar_add_app_test (name
#   [SOURCES source1 source2 ... sourcen]
#   [LIBRARIES library1 library2 ... libraryn]
#   [RUN_ARGS arg1 arg2 ... argn])
#
# These kinds of tests are structured like Seastar applications.
#
# These tests always link against `seastar_private` and are always invoked with
# `-c ${Seastar_UNIT_TEST_SMP}`.
#
function (seastar_add_app_test name)
  cmake_parse_arguments (parsed_args
    ""
    ""
    "RUN_ARGS;SOURCES;LIBRARIES"
    ${ARGN})

  seastar_add_test (${name}
    KIND CUSTOM
    SOURCES ${parsed_args_SOURCES}
    LIBRARIES
      seastar_private
      ${parsed_args_LIBRARIES}
    RUN_ARGS
      -c ${Seastar_UNIT_TEST_SMP}
      ${parsed_args_RUN_ARGS})
endfunction ()

function (prepend_each var prefix)
  set (result "")

  foreach (x ${ARGN})
    list (APPEND result ${prefix}/${x})
  endforeach ()

  set (${var} ${result} PARENT_SCOPE)
endfunction ()

add_custom_target (test_unit
  COMMAND ctest --verbose --parallel -R Seastar.unit
  USES_TERMINAL)

seastar_add_test (abort_source
  SOURCES abort_source_test.cc)

seastar_add_test (alloc
  SOURCES alloc_test.cc)

if (NOT Seastar_EXECUTE_ONLY_FAST_TESTS)
  set (allocator_test_args "")
else ()
  if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    set (allocator_test_args --iterations 5)
  else ()
    set (allocator_test_args --time 0.1)
  endif ()
endif ()

seastar_add_test (allocator
  SOURCES allocator_test.cc
  RUN_ARGS ${allocator_test_args})

seastar_add_app_test (alien
  SOURCES alien_test.cc)

seastar_add_test (checked_ptr
  SOURCES checked_ptr_test.cc)

seastar_add_test (temporary_buffer
  SOURCES temporary_buffer_test.cc)

seastar_add_test (chunked_fifo
  KIND BOOST
  SOURCES chunked_fifo_test.cc)

seastar_add_test (linux_perf_event
  KIND BOOST
  SOURCES linux_perf_event_test.cc ../perf/linux_perf_event.cc)

seastar_add_test (chunk_parsers
  SOURCES chunk_parsers_test.cc)

seastar_add_test (circular_buffer
  KIND BOOST
  SOURCES circular_buffer_test.cc)

seastar_add_test (circular_buffer_fixed_capacity
  KIND BOOST
  SOURCES circular_buffer_fixed_capacity_test.cc)

seastar_add_test (condition_variable
  SOURCES condition_variable_test.cc)

seastar_add_test (connect
  SOURCES connect_test.cc)

seastar_add_test (content_source
  SOURCES content_source_test.cc)

seastar_add_test (coroutines
  SOURCES coroutines_test.cc)

seastar_add_test (generator
  SOURCES generator_test.cc)

seastar_add_test (defer
  KIND BOOST
  SOURCES defer_test.cc)

seastar_add_test (deleter
  KIND BOOST
  SOURCES deleter_test.cc)

seastar_add_test (directory
  SOURCES directory_test.cc)

seastar_add_test (distributed
  SOURCES distributed_test.cc)

seastar_add_test (dns
  SOURCES dns_test.cc)

seastar_add_test (execution_stage
  SOURCES execution_stage_test.cc)

seastar_add_test (expiring_fifo
  SOURCES expiring_fifo_test.cc)

seastar_add_test (abortable_fifo
  SOURCES abortable_fifo_test.cc)

seastar_add_test (io_queue
  SOURCES io_queue_test.cc)
set_tests_properties (Seastar.unit.io_queue
  PROPERTIES
    RUN_SERIAL TRUE)

if (Seastar_LTTNG)
  add_custom_target (test_unit_io_trace_lttng_run
    COMMAND ${CMAKE_COMMAND} -E env ${Seastar_TEST_ENVIRONMENT}
      ${CMAKE_CURRENT_SOURCE_DIR}/io_trace_test.py
      --io-tester $<TARGET_FILE:app_io_tester>
    USES_TERMINAL)
  add_dependencies (test_unit_io_trace_lttng_run app_io_tester)
  add_test (
    NAME Seastar.unit.io_trace_lttng
    COMMAND ${CMAKE_COMMAND} --build ${Seastar_BINARY_DIR} --target test_unit_io_trace_lttng_run)
  set_tests_properties (Seastar.unit.io_trace_lttng
    PROPERTIES
      TIMEOUT ${Seastar_TEST_TIMEOUT}
      # Exclusive host-wide LTTng session; concurrent I/O from other
      # tests can starve its event stream and drop trace events.
      RUN_SERIAL TRUE)
endif ()

seastar_add_test (fair_queue
  SOURCES fair_queue_test.cc)

seastar_add_test (file_io
  SOURCES file_io_test.cc)

seastar_add_test (pipe_stream
  SOURCES pipe_stream_test.cc)

seastar_add_test (file_utils
  SOURCES
    file_utils_test.cc
    expected_exception.hh)

seastar_add_test (foreign_ptr
  SOURCES foreign_ptr_test.cc)

seastar_add_test (fsnotifier
  SOURCES fsnotifier_test.cc)

seastar_add_test (fstream
  SOURCES
    fstream_test.cc
    mock_file.hh)

seastar_add_test (futures
  SOURCES
    futures_test.cc
    expected_exception.hh)

seastar_add_test (sharded
  SOURCES sharded_test.cc)

seastar_add_test (httpd
  SOURCES
    httpd_test.cc
    loopback_socket.hh
    memory-data-sink.hh
  DEPENDS testcrt mtls_certs
  LIBRARIES Boost::filesystem
  WORKING_DIRECTORY ${Seastar_BINARY_DIR})

seastar_add_test (websocket
  SOURCES websocket_test.cc)

seastar_add_test (ipv6
  SOURCES ipv6_test.cc)

seastar_add_test (network_interface
  SOURCES network_interface_test.cc)

seastar_add_test (json_formatter
  SOURCES
    json_formatter_test.cc
    memory-data-sink.hh)

seastar_add_test (libc_wrapper
  SOURCES libc_wrapper_test.cc)

seastar_add_test (locking
  SOURCES locking_test.cc)

seastar_add_test (lowres_clock
  SOURCES lowres_clock_test.cc)

seastar_add_test (metrics
  SOURCES metrics_test.cc)

seastar_add_test (net_config
  KIND BOOST
  SOURCES net_config_test.cc)

seastar_add_test (noncopyable_function
  KIND BOOST
  SOURCES noncopyable_function_test.cc)

seastar_add_test (input_stream
  SOURCES input_stream_test.cc)

seastar_add_test (output_stream
  SOURCES
    output_stream_test.cc
    memory-data-sink.hh)

seastar_add_test (packet
  KIND BOOST
  SOURCES packet_test.cc)

seastar_add_test (program_options
  KIND BOOST
  SOURCES program_options_test.cc)

seastar_add_test (proxy_protocol
  SOURCES proxy_protocol_test.cc)

seastar_add_test (queue
  SOURCES queue_test.cc)

seastar_add_test (request_parser
  SOURCES request_parser_test.cc)

seastar_add_test (rpc_core
  SOURCES
    loopback_socket.hh
    rpc_test.cc
  FILTER "test_rpc_connect*,test_rpc_connect_multi_compression_algo*,test_rpc_connect_abort*,test_rpc_cancel*,test_message_to_big*,test_rpc_remote_verb_error*")
seastar_add_test (rpc_stream
  TARGET rpc_core
  FILTER "test_stream_*")
seastar_add_test (rpc_scheduling
  TARGET rpc_core
  FILTER "test_rpc_client_send_glitch*,test_rpc_server_send_glitch*,test_rpc_scheduling*")
seastar_add_test (rpc_compression
  TARGET rpc_core
  FILTER "test_lz4_*,test_compressor_empty_frames*")
seastar_add_test (rpc_timeouts
  TARGET rpc_core
  FILTER "test_max_absolute_timeout*,test_max_relative_timeout*,test_rpc_send_timeout*,test_rpc_abort_connection*,test_timeout_cancel*")
seastar_add_test (rpc_misc
  TARGET rpc_core
  FILTER "test_rpc_tuple*,test_handler_registration*,test_unregister_handler*,test_loggers*,test_connection_id_format*,test_client_info*,test_retrieve_missing_auxiliary_*,test_rpc_metric_domains*,test_rpc_stream_backpressure_across_shards*")

seastar_add_test (semaphore
  SOURCES
    semaphore_test.cc
    expected_exception.hh)

seastar_add_test (shared_ptr
  KIND BOOST
  SOURCES shared_ptr_test.cc)

seastar_add_test (signal
  SOURCES signal_test.cc)

seastar_add_test (simple_stream
  KIND BOOST
  SOURCES simple_stream_test.cc)

seastar_add_test (slab
  KIND BOOST
  SOURCES slab_test.cc)

seastar_add_app_test (smp
  SOURCES smp_test.cc)

seastar_add_test (app-template
  KIND BOOST
  SOURCES app-template_test.cc)

seastar_add_test (socket
  SOURCES socket_test.cc
  # https://github.com/scylladb/seastar/issues/2302
  RUN_ARGS --reactor-backend linux-aio)

seastar_add_test (epoll
  SOURCES epoll_test.cc
  RUN_ARGS --reactor-backend epoll)

seastar_add_test (reactor
  SOURCES reactor_test.cc)

seastar_add_test (reactor_backend
  SOURCES reactor_backend_test.cc)

seastar_add_test (sstring
  KIND BOOST
  SOURCES sstring_test.cc)

seastar_add_test (stall_detector
  SOURCES stall_detector_test.cc)
set_tests_properties (Seastar.unit.stall_detector
  PROPERTIES
    # Counts stall reports against wall-clock spin times; CPU contention
    # from parallel tests skews the counts.
    RUN_SERIAL TRUE)

seastar_add_test (stream_reader
  SOURCES stream_reader_test.cc)

seastar_add_test (thread
  SOURCES thread_test.cc)

seastar_add_test (scheduling_group
  SOURCES scheduling_group_test.cc)

seastar_add_test (scheduling_group_nesting
  SOURCES scheduling_group_nesting_test.cc)
set_tests_properties (Seastar.unit.scheduling_group_nesting
  PROPERTIES
    # test_fairness measures CPU-share ratios; contention from other tests
    # running in parallel skews it past its deviation tolerance.
    RUN_SERIAL TRUE)

seastar_add_test (timer
  SOURCES timer_test.cc)

seastar_add_test (uname
  KIND BOOST
  SOURCES uname_test.cc)

seastar_add_test (source_location
  KIND BOOST
  SOURCES source_location_test.cc)

seastar_add_test (shared_token_bucket
  SOURCES shared_token_bucket_test.cc)

seastar_add_test (prometheus_text
  SOURCES prometheus_text_test.cc)

seastar_add_test (prometheus_http
  SOURCES
    prometheus_http_test.cc)

function(seastar_add_certgen name)
  cmake_parse_arguments(CERT
    ""
    "SUBJECT;SERVER;NAME;DOMAIN;COMMON;LOCALITY;ORG;WIDTH;STATE;COUNTRY;UNIT;EMAIL;DAYS;ALG"
    "ALG_OPTS"
    ${ARGN}
  )

  if (NOT CERT_SERVER)
    execute_process(COMMAND hostname
      RESULT_VARIABLE CERT_SERVER
    )
  endif()
  if (NOT CERT_DOMAIN)
    execute_process(COMMAND dnsdomainname
      RESULT_VARIABLE CERT_DOMAIN
    )
  endif()
  if (NOT CERT_NAME)
    set(CERT_NAME ${CERT_SERVER})
  endif()
  if (NOT CERT_COUNTRY)
    set(CERT_COUNTRY SE)
  endif()
  if (NOT CERT_STATE)
    set(CERT_STATE Stockholm)
  endif()
  if (NOT CERT_LOCALITY)
    set(CERT_LOCALITY ${CERT_STATE})
  endif()
  if (NOT CERT_ORG)
    set(CERT_ORG ${CERT_DOMAIN})
  endif()
  if (NOT CERT_UNIT)
    set(CERT_UNIT ${CERT_DOMAIN})
  endif()
  if (NOT CERT_COMMON)
    set(CERT_COMMON ${CERT_SERVER}.${CERT_DOMAIN})
  endif()
  if (NOT CERT_EMAIL)
    set(CERT_EMAIL postmaster@${CERT_DOMAIN})
  endif()
  if (NOT CERT_ALT_EMAIL_1)
    set(CERT_ALT_EMAIL_1 alt1@${CERT_DOMAIN})
  endif()
  if (NOT CERT_ALT_EMAIL_2)
    set(CERT_ALT_EMAIL_2 alt2@${CERT_DOMAIN})
  endif()
  if (NOT CERT_ALT_IP_1)
    set(CERT_ALT_IP_1 127.0.0.1)
  endif()
  if (NOT CERT_ALT_DNS)
    set(CERT_ALT_DNS ${CERT_COMMON})
  endif()
  if (NOT CERT_WIDTH)
    set(CERT_WIDTH 4096)
  endif()
  if (NOT CERT_DAYS)
    set(CERT_DAYS 3650)
  endif()
  if ((NOT CERT_ALG) AND (NOT CERT_ALG_OPTS))
    set(CERT_ALG_OPTS -pkeyopt rsa_keygen_bits:${CERT_WIDTH})
  endif()
  if (NOT CERT_ALG)
    set(CERT_ALG RSA)
  endif()

  set(CERT_PRIVKEY ${CERT_NAME}.key)
  set(CERT_REQ ${CERT_NAME}.csr)
  set(CERT_CERT ${CERT_NAME}.crt)
  set(CERT_CERT_DER ${CERT_NAME}.crt.der)

  set(CERT_CAPRIVKEY ca${CERT_NAME}.key)
  set(CERT_CAROOT ca${CERT_NAME}.pem)

  configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cert.cfg.in"
    "${CMAKE_CURRENT_BINARY_DIR}/${CERT_NAME}.cfg"
  )

  find_program(OPENSSL openssl)
  if (NOT OPENSSL)
    message(FATAL_ERROR "openssl is required for performing tests!")
  endif ()

  add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${CERT_PRIVKEY}"
    COMMAND ${OPENSSL} genpkey -quiet -out ${CERT_PRIVKEY} -algorithm ${CERT_ALG} ${CERT_ALG_OPTS}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  )
  add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${CERT_REQ}"
    COMMAND ${OPENSSL} req -new -key ${CERT_PRIVKEY} -out ${CERT_REQ} -config ${CERT_NAME}.cfg
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/${CERT_PRIVKEY}" "${CMAKE_CURRENT_BINARY_DIR}/${CERT_NAME}.cfg"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  )

  add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${CERT_CAPRIVKEY}"
    COMMAND ${OPENSSL} genpkey -quiet -out ${CERT_CAPRIVKEY} -algorithm ${CERT_ALG} ${CERT_ALG_OPTS}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  )
  add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${CERT_CAROOT}"
    COMMAND ${OPENSSL} req -x509 -new -nodes -key ${CERT_CAPRIVKEY} -days ${CERT_DAYS} -config ${CERT_NAME}.cfg -extensions v3_ca -out ${CERT_CAROOT}
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/${CERT_CAPRIVKEY}" "${CMAKE_CURRENT_BINARY_DIR}/${CERT_NAME}.cfg"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  )


  add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${CERT_CERT}"
    COMMAND ${OPENSSL} x509 -req -in ${CERT_REQ} -CA ${CERT_CAROOT} -CAkey ${CERT_CAPRIVKEY} -CAcreateserial -out ${CERT_CERT} -days ${CERT_DAYS} -extensions req_ext -extfile ${CERT_NAME}.cfg
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/${CERT_REQ}"  "${CMAKE_CURRENT_BINARY_DIR}/${CERT_CAROOT}" "${CMAKE_CURRENT_BINARY_DIR}/${CERT_NAME}.cfg"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  )

  add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${CERT_CERT_DER}"
    COMMAND ${OPENSSL} x509 -in ${CERT_CERT} -out ${CERT_CERT_DER} -outform der
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/${CERT_CERT}"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  )

  add_custom_target(${name}
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/${CERT_CERT_DER}"
  )
endfunction()

function(seastar_sign_cert name)
  # create and sign a cert with specified CN and optional CA
  cmake_parse_arguments(CERT
    ""
    "CA;SERIAL_NUM;COMMON_NAME"
    "SANS"
    ${ARGN})
  set(cert ${name}.crt)
  set(privkey ${name}.key)
  set(extension "subjectAltName = IP:127.0.0.1")
  set(subj "/C=GB/ST=London/L=London/O=Redpanda Data/OU=Core/CN=${CERT_COMMON_NAME}")

  add_custom_command(OUTPUT ${privkey}
    COMMAND ${OPENSSL} ecparam
      -name prime256v1 -genkey -noout
      -out ${privkey}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

  if(DEFINED CERT_CA)
    # create a request instead of a cert if CA is specified
    set(req ${name}.csr)
    add_custom_command(OUTPUT ${req}
      COMMAND ${OPENSSL} req
        -new -sha256
        -key ${privkey}
        -out ${req}
        -subj ${subj}
      DEPENDS ${privkey}
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

    # sign the cert with the request
    set(ca_cert ${CERT_CA}.crt)
    set(ca_privkey ${CERT_CA}.key)
    if(CERT_SANS)
      string(JOIN ", " san_str ${CERT_SANS})
      file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/${name}.ext"
        "[req_ext]\nsubjectAltName = ${san_str}\n")
      set(extfile_args -extfile ${name}.ext -extensions req_ext)
      set(extfile_dep "${CMAKE_CURRENT_BINARY_DIR}/${name}.ext")
    else()
      set(extfile_args "")
      set(extfile_dep "")
    endif()
    add_custom_command(OUTPUT ${cert}
      COMMAND ${OPENSSL} x509
        -req -days 1000 -sha256
        -set_serial ${CERT_SERIAL_NUM}
        -in ${req}
        -CA ${ca_cert}
        -CAkey ${ca_privkey}
        -out ${cert}
        ${extfile_args}
      DEPENDS ${req} ${ca_cert} ${ca_privkey} ${extfile_dep}
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  else(DEFINED CERT_CA)
    # create a cert if CA is not specified
    add_custom_command(OUTPUT ${cert}
      COMMAND ${OPENSSL} req
        -new -x509 -sha256 -days 1000
        -key ${privkey}
        -out ${cert}
        -subj ${subj}
        -addext ${extension}
      DEPENDS ${privkey}
      WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  endif(DEFINED CERT_CA)
endfunction(seastar_sign_cert)

function(seastar_gen_mtls_certs)
  find_program(OPENSSL openssl)
  if (NOT OPENSSL)
    message (FATAL_ERROR "openssl is required for performing tests!")
  endif ()

  # create a CA cert
  set(cert_ca "mtls_ca")
  seastar_sign_cert(${cert_ca}
    COMMON_NAME "redpanda.com")
  # server certificates
  seastar_sign_cert("mtls_server"
    CA ${cert_ca}
    SERIAL_NUM 1
    COMMON_NAME "server.redpanda.com")
  # client1 certificates
  seastar_sign_cert("mtls_client1"
    CA ${cert_ca}
    SERIAL_NUM 2
    COMMON_NAME "client1.org")
  # client2 certificates
  seastar_sign_cert("mtls_client2"
    CA ${cert_ca}
    SERIAL_NUM 3
    COMMON_NAME "client2.org")
  # client cert with DNS and URI SANs (used by httpd_test for SAN propagation test)
  seastar_sign_cert("mtls_client_san"
    CA ${cert_ca}
    SERIAL_NUM 4
    COMMON_NAME "san-client.server.com"
    SANS "DNS:san-client.server.com" "URI:spiffe://example.com/client")

  seastar_sign_cert("oversized_ip_san"
    CA ${cert_ca}
    SERIAL_NUM 5
    COMMON_NAME "oversized-ip"
    SANS "DER:302287204141414141414141414141414141414141414141414141414141414141414141")
  seastar_sign_cert("nul_dns_san"
    CA ${cert_ca}
    SERIAL_NUM 6
    COMMON_NAME "nul-dns"
    SANS "DER:3003820100")

  add_custom_target(mtls_certs
    DEPENDS
      "${CMAKE_CURRENT_BINARY_DIR}/mtls_client1.crt"
      "${CMAKE_CURRENT_BINARY_DIR}/mtls_client2.crt"
      "${CMAKE_CURRENT_BINARY_DIR}/mtls_server.crt"
      "${CMAKE_CURRENT_BINARY_DIR}/mtls_client_san.crt"
      "${CMAKE_CURRENT_BINARY_DIR}/oversized_ip_san.crt"
      "${CMAKE_CURRENT_BINARY_DIR}/nul_dns_san.crt"
  )
endfunction()

seastar_add_certgen(testcrt DOMAIN scylladb.org SERVER test)
seastar_add_certgen(othercrt DOMAIN apa.org SERVER other)
seastar_gen_mtls_certs()

set (tls_certificate_files
  tls-ca-bundle.pem
)

prepend_each (
  in_tls_certificate_files
  ${CMAKE_CURRENT_SOURCE_DIR}/
  ${tls_certificate_files})

prepend_each (
  out_tls_certificate_files
  ${CMAKE_CURRENT_BINARY_DIR}/
  ${tls_certificate_files})

add_custom_command (
  DEPENDS ${in_tls_certificate_files}
  OUTPUT ${out_tls_certificate_files}
  COMMAND ${CMAKE_COMMAND} -E copy ${in_tls_certificate_files} ${CMAKE_CURRENT_BINARY_DIR})

add_custom_target(tls_files
  DEPENDS ${out_tls_certificate_files}
)

add_custom_command (
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/https-server.py
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/https-server.py
  COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/https-server.py ${CMAKE_CURRENT_BINARY_DIR})

add_custom_target (https_server
  DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/https-server.py)

seastar_add_test (tls
  DEPENDS tls_files testcrt othercrt mtls_certs https_server
  SOURCES tls_test.cc
  LIBRARIES Boost::filesystem
  WORKING_DIRECTORY ${Seastar_BINARY_DIR})
set_tests_properties (Seastar.unit.tls
  PROPERTIES
    ENVIRONMENT SEASTAR_TLS_TEST_PORT=4711
    RESOURCE_LOCK tls_listen_ports)

# Re-run an existing test against one named crypto provider. The test binary
# is reused via CUSTOM rather than compiled a second time, so the extra run
# costs only its own runtime.
function (seastar_add_crypto_provider_test name provider)
  cmake_parse_arguments (parsed_args "" "" "DEPENDS" ${ARGN})

  seastar_add_test (${name}_${provider}
    KIND CUSTOM
    WORKING_DIRECTORY ${Seastar_BINARY_DIR}
    RUN_ARGS $<TARGET_FILE:test_unit_${name}> -- -c ${Seastar_UNIT_TEST_SMP} --crypto-provider ${provider})
  # DEPENDS cannot be forwarded to seastar_add_test: for a CUSTOM test it
  # attaches them to test_unit_${name}_${provider}, which is not a target.
  add_dependencies (test_unit_${name}_${provider}_run
    test_unit_${name}
    ${parsed_args_DEPENDS})
endfunction ()

# The tests registered above run with the default crypto provider, which is
# the first candidate create_crypto_provider_option() compiles in, so this
# list must stay in the order the #ifdefs there appear.
set (crypto_providers "")
if (Seastar_GNUTLS)
  list (APPEND crypto_providers gnutls)
endif ()
if (Seastar_OPENSSL)
  list (APPEND crypto_providers openssl)
endif ()
list (REMOVE_AT crypto_providers 0)

# Whatever backends are left are exercised by re-running the tests which
# actually speak TLS against each of them. tls_test.cc listens on a single
# fixed port per process (SEASTAR_TLS_TEST_PORT), so each provider run needs
# its own port plus a shared lock to keep them from ever overlapping.
set (tls_test_port 4712)
foreach (provider ${crypto_providers})
  seastar_add_crypto_provider_test (tls ${provider}
    DEPENDS tls_files testcrt othercrt mtls_certs https_server)
  set_tests_properties (Seastar.unit.tls_${provider}
    PROPERTIES
      ENVIRONMENT SEASTAR_TLS_TEST_PORT=${tls_test_port}
      RESOURCE_LOCK tls_listen_ports)
  math (EXPR tls_test_port "${tls_test_port} + 1")
  seastar_add_crypto_provider_test (httpd ${provider}
    DEPENDS testcrt mtls_certs)
endforeach ()

seastar_add_test (tuple_utils
  KIND BOOST
  SOURCES tuple_utils_test.cc)

seastar_add_test (unix_domain
  SOURCES unix_domain_test.cc)

seastar_add_test (unwind
  KIND BOOST
  SOURCES unwind_test.cc)

seastar_add_test (weak_ptr
  KIND BOOST
  SOURCES weak_ptr_test.cc)

seastar_add_test (log_buf
  SOURCES log_buf_test.cc)

seastar_add_test (exception_logging
  KIND BOOST
  SOURCES exception_logging_test.cc)

seastar_add_test (closeable
  SOURCES
    closeable_test.cc
    expected_exception.hh)

seastar_add_test (pipe
  SOURCES pipe_test.cc)

seastar_add_test (spawn
  SOURCES spawn_test.cc)

seastar_add_test (variant_utils
  SOURCES variant_utils_test.cc)

seastar_generate_swagger (
  TARGET rest_api_httpd_swagger
  VAR rest_api_httpd_swagger_files
  IN_FILE ${CMAKE_CURRENT_SOURCE_DIR}/api.json
  OUT_DIR ${CMAKE_CURRENT_BINARY_DIR})

add_executable (rest_api_httpd
  ${rest_api_httpd_swagger_files}
  rest_api_httpd.cc)
target_link_libraries (rest_api_httpd
  PRIVATE seastar_private)
target_include_directories (rest_api_httpd
  PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

add_dependencies (rest_api_httpd rest_api_httpd_swagger)
add_dependencies (unit_tests rest_api_httpd)
add_custom_target (test_unit_json2code_run
  COMMAND ${CMAKE_COMMAND} -E env ${Seastar_TEST_ENVIRONMENT} ${CMAKE_CURRENT_SOURCE_DIR}/json2code_test.py --rest-api-httpd $<TARGET_FILE:rest_api_httpd>
  USES_TERMINAL)
add_dependencies (test_unit_json2code_run rest_api_httpd)
add_test (
  NAME Seastar.unit.json2code
  COMMAND ${CMAKE_COMMAND} --build ${Seastar_BINARY_DIR} --target test_unit_json2code_run)
set_tests_properties (Seastar.unit.json2code
  PROPERTIES
    RESOURCE_LOCK json2code_listen_port
    TIMEOUT ${Seastar_TEST_TIMEOUT})

add_executable (metrics_tester
  metrics_tester.cc)
target_link_libraries (metrics_tester
  PRIVATE
    seastar_private
    yaml-cpp::yaml-cpp)

add_dependencies (unit_tests metrics_tester)
add_custom_target (test_unit_prometheus_run
  COMMAND ${CMAKE_COMMAND} -E env ${Seastar_TEST_ENVIRONMENT}
    ${CMAKE_CURRENT_SOURCE_DIR}/prometheus_test.py
    --exporter $<TARGET_FILE:metrics_tester>
    --config ${CMAKE_CURRENT_SOURCE_DIR}/conf-example.yaml
  USES_TERMINAL)
add_dependencies (test_unit_prometheus_run metrics_tester)
add_test (
  NAME Seastar.unit.prometheus
  COMMAND ${CMAKE_COMMAND} --build ${Seastar_BINARY_DIR} --target test_unit_prometheus_run)
set_tests_properties (Seastar.unit.prometheus
  PROPERTIES
    RESOURCE_LOCK prometheus_listen_port
    TIMEOUT ${Seastar_TEST_TIMEOUT})

seastar_add_test (gate
  SOURCES
    gate_test.cc)

seastar_add_test (test_fixture
  SOURCES
    test_fixture_test.cc)
