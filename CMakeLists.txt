# ##############################################################################
# frameworks/agent/CMakeLists.txt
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

nuttx_add_subdirectory()

nuttx_generate_kconfig(MENUDESC "Agent")

# system.app and system.router only exist inside the prebuilt
# libquickappfeatures.a (vendor/openvela/boards/vela/libs). The Make build of
# frameworks/runtimes/feature puts them into FEATURELIST, its CMake build has
# no equivalent, so the registry never names them, the linker drops
# system_app.cpp.o / router.cpp.o and the app fails with "can not find
# feature: system.router". Emit the same two registry lines nuttx_add_jidl()
# writes for jidl features (apps/cmake/nuttx_add_jidl.cmake).
if(CONFIG_QUICKAPP AND (CONFIG_FEATURE_SYSTEM_APP OR CONFIG_FEATURE_SYSTEM_ROUTER))
  set(AGENT_PREBUILT_FEATURES)
  if(CONFIG_FEATURE_SYSTEM_APP)
    list(APPEND AGENT_PREBUILT_FEATURES system_app)
  endif()
  if(CONFIG_FEATURE_SYSTEM_ROUTER)
    list(APPEND AGENT_PREBUILT_FEATURES system_router)
  endif()
  foreach(feature ${AGENT_PREBUILT_FEATURES})
    set(stamp ${CMAKE_BINARY_DIR}/jidl_generated/prebuilt_feature_${feature}.stamp)
    add_custom_command(
      OUTPUT ${stamp}
      COMMAND
        echo "bool jse_${feature}_initFeature(FeatureRegistryHandle handle); "
        >> ${CMAKE_BINARY_DIR}/jidl_generated/features_registry_list.h
      COMMAND echo "jse_${feature}_initFeature,"
              >> ${CMAKE_BINARY_DIR}/jidl_generated/features_registry_table.h
      COMMAND touch ${stamp}
      COMMENT "register prebuilt quick app feature: ${feature}"
      VERBATIM)
    add_custom_target(agent_prebuilt_feature_${feature} DEPENDS ${stamp})
    add_dependencies(apps_context agent_prebuilt_feature_${feature})
  endforeach()
endif()
