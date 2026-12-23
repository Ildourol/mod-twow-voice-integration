# mod-twow-voice-integration CMake hooks (C++14-clean).
#
# Core auto-discovers src/*.cpp|h and conf/*.conf.dist. This file only adds the module-local and
# shared TwowVoice include directories (the core loader passes TORTOISE_CURRENT_MODULE_LINKAGE and
# includes this file in DISCOVERY and POST_TARGETS phases).
#
# No third-party libraries are linked here:
#   * The addon/tap/command code uses only core APIs + C++14 standard library.
#   * Cloud audio uses its own async worker pool and an injectable transport; on Windows the
#     production transport is WinHTTP (`winhttp` inbox library) with strict https:// +
#     WINHTTP_FLAG_SECURE, bounded timeouts/response bytes and Retry-After parsing. Non-Windows
#     builds keep the fail-closed DisabledCloudAudioTransport until an approved transport is added.
#   * Do not edit or raise the core's global CMAKE_CXX_STANDARD (14).

if(TORTOISE_MODULE_CMAKE_PHASE STREQUAL "POST_TARGETS")
  if(TORTOISE_CURRENT_MODULE_LINKAGE STREQUAL "dynamic")
    GetModuleProjectName("${TORTOISE_CURRENT_MODULE}" TWOW_VOICE_INTEGRATION_TARGET)
  else()
    set(TWOW_VOICE_INTEGRATION_TARGET modules)
  endif()

  if(TARGET ${TWOW_VOICE_INTEGRATION_TARGET})
    if(DEFINED TWOW_VOICE_WORKERS_COMMON_DIR AND EXISTS "${TWOW_VOICE_WORKERS_COMMON_DIR}/WorkerIpc.hpp")
      # Caller supplied an explicit -DTWOW_VOICE_WORKERS_COMMON_DIR=<path>; honor it.
    else()
      set(TWOW_VOICE_WORKERS_COMMON_DIR "")
      foreach(_wc_cand
        "${CMAKE_CURRENT_LIST_DIR}/../../client/twow-voice-client/workers/common"
        "${CMAKE_CURRENT_LIST_DIR}/../../../client/twow-voice-client/workers/common"
        "${CMAKE_CURRENT_LIST_DIR}/../../../../client/twow-voice-client/workers/common"
        "${CMAKE_CURRENT_LIST_DIR}/../../../../../client/twow-voice-client/workers/common"
        "${CMAKE_CURRENT_LIST_DIR}/../shared/workers_common"
      )
        if(EXISTS "${_wc_cand}/WorkerIpc.hpp")
          set(TWOW_VOICE_WORKERS_COMMON_DIR "${_wc_cand}")
          break()
        endif()
      endforeach()
      if("${TWOW_VOICE_WORKERS_COMMON_DIR}" STREQUAL "")
        # Out-of-tree snapshot builds place the module under
        # <build-out>/src-snapshot/core/modules/<module>; find the sibling workspace
        # client tree by relative glob without hardcoding any absolute folder name.
        file(GLOB _wc_sibling_candidates
          "${CMAKE_CURRENT_LIST_DIR}/../../../../*/client/twow-voice-client/workers/common"
          "${CMAKE_CURRENT_LIST_DIR}/../../../../../*/client/twow-voice-client/workers/common"
          "${CMAKE_CURRENT_LIST_DIR}/../../../../../../*/client/twow-voice-client/workers/common")
        foreach(_wc_cand ${_wc_sibling_candidates})
          if(EXISTS "${_wc_cand}/WorkerIpc.hpp")
            set(TWOW_VOICE_WORKERS_COMMON_DIR "${_wc_cand}")
            break()
          endif()
        endforeach()
      endif()
    endif()
    if("${TWOW_VOICE_WORKERS_COMMON_DIR}" STREQUAL "")
      message(FATAL_ERROR
        "mod-twow-voice-integration: WorkerIpc.hpp not found. Expected client/twow-voice-client/workers/common/WorkerIpc.hpp relative to the module/workspace, or pass -DTWOW_VOICE_WORKERS_COMMON_DIR=<path>.")
    endif()

    set(TWOW_VOICE_SHARED_INC_DIR "")
    foreach(_si_cand
      "${CMAKE_CURRENT_LIST_DIR}/../shared/include"
      "${CMAKE_CURRENT_LIST_DIR}/../../../modules/shared/include"
      "${CMAKE_CURRENT_LIST_DIR}/../../../../modules/shared/include"
    )
      if(EXISTS "${_si_cand}/TwowVoice/VoiceProtocol.hpp")
        set(TWOW_VOICE_SHARED_INC_DIR "${_si_cand}")
        break()
      endif()
    endforeach()
    if("${TWOW_VOICE_SHARED_INC_DIR}" STREQUAL "")
      file(GLOB _si_sibling_candidates
        "${CMAKE_CURRENT_LIST_DIR}/../../../../*/modules/shared/include"
        "${CMAKE_CURRENT_LIST_DIR}/../../../../../*/modules/shared/include"
        "${CMAKE_CURRENT_LIST_DIR}/../../../../../../*/modules/shared/include")
      foreach(_si_cand ${_si_sibling_candidates})
        if(EXISTS "${_si_cand}/TwowVoice/VoiceProtocol.hpp")
          set(TWOW_VOICE_SHARED_INC_DIR "${_si_cand}")
          break()
        endif()
      endforeach()
    endif()
    if("${TWOW_VOICE_SHARED_INC_DIR}" STREQUAL "")
      message(FATAL_ERROR
        "mod-twow-voice-integration: TwowVoice shared headers not found (expected modules/shared/include/TwowVoice/VoiceProtocol.hpp).")
    endif()

    target_include_directories(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}/src"
      "${TWOW_VOICE_SHARED_INC_DIR}"
      "${TWOW_VOICE_WORKERS_COMMON_DIR}")
    # Minimum standard only; existing targets (e.g. TortoiseBots cxx_std_17) are not lowered.
    target_compile_features(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE cxx_std_14)

    # Static BSD-3-Clause libopus for Option 2 server-offloaded 48 kHz/20 ms Opus encoding/decoding
    # (license-compatible with GPL-2.0 modules; zero GPL-3.0 linkage into mangosd).
    set(TWOW_VOICE_OPUS_DIR "")
    foreach(_opus_cand
      "${CMAKE_CURRENT_LIST_DIR}/../../repositories/dependencies/opus"
      "${CMAKE_CURRENT_LIST_DIR}/../../../repositories/dependencies/opus"
      "${CMAKE_CURRENT_LIST_DIR}/../shared/deps/opus"
    )
      if(EXISTS "${_opus_cand}/CMakeLists.txt")
        set(TWOW_VOICE_OPUS_DIR "${_opus_cand}")
        break()
      endif()
    endforeach()
    if("${TWOW_VOICE_OPUS_DIR}" STREQUAL "")
      file(GLOB _opus_sibling_candidates
        "${CMAKE_CURRENT_LIST_DIR}/../../../../*/repositories/dependencies/opus"
        "${CMAKE_CURRENT_LIST_DIR}/../../../../../*/repositories/dependencies/opus"
        "${CMAKE_CURRENT_LIST_DIR}/../../../../../../*/repositories/dependencies/opus")
      foreach(_opus_cand ${_opus_sibling_candidates})
        if(EXISTS "${_opus_cand}/CMakeLists.txt")
          set(TWOW_VOICE_OPUS_DIR "${_opus_cand}")
          break()
        endif()
      endforeach()
    endif()
    if(NOT "${TWOW_VOICE_OPUS_DIR}" STREQUAL "")
      if(NOT TARGET opus)
        set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
        set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
        set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
        set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
        set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
        set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
        set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
        if(MSVC)
          set(OPUS_STATIC_RUNTIME ON CACHE BOOL "" FORCE)
        endif()
        add_subdirectory("${TWOW_VOICE_OPUS_DIR}" "${CMAKE_BINARY_DIR}/third_party/twow-opus" EXCLUDE_FROM_ALL)
      endif()
      target_link_libraries(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE opus)
      target_compile_definitions(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE TWOW_VOICE_HAS_OPUS=1)
    endif()

    if(WIN32)
      # WinHttpCloudAudioTransport uses <winhttp.h>; ServerAudioPipeline uses BCryptGenRandom; StandaloneOffloadServer uses ws2_32.
      target_link_libraries(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE winhttp bcrypt ws2_32)
    else()
      find_package(Threads REQUIRED)
      find_package(OpenSSL REQUIRED)
      target_link_libraries(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE Threads::Threads OpenSSL::SSL OpenSSL::Crypto)
    endif()
  endif()

  if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/README.md")
    install(FILES "${CMAKE_CURRENT_LIST_DIR}/README.md"
      DESTINATION "modules/mod-twow-voice-integration")
  endif()
endif()
