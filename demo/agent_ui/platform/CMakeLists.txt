# Quick app platform features for demo/agent_ui that openvela does not ship:
#
#   system.watch_agent              ask() -> agent_main over its WebSocket
#   system.internal.messagecenter   topic bus + Lyra handshake stand-in
#   system.brightness               service-free build of the upstream jidl
#   system.record                   streaming microphone capture (NuttX audio device)
#
# They only make sense with the quick app runtime. CONFIG_FEATURE_SYSTEM_BRIGHTNESS
# must stay off: the upstream brightness_impl.cpp registers the same feature
# and needs SYSTEM_BRIGHTNESS_SERVICE to not crash.
if(CONFIG_QUICKAPP)
  nuttx_add_library(agent_quickapp_features STATIC)

  set(PLATFORM_DIR ${CMAKE_CURRENT_LIST_DIR})
  set(FEATURE_DIR ${NUTTX_APPS_DIR}/frameworks/runtimes/feature)

  set(AGENT_MAIN_DIR ${CMAKE_CURRENT_LIST_DIR}/../../../agent_main)

  target_include_directories(
    agent_quickapp_features
    PRIVATE ${AGENT_MAIN_DIR}/include
            ${FEATURE_DIR}/include
            ${FEATURE_DIR}/src
            ${FEATURE_DIR}/src/backend/qjs
            ${NUTTX_APPS_DIR}/frameworks/runtimes/quickapp/inspector/include
            ${NUTTX_APPS_DIR}/system/libuv/libuv/include
            ${NUTTX_APPS_DIR}/netutils/cjson/cJSON
            ${NUTTX_APPS_DIR}/crypto/mbedtls/mbedtls/include)

  nuttx_add_jidl(
    TARGET
    agent_quickapp_features
    FEATURE_SRCS
    ${PLATFORM_DIR}/brightness_shim.cpp
    JIDLS
    ${FEATURE_DIR}/modules/jidl/brightness.jidl
    FEATURE_NAMES
    system_brightness)

  nuttx_add_jidl(
    TARGET
    agent_quickapp_features
    FEATURE_SRCS
    ${PLATFORM_DIR}/messagecenter_impl.cpp
    JIDLS
    ${PLATFORM_DIR}/jidl/messagecenter.jidl
    FEATURE_NAMES
    system_internal_messagecenter)

  nuttx_add_jidl(
    TARGET
    agent_quickapp_features
    FEATURE_SRCS
    ${PLATFORM_DIR}/record_impl.cpp
    JIDLS
    ${PLATFORM_DIR}/jidl/record.jidl
    FEATURE_NAMES
    system_record)

  nuttx_add_jidl(
    TARGET
    agent_quickapp_features
    FEATURE_SRCS
    ${PLATFORM_DIR}/watch_agent_impl.cpp
    JIDLS
    ${PLATFORM_DIR}/jidl/watch_agent.jidl
    FEATURE_NAMES
    system_watch_agent)
endif()
