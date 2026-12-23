# ##############################################################################
# frameworks/agent/LinkeeOS/llm_route/CMakeLists.txt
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
#                  (CONFIG_LLM_ROUTE*), nuttx_add_library() available.
#   Standalone     plain CMake on Linux, macOS or an RTOS port (FreeRTOS).
#
#     cmake -S . -B build -DLLM_ROUTE_CJSON_DIR=/path/to/cJSON \
#           -DLLM_ROUTE_BUILD_TESTS=ON -DLLM_ROUTE_CMOCKA_DIR=/path
#     cmake --build build && ctest --test-dir build --output-on-failure
#
#   Kconfig values become cache variables of the same name without the
#   CONFIG_ prefix (LLM_ROUTE_MAX_INFLIGHT, LLM_ROUTE_WORKER_POOL, ...).

if(NOT COMMAND nuttx_add_library AND (CMAKE_C_COMPILER_LOADED OR CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR))

  if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.16)
    project(llm_route C)
  endif()

  option(LLM_ROUTE_BUILD_TESTS "Build the cmocka test program" OFF)
  option(LLM_ROUTE_SANITIZE "Build with ASan and UBSan" OFF)
  option(LLM_ROUTE_WORKER_POOL "Resident worker per inflight slot" OFF)
  option(LLM_ROUTE_WERROR "Treat warnings as errors in project targets" OFF)
  set(LLM_ROUTE_OS "posix" CACHE STRING
      "OS abstraction backend: posix | freertos")
  set(LLM_ROUTE_MAX_BACKENDS 4 CACHE STRING "Backend slots")
  set(LLM_ROUTE_MAX_INFLIGHT 2 CACHE STRING "Concurrent inferences")
  set(LLM_ROUTE_WORKER_STACKSIZE 8192 CACHE STRING "Worker stack (bytes)")
  set(LLM_ROUTE_MAX_TOOL_CALLS 4 CACHE STRING "Tool calls per response")
  set(LLM_ROUTE_MAX_RESP_SIZE 131072 CACHE STRING "Response body cap")
  set(LLM_ROUTE_MAX_SESSIONS 4 CACHE STRING "Per-turn routing sessions")
  set(LLM_ROUTE_AGENT_OS_DIR "${CMAKE_CURRENT_LIST_DIR}/../../agent_os" CACHE
      PATH "Directory holding agent_os/include and agent_os/src")
  set(LLM_ROUTE_CJSON_DIR "" CACHE PATH
      "Directory with cJSON.h and cJSON.c (used when no cJSON target exists)")
  set(LLM_ROUTE_CMOCKA_DIR "" CACHE PATH
      "cmocka source tree (include/cmocka.h, src/cmocka.c); empty = find_package")
  set(LLM_ROUTE_FREERTOS_INCLUDES "" CACHE STRING
      "Include directories of FreeRTOS kernel and port (freertos backend)")

  find_package(Threads)

  # Reuse the OS layer and cJSON when a sibling component already built
  # them, so an application linking both gets one copy of each.
  if(TARGET agent_os)
    set(_os_target agent_os)
  elseif(TARGET pa_agent_os)
    set(_os_target pa_agent_os)
  else()
    set(_os_dir ${LLM_ROUTE_AGENT_OS_DIR})
    if(LLM_ROUTE_OS STREQUAL "freertos")
      set(_os_backend ${_os_dir}/src/agent_os_freertos.c)
    elseif(LLM_ROUTE_OS STREQUAL "posix")
      set(_os_backend ${_os_dir}/src/agent_os_posix.c)
    else()
      message(FATAL_ERROR "LLM_ROUTE_OS must be posix or freertos")
    endif()
    add_library(agent_os STATIC ${_os_dir}/src/agent_os_common.c
                                ${_os_backend})
    target_include_directories(agent_os PUBLIC ${_os_dir}/include)
    if(LLM_ROUTE_OS STREQUAL "freertos")
      target_compile_definitions(agent_os PUBLIC AGENT_OS_FREERTOS)
      target_include_directories(agent_os PUBLIC ${LLM_ROUTE_FREERTOS_INCLUDES})
    elseif(Threads_FOUND)
      target_link_libraries(agent_os PUBLIC Threads::Threads)
    endif()
    set(_os_target agent_os)
  endif()

  if(TARGET cjson)
    set(_cjson_target cjson)
  elseif(TARGET cJSON::cJSON)
    set(_cjson_target cJSON::cJSON)
  elseif(TARGET pa_cjson)
    set(_cjson_target pa_cjson)
  elseif(LLM_ROUTE_CJSON_DIR AND EXISTS ${LLM_ROUTE_CJSON_DIR}/cJSON.c)
    add_library(cjson STATIC ${LLM_ROUTE_CJSON_DIR}/cJSON.c)
    target_include_directories(cjson PUBLIC ${LLM_ROUTE_CJSON_DIR})
    if(NOT WIN32)
      target_link_libraries(cjson PUBLIC m)
    endif()
    set(_cjson_target cjson)
  else()
    message(FATAL_ERROR "cJSON not found: define a cjson target or set "
                        "LLM_ROUTE_CJSON_DIR")
  endif()

  add_library(llm_route STATIC src/llm_route.c src/llm_router_core.c
                               src/llm_parse.c src/llm_route_policy.c)
  target_include_directories(llm_route
                             PUBLIC ${CMAKE_CURRENT_LIST_DIR}/include
                             PRIVATE ${CMAKE_CURRENT_LIST_DIR}/src)
  target_link_libraries(llm_route PUBLIC ${_os_target} ${_cjson_target})
  target_compile_definitions(llm_route PUBLIC
      CONFIG_LLM_ROUTE=1
      CONFIG_LLM_ROUTE_MAX_BACKENDS=${LLM_ROUTE_MAX_BACKENDS}
      CONFIG_LLM_ROUTE_MAX_INFLIGHT=${LLM_ROUTE_MAX_INFLIGHT}
      CONFIG_LLM_ROUTE_WORKER_STACKSIZE=${LLM_ROUTE_WORKER_STACKSIZE}
      CONFIG_LLM_ROUTE_MAX_TOOL_CALLS=${LLM_ROUTE_MAX_TOOL_CALLS}
      CONFIG_LLM_ROUTE_MAX_RESP_SIZE=${LLM_ROUTE_MAX_RESP_SIZE}
      CONFIG_LLM_ROUTE_MAX_SESSIONS=${LLM_ROUTE_MAX_SESSIONS})
  if(LLM_ROUTE_WORKER_POOL)
    target_compile_definitions(llm_route PUBLIC CONFIG_LLM_ROUTE_WORKER_POOL=1)
  endif()
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(llm_route PRIVATE -Wall -Wextra -Wshadow
                           -Wno-unused-parameter -Wno-sign-compare)
  endif()
  if(LLM_ROUTE_WERROR)
    # Project targets only; keeps third-party trees (cJSON, cmocka) outside
    # the gate so an upstream bump cannot break our CI.
    foreach(_t llm_route ${_os_target})
      target_compile_options(${_t} PRIVATE -Werror)
    endforeach()
  endif()

  if(LLM_ROUTE_SANITIZE)
    foreach(_t llm_route ${_os_target})
      target_compile_options(${_t} PUBLIC -fsanitize=address,undefined
                             -fno-omit-frame-pointer -g)
      target_link_options(${_t} PUBLIC -fsanitize=address,undefined)
    endforeach()
  endif()

  if(LLM_ROUTE_BUILD_TESTS)
    enable_testing()
    if(TARGET pa_cmocka)
      set(_cmocka_target pa_cmocka)
    elseif(LLM_ROUTE_CMOCKA_DIR)
      add_library(lr_cmocka STATIC ${LLM_ROUTE_CMOCKA_DIR}/src/cmocka.c)
      target_include_directories(lr_cmocka PUBLIC
                                 ${LLM_ROUTE_CMOCKA_DIR}/include)
      # The bundled cmocka predates a generated config.h.
      target_compile_definitions(lr_cmocka PRIVATE
          _GNU_SOURCE HAVE_SIGNAL_H HAVE_INTTYPES_H HAVE_STDINT_H HAVE_STRINGS_H
          HAVE_UNISTD_H HAVE_SETJMP_H HAVE_STDARG_H HAVE_MALLOC_H
          HAVE_SIGLONGJMP HAVE_CLOCK_GETTIME HAVE_STRUCT_TIMESPEC
          HAVE_GCC_THREAD_LOCAL_STORAGE)
      set(_cmocka_target lr_cmocka)
    else()
      find_package(cmocka REQUIRED)
      set(_cmocka_target cmocka::cmocka)
    endif()
    add_executable(test_llm_route tests/test_llm_route.c)
    target_include_directories(test_llm_route PRIVATE src)
    target_link_libraries(test_llm_route PRIVATE llm_route ${_cmocka_target})
    if(LLM_ROUTE_WERROR)
      target_compile_options(test_llm_route PRIVATE -Werror)
    endif()
    add_test(NAME llm_route COMMAND test_llm_route)
  endif()

  return()
endif()

# ── NuttX / Vela (Kconfig driven) ──────────────────────────────────────────

if(CONFIG_LLM_ROUTE)

  set(CSRCS src/llm_route.c src/llm_router_core.c src/llm_parse.c
            src/llm_route_policy.c)

  nuttx_add_library(llm_route STATIC ${CSRCS})
  add_dependencies(llm_route agent_os)

  target_include_directories(
    llm_route
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${NUTTX_APPS_DIR}/netutils/cjson/cJSON
      ${CMAKE_CURRENT_LIST_DIR}/../../agent_os/include)

  if(CONFIG_LLM_ROUTE_TEST)
    nuttx_add_application(
      NAME
      cmocka_llm_route
      STACKSIZE
      16384
      MODULE
      ${CONFIG_LLM_ROUTE_TEST}
      INCLUDE_DIRECTORIES
      ${CMAKE_CURRENT_SOURCE_DIR}/include
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${NUTTX_APPS_DIR}/netutils/cjson/cJSON
      ${CMAKE_CURRENT_LIST_DIR}/../../agent_os/include
      DEPENDS
      cmocka
      agent_os
      llm_route
      SRCS
      tests/test_llm_route.c)
  endif()

endif()
