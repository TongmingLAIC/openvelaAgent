# ##############################################################################
# frameworks/agent/LinkeeOS/proto_adapter/CMakeLists.txt
#
# Copyright (C) 2026 Xiaomi Corporation
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# ##############################################################################

# Two ways to build this component:
#
#   NuttX / Vela   included from the apps tree; driven by Kconfig
#                  (CONFIG_PROTO_ADAPTER*), nuttx_add_library() available.
#   Standalone     plain CMake on Linux, macOS or an RTOS port (FreeRTOS).
#                  Options are listed below. Example:
#
#     cmake -S . -B build -DPROTO_ADAPTER_CJSON_DIR=/path/to/cJSON \
#           -DPROTO_ADAPTER_BUILD_TESTS=ON -DPROTO_ADAPTER_CMOCKA_DIR=/path
#     cmake --build build && ctest --test-dir build --output-on-failure

if(NOT COMMAND nuttx_add_library AND (CMAKE_C_COMPILER_LOADED OR CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR))

  if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.16)
    project(proto_adapter C)
  endif()

  option(PROTO_ADAPTER_CLIENT "Client side (remote MCP servers / A2A agents)" ON)
  option(PROTO_ADAPTER_SERVER "Server side (be called; host injects handler)" ON)
  option(PROTO_ADAPTER_BUILD_TESTS "Build the cmocka test program" OFF)
  option(PROTO_ADAPTER_SANITIZE "Build with ASan and UBSan" OFF)
  option(PROTO_ADAPTER_WERROR "Treat warnings as errors in project targets" OFF)
  set(PROTO_ADAPTER_OS "posix" CACHE STRING
      "OS abstraction backend: posix | freertos")
  set(PROTO_ADAPTER_MAX_ENDPOINTS 8 CACHE STRING "Registered endpoints")
  set(PROTO_ADAPTER_MCP_MAX_SESSIONS 4 CACHE STRING "MCP server sessions")
  set(PROTO_ADAPTER_MCP_MAX_TASKS 4 CACHE STRING "MCP server tasks")
  set(PROTO_ADAPTER_AGENT_OS_DIR "${CMAKE_CURRENT_LIST_DIR}/../../agent_os" CACHE
      PATH "Directory holding agent_os/include and agent_os/src")
  set(PROTO_ADAPTER_CJSON_DIR "" CACHE PATH
      "Directory with cJSON.h and cJSON.c (used when no cJSON target exists)")
  set(PROTO_ADAPTER_CMOCKA_DIR "" CACHE PATH
      "cmocka source tree (include/cmocka.h, src/cmocka.c); empty = find_package")
  set(PROTO_ADAPTER_FREERTOS_INCLUDES "" CACHE STRING
      "Include directories of FreeRTOS kernel and port (freertos backend)")
  set(PROTO_ADAPTER_EXTRA_DEFINITIONS "" CACHE STRING
      "Extra compile definitions, e.g. AGENT_OS_LWIP;AGENT_OS_BSD_SOCKETS")

  find_package(Threads)

  if(NOT PROTO_ADAPTER_CLIENT)
    # The facade in proto_adapter.c calls the client adapters unconditionally.
    message(FATAL_ERROR "PROTO_ADAPTER_CLIENT must stay ON; the server side "
                        "is an addition to the client facade")
  endif()

  set(_os_dir ${PROTO_ADAPTER_AGENT_OS_DIR})
  if(PROTO_ADAPTER_OS STREQUAL "freertos")
    set(_os_backend ${_os_dir}/src/agent_os_freertos.c)
  elseif(PROTO_ADAPTER_OS STREQUAL "posix")
    set(_os_backend ${_os_dir}/src/agent_os_posix.c)
  else()
    message(FATAL_ERROR "PROTO_ADAPTER_OS must be posix or freertos")
  endif()

  # cJSON: an existing target wins, then the source directory.
  if(TARGET cjson)
    set(_cjson_target cjson)
  elseif(TARGET cJSON::cJSON)
    set(_cjson_target cJSON::cJSON)
  elseif(PROTO_ADAPTER_CJSON_DIR AND EXISTS ${PROTO_ADAPTER_CJSON_DIR}/cJSON.c)
    add_library(pa_cjson STATIC ${PROTO_ADAPTER_CJSON_DIR}/cJSON.c)
    target_include_directories(pa_cjson PUBLIC ${PROTO_ADAPTER_CJSON_DIR})
    if(NOT WIN32)
      target_link_libraries(pa_cjson PUBLIC m)
    endif()
    set(_cjson_target pa_cjson)
  else()
    message(FATAL_ERROR "cJSON not found: define a cjson target or set "
                        "PROTO_ADAPTER_CJSON_DIR")
  endif()

  add_library(pa_agent_os STATIC ${_os_dir}/src/agent_os_common.c ${_os_backend})
  target_include_directories(pa_agent_os PUBLIC ${_os_dir}/include)
  if(PROTO_ADAPTER_OS STREQUAL "freertos")
    target_compile_definitions(pa_agent_os PUBLIC AGENT_OS_FREERTOS)
    target_include_directories(pa_agent_os PUBLIC
                               ${PROTO_ADAPTER_FREERTOS_INCLUDES})
  elseif(Threads_FOUND)
    target_link_libraries(pa_agent_os PUBLIC Threads::Threads)
  endif()
  if(PROTO_ADAPTER_EXTRA_DEFINITIONS)
    target_compile_definitions(pa_agent_os PUBLIC
                               ${PROTO_ADAPTER_EXTRA_DEFINITIONS})
  endif()

  set(_srcs src/proto_adapter.c)
  if(PROTO_ADAPTER_CLIENT)
    list(APPEND _srcs src/mcp_adapter.c src/a2a_adapter.c)
  endif()
  if(PROTO_ADAPTER_SERVER)
    list(APPEND _srcs src/proto_server.c src/mcp_server_adapter.c
         src/mcp_session.c src/mcp_task.c src/a2a_server_adapter.c)
  endif()

  add_library(proto_adapter STATIC ${_srcs})
  target_include_directories(proto_adapter
                             PUBLIC ${CMAKE_CURRENT_LIST_DIR}/include
                             PRIVATE ${CMAKE_CURRENT_LIST_DIR}/src)
  target_link_libraries(proto_adapter PUBLIC pa_agent_os ${_cjson_target})
  target_compile_definitions(proto_adapter PUBLIC
      CONFIG_PROTO_ADAPTER=1
      CONFIG_PROTO_ADAPTER_MAX_ENDPOINTS=${PROTO_ADAPTER_MAX_ENDPOINTS}
      CONFIG_PROTO_ADAPTER_MCP_MAX_SESSIONS=${PROTO_ADAPTER_MCP_MAX_SESSIONS}
      CONFIG_PROTO_ADAPTER_MCP_MAX_TASKS=${PROTO_ADAPTER_MCP_MAX_TASKS})
  if(PROTO_ADAPTER_CLIENT)
    target_compile_definitions(proto_adapter PUBLIC CONFIG_PROTO_ADAPTER_CLIENT=1)
  endif()
  if(PROTO_ADAPTER_SERVER)
    target_compile_definitions(proto_adapter PUBLIC CONFIG_PROTO_ADAPTER_SERVER=1)
  endif()
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(proto_adapter PRIVATE -Wall -Wextra -Wshadow
                           -Wno-unused-parameter)
  endif()
  if(PROTO_ADAPTER_WERROR)
    # Project targets only; keeps third-party trees (cJSON, cmocka) outside
    # the gate so an upstream bump cannot break our CI.
    foreach(_t proto_adapter pa_agent_os)
      target_compile_options(${_t} PRIVATE -Werror)
    endforeach()
  endif()

  if(PROTO_ADAPTER_SANITIZE)
    foreach(_t proto_adapter pa_agent_os)
      target_compile_options(${_t} PUBLIC -fsanitize=address,undefined
                             -fno-omit-frame-pointer -g)
      target_link_options(${_t} PUBLIC -fsanitize=address,undefined)
    endforeach()
  endif()

  if(PROTO_ADAPTER_BUILD_TESTS)
    enable_testing()
    if(PROTO_ADAPTER_CMOCKA_DIR)
      add_library(pa_cmocka STATIC ${PROTO_ADAPTER_CMOCKA_DIR}/src/cmocka.c)
      target_include_directories(pa_cmocka PUBLIC
                                 ${PROTO_ADAPTER_CMOCKA_DIR}/include)
      # The bundled cmocka predates a generated config.h; give it the few
      # feature macros a POSIX host provides.
      target_compile_definitions(pa_cmocka PRIVATE
          _GNU_SOURCE HAVE_SIGNAL_H HAVE_INTTYPES_H HAVE_STDINT_H HAVE_STRINGS_H
          HAVE_UNISTD_H HAVE_SETJMP_H HAVE_STDARG_H HAVE_MALLOC_H
          HAVE_SIGLONGJMP HAVE_CLOCK_GETTIME HAVE_STRUCT_TIMESPEC
          HAVE_GCC_THREAD_LOCAL_STORAGE)
      set(_cmocka_target pa_cmocka)
    else()
      find_package(cmocka REQUIRED)
      set(_cmocka_target cmocka::cmocka)
    endif()
    add_executable(test_proto_adapter tests/test_proto_adapter.c)
    target_include_directories(test_proto_adapter PRIVATE src)
    target_link_libraries(test_proto_adapter PRIVATE proto_adapter
                          ${_cmocka_target})
    if(PROTO_ADAPTER_WERROR)
      target_compile_options(test_proto_adapter PRIVATE -Werror)
    endif()
    add_test(NAME proto_adapter COMMAND test_proto_adapter)
  endif()

  return()
endif()

# ── NuttX / Vela (Kconfig driven) ──────────────────────────────────────────

if(CONFIG_PROTO_ADAPTER)

  set(CSRCS src/proto_adapter.c)

  if(CONFIG_PROTO_ADAPTER_CLIENT)
    list(APPEND CSRCS src/mcp_adapter.c src/a2a_adapter.c)
  endif()

  if(CONFIG_PROTO_ADAPTER_SERVER)
    list(APPEND CSRCS src/proto_server.c src/mcp_server_adapter.c
         src/mcp_session.c src/mcp_task.c src/a2a_server_adapter.c)
  endif()

  nuttx_add_library(proto_adapter STATIC ${CSRCS})
  add_dependencies(proto_adapter agent_os)

  target_include_directories(
    proto_adapter
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${NUTTX_APPS_DIR}/netutils/cjson/cJSON
      ${CMAKE_CURRENT_LIST_DIR}/../../agent_os/include)

  if(CONFIG_PROTO_ADAPTER_TEST)
    nuttx_add_application(
      NAME
      cmocka_proto_adapter
      STACKSIZE
      16384
      MODULE
      ${CONFIG_PROTO_ADAPTER_TEST}
      INCLUDE_DIRECTORIES
      ${CMAKE_CURRENT_SOURCE_DIR}/include
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${NUTTX_APPS_DIR}/netutils/cjson/cJSON
      ${CMAKE_CURRENT_LIST_DIR}/../../agent_os/include
      DEPENDS
      cmocka
      agent_os
      proto_adapter
      SRCS
      tests/test_proto_adapter.c)
  endif()

endif()
