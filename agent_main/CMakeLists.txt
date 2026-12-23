# ##############################################################################
# frameworks/agent/agent_main/CMakeLists.txt
#
# Copyright (C) 2026 Xiaomi Corporation
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not
# use this file except in compliance with the License. You may obtain a copy of
# the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
# WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the
# License for the specific language governing permissions and limitations under
# the License.
#
# ##############################################################################

if(NOT COMMAND nuttx_add_library AND (CMAKE_C_COMPILER_LOADED OR CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR))
  cmake_minimum_required(VERSION 3.16)
  project(agent_main C)
  include(${CMAKE_CURRENT_LIST_DIR}/cmake/standalone.cmake)
  return()
endif()

if(CONFIG_AGENT_MAIN)

  set(FRAMEWORKS_DIR ${CMAKE_SOURCE_DIR}/../frameworks)

  set(AGENT_SRCS
      src/agent_entry.c
      src/agent_main.c
      src/core/message_bus.c
      src/core/message_bus_tap.c
      src/core/agent_loop.c
      src/core/agent_route.c
      src/core/agent_trace.c
      src/core/context_builder.c
      src/core/memory_store.c
      src/core/memory_extract.c
      src/core/session_mgr.c
      src/core/arena_alloc.c
      src/core/agent_plugins.c
      src/plugins/vela_device/vela_device.c
      src/core/appfunction_service.c
      src/llm/llm_compat.c
      src/llm/llm_cache.c
      src/infra/agent_transport.c
      src/infra/a2a_handler.c
      src/infra/http_proxy.c
      src/infra/vela_tls.c
      src/infra/config_store.c
      src/infra/network_manager.c
      src/infra/power_monitor.c
      src/infra/url_parse.c
      src/infra/api_handler.c
      src/infra/agent_logbuf.c
      src/infra/cron_service.c
      src/infra/heartbeat.c
      src/channels/local/nsh_commands.c
      src/tools/tool_registry.c
      src/tools/tool_files.c
      src/tools/tool_get_time.c
      src/tools/tool_web_search.c
      src/tools/tool_cron.c
      src/tools/tool_fetch_url.c
      src/tools/tool_shell.c
      src/tools/tool_system.c
      src/tools/tool_health.c
      src/tools/tool_control.c
      src/tools/tool_media.c
      src/tools/tool_proxyquickapp.c
      src/tools/tool_vision.c
      src/tools/skill_loader.c
      src/tools/tool_guard.c
      src/tools/tool_generate_card.c
      src/tools/tool_amap.c
      src/tools/appfunction_index.c
      src/voice/volc_tts.c
      src/voice/volc_tts_ws.c
      src/voice/volc_asr.c
      src/voice/voice_tts.c
      src/voice/voice_asr.c
      src/voice/audio_device.c
      src/plugins/vela_device/vela_media.c
      src/plugins/vela_device/vela_audio_capture.c
      src/plugins/vela_device/vela_audio_playback.c
      src/voice/voice_channel.c
      src/stubs.c
      src/ui/qrcode_display.c)

  if(CONFIG_AGENT_MAIN_TIDE_DEMO)
    list(APPEND AGENT_PLUGINS tide)
    list(APPEND AGENT_SRCS src/core/tide_fast_path.c src/tools/tool_download.c
         src/core/skill_hub.c)
  endif()

  if(CONFIG_AGENT_MAIN_WATCH_HAL)
    list(APPEND AGENT_SRCS src/watch_hal/watch_hal.c
         src/watch_hal/watch_hal_p1.c)
    list(APPEND AGENT_PLUGINS watch_hal)
  endif()
  if(CONFIG_AGENT_MAIN_WATCH_HAL_P0)
    list(APPEND AGENT_SRCS src/watch_hal/watch_hal_p0.c)
  endif()
  if(CONFIG_AGENT_MAIN_WATCH_HAL_P2)
    list(APPEND AGENT_SRCS src/watch_hal/watch_hal_p2.c)
  endif()

  if(CONFIG_AGENT_MAIN_DEBUG_COMMANDS)
    list(APPEND AGENT_SRCS src/channels/debug/cmd_llm.c
         src/channels/debug/cmd_voice.c src/channels/debug/cmd_channel.c)
  endif()

  if(CONFIG_AGENT_MAIN_WS)
    list(APPEND AGENT_PLUGINS ws)
    list(APPEND AGENT_SRCS src/channels/network/ws_server.c)
  endif()

  if(CONFIG_AGENT_MAIN_WEIXIN)
    list(APPEND AGENT_PLUGINS weixin)
    list(APPEND AGENT_SRCS src/channels/network/weixin_channel.c)
  endif()

  if(CONFIG_AGENT_MAIN_CAMERA)
    list(APPEND AGENT_SRCS src/tools/tool_camera.c
         src/plugins/vela_device/vela_camera.c)
  endif()

  if(CONFIG_AGENT_MAIN_MCP)
    list(
      APPEND
      AGENT_SRCS
      src/tools/mcp_bridge.c
      src/tools/mcp_server.c
      src/tools/mcp_tool_registry.c
      src/tools/mcp_builtin_tools.c
      src/tools/mcp_client.c)
  endif()

  set(AGENT_INCDIRS
      include
      src
      ${NUTTX_APPS_DIR}/netutils/cjson/cJSON
      ${NUTTX_APPS_DIR}/crypto/mbedtls/mbedtls/include
      ${NUTTX_APPS_DIR}/crypto/libsodium/libsodium/src/libsodium/include
      ${FRAMEWORKS_DIR}/system/topics/include
      ${FRAMEWORKS_DIR}/system/vibrator
      ${FRAMEWORKS_DIR}/multimedia/media/include
      ${CMAKE_CURRENT_LIST_DIR}/../LinkeeOS/llm_route/include
      ${CMAKE_CURRENT_LIST_DIR}/../LinkeeOS/proto_adapter/include)

  # Optional product-specific plugins kept outside this repository.
  include(${CMAKE_CURRENT_LIST_DIR}/internal/internal.cmake OPTIONAL)

  # Order in this list does not matter; each plugin declares its own.
  list(APPEND AGENT_PLUGINS voice quickapp appfunction)
  list(PREPEND AGENT_PLUGINS vela_device cli)
  include(${CMAKE_CURRENT_LIST_DIR}/cmake/agent_plugins.cmake)
  agent_generate_plugins(${CMAKE_CURRENT_BINARY_DIR}/agent_plugins_gen.c
                         ${AGENT_PLUGINS})
  list(APPEND AGENT_SRCS ${CMAKE_CURRENT_BINARY_DIR}/agent_plugins_gen.c)

  nuttx_add_application(
    NAME
    ${CONFIG_AGENT_MAIN_PROGNAME}
    SRCS
    ${AGENT_SRCS}
    INCLUDE_DIRECTORIES
    ${AGENT_INCDIRS}
    DEPENDS
    llm_route
    proto_adapter
    STACKSIZE
    ${CONFIG_AGENT_MAIN_STACKSIZE}
    PRIORITY
    ${CONFIG_AGENT_MAIN_PRIORITY}
    MODULE
    ${CONFIG_AGENT_MAIN})

endif()
