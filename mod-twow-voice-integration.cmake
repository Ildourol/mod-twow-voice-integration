# mod-twow-voice-integration CMake hooks (C++14-clean).
#
# Core auto-discovers src/*.cpp|h and conf/*.conf.dist (deps/include/ lives outside src/ so
# CollectModuleSourceFiles() never globs vendored headers). The core loader passes
# TORTOISE_CURRENT_MODULE_LINKAGE and includes this file in DISCOVERY and POST_TARGETS phases.
#
# Dependencies & linkage:
#   * Shared TwowVoice protocol headers and WorkerIpc.hpp resolve workspace/shared copies first
#     (so multi-module installs share one copy), with vendored fallbacks under deps/include/.
#   * Static BSD-3-Clause libopus (pinned commit 02ba31e11009478dfde4a0604f2e56a8cefd7548) powers
#     server-offloaded 48 kHz/20 ms Opus framing (license-compatible with GPL-2.0 modules; zero
#     GPL-3.0 linkage into mangosd). Missing Opus fails closed unless -DTWOW_VOICE_ALLOW_NO_OPUS=ON.
#   * Windows links inbox winhttp, bcrypt, and ws2_32.
#   * Linux/non-Windows links Threads::Threads and OpenSSL (compatible with both standard imported
#     OpenSSL::SSL/OpenSSL::Crypto targets and Ildourol/core's FindOpenSSL.cmake variables).
#   * Do not edit or raise the core's global CMAKE_CXX_STANDARD (14).

if(TORTOISE_MODULE_CMAKE_PHASE STREQUAL "POST_TARGETS")
  if(TORTOISE_CURRENT_MODULE_LINKAGE STREQUAL "dynamic")
    GetModuleProjectName("${TORTOISE_CURRENT_MODULE}" TWOW_VOICE_INTEGRATION_TARGET)
  else()
    set(TWOW_VOICE_INTEGRATION_TARGET modules)
  endif()

  if(TARGET ${TWOW_VOICE_INTEGRATION_TARGET})
    option(TWOW_VOICE_ALLOW_NO_OPUS
      "Allow building mod-twow-voice-integration without libopus (disables server-side Opus TTS/STT offload)."
      OFF)

    # --- WorkerIpc.hpp resolution (override -> workspace/shared -> sibling globs -> vendored fallback) ---
    if(DEFINED TWOW_VOICE_WORKERS_COMMON_DIR
       AND NOT "${TWOW_VOICE_WORKERS_COMMON_DIR}" STREQUAL ""
       AND EXISTS "${TWOW_VOICE_WORKERS_COMMON_DIR}/WorkerIpc.hpp")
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
      if("${TWOW_VOICE_WORKERS_COMMON_DIR}" STREQUAL ""
         AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/deps/include/workers_common/WorkerIpc.hpp")
        set(TWOW_VOICE_WORKERS_COMMON_DIR "${CMAKE_CURRENT_LIST_DIR}/deps/include/workers_common")
      endif()
    endif()
    if("${TWOW_VOICE_WORKERS_COMMON_DIR}" STREQUAL "")
      message(FATAL_ERROR
        "mod-twow-voice-integration: WorkerIpc.hpp not found. Expected workspace client/twow-voice-client/workers/common/WorkerIpc.hpp, vendored deps/include/workers_common/WorkerIpc.hpp, or pass -DTWOW_VOICE_WORKERS_COMMON_DIR=<path>.")
    endif()

    # --- TwowVoice/*.hpp resolution (override -> workspace/shared -> sibling globs -> vendored fallback) ---
    if(DEFINED TWOW_VOICE_SHARED_INC_DIR
       AND NOT "${TWOW_VOICE_SHARED_INC_DIR}" STREQUAL ""
       AND EXISTS "${TWOW_VOICE_SHARED_INC_DIR}/TwowVoice/VoiceProtocol.hpp")
      # Caller supplied an explicit -DTWOW_VOICE_SHARED_INC_DIR=<path>; honor it.
    else()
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
      if("${TWOW_VOICE_SHARED_INC_DIR}" STREQUAL ""
         AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/deps/include/TwowVoice/VoiceProtocol.hpp")
        set(TWOW_VOICE_SHARED_INC_DIR "${CMAKE_CURRENT_LIST_DIR}/deps/include")
      endif()
    endif()
    if("${TWOW_VOICE_SHARED_INC_DIR}" STREQUAL "")
      message(FATAL_ERROR
        "mod-twow-voice-integration: TwowVoice shared headers not found. Expected modules/shared/include/TwowVoice/VoiceProtocol.hpp, vendored deps/include/TwowVoice/VoiceProtocol.hpp, or pass -DTWOW_VOICE_SHARED_INC_DIR=<path>.")
    endif()

    target_include_directories(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}/src"
      "${TWOW_VOICE_SHARED_INC_DIR}"
      "${TWOW_VOICE_WORKERS_COMMON_DIR}")
    # Minimum standard only; existing targets (e.g. TortoiseBots cxx_std_17) are not lowered.
    target_compile_features(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE cxx_std_14)

    # --- libopus (BSD-3-Clause, pinned commit 02ba31e11009478dfde4a0604f2e56a8cefd7548) ---
    # Search order: explicit -DTWOW_VOICE_OPUS_DIR -> workspace-relative paths -> sibling globs
    # -> deps/opus -> existing opus target -> pkg-config (opus).
    if(DEFINED TWOW_VOICE_OPUS_DIR
       AND NOT "${TWOW_VOICE_OPUS_DIR}" STREQUAL ""
       AND EXISTS "${TWOW_VOICE_OPUS_DIR}/CMakeLists.txt")
      # Caller supplied an explicit -DTWOW_VOICE_OPUS_DIR=<path>; honor it.
    else()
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
      if("${TWOW_VOICE_OPUS_DIR}" STREQUAL ""
         AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/deps/opus/CMakeLists.txt")
        set(TWOW_VOICE_OPUS_DIR "${CMAKE_CURRENT_LIST_DIR}/deps/opus")
      endif()
    endif()

    set(_twow_opus_configured FALSE)
    if(NOT "${TWOW_VOICE_OPUS_DIR}" STREQUAL "")
      if(NOT TARGET opus)
        # Normal variables shadow cache entries inside opus/CMakeLists.txt (CMP0077=NEW via its
        # cmake_minimum_required(VERSION 3.16)). Save and restore parent scope so we never clobber
        # unrelated targets or parent cache values.
        set(_twow_opus_scoped_vars
          BUILD_SHARED_LIBS
          BUILD_TESTING
          OPUS_BUILD_SHARED_LIBRARY
          OPUS_BUILD_TESTING
          OPUS_BUILD_PROGRAMS
          OPUS_BUILD_FRAMEWORK
          OPUS_INSTALL_PKG_CONFIG_MODULE
          OPUS_INSTALL_CMAKE_CONFIG_MODULE
          OPUS_STATIC_RUNTIME
        )
        foreach(_twow_opus_var ${_twow_opus_scoped_vars})
          if(DEFINED ${_twow_opus_var})
            set(_twow_saved_def_${_twow_opus_var} TRUE)
            set(_twow_saved_val_${_twow_opus_var} "${${_twow_opus_var}}")
          else()
            set(_twow_saved_def_${_twow_opus_var} FALSE)
          endif()
        endforeach()
        set(BUILD_SHARED_LIBS OFF)
        set(BUILD_TESTING OFF)
        set(OPUS_BUILD_SHARED_LIBRARY OFF)
        set(OPUS_BUILD_TESTING OFF)
        set(OPUS_BUILD_PROGRAMS OFF)
        set(OPUS_BUILD_FRAMEWORK OFF)
        set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF)
        set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF)
        if(MSVC)
          set(OPUS_STATIC_RUNTIME ON)
        endif()
        add_subdirectory("${TWOW_VOICE_OPUS_DIR}" "${CMAKE_BINARY_DIR}/third_party/twow-opus" EXCLUDE_FROM_ALL)
        foreach(_twow_opus_var ${_twow_opus_scoped_vars})
          if(_twow_saved_def_${_twow_opus_var})
            set(${_twow_opus_var} "${_twow_saved_val_${_twow_opus_var}}")
          else()
            unset(${_twow_opus_var})
          endif()
          unset(_twow_saved_def_${_twow_opus_var})
          unset(_twow_saved_val_${_twow_opus_var})
        endforeach()
        unset(_twow_opus_scoped_vars)
      endif()
      target_link_libraries(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE opus)
      target_compile_definitions(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE TWOW_VOICE_HAS_OPUS=1)
      set(_twow_opus_configured TRUE)
    elseif(TARGET opus)
      target_link_libraries(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE opus)
      target_compile_definitions(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE TWOW_VOICE_HAS_OPUS=1)
      set(_twow_opus_configured TRUE)
    else()
      find_package(PkgConfig QUIET)
      if(PKG_CONFIG_FOUND)
        pkg_check_modules(TWOW_OPUS QUIET opus)
        if(TWOW_OPUS_FOUND)
          if(TWOW_OPUS_INCLUDE_DIRS)
            target_include_directories(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE ${TWOW_OPUS_INCLUDE_DIRS})
          endif()
          if(TWOW_OPUS_LIBRARY_DIRS)
            if(NOT CMAKE_VERSION VERSION_LESS "3.13")
              target_link_directories(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE ${TWOW_OPUS_LIBRARY_DIRS})
            else()
              link_directories(${TWOW_OPUS_LIBRARY_DIRS})
            endif()
          endif()
          target_link_libraries(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE ${TWOW_OPUS_LIBRARIES})
          target_compile_definitions(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE TWOW_VOICE_HAS_OPUS=1)
          set(_twow_opus_configured TRUE)
        endif()
      endif()
    endif()

    if(NOT _twow_opus_configured)
      if(TWOW_VOICE_ALLOW_NO_OPUS)
        message(WARNING
          "mod-twow-voice-integration: TWOW_VOICE_ALLOW_NO_OPUS=ON — libopus not found; server-side Opus TTS/STT offload is DISABLED (stub-only build).")
      else()
        message(FATAL_ERROR
          "mod-twow-voice-integration: libopus (pinned commit 02ba31e11009478dfde4a0604f2e56a8cefd7548, BSD-3-Clause) was not found. "
          "Resolve this in one of three ways:\n"
          "  1) Fetch pinned source into deps/opus/: run tools/Install-VoiceIntegration.ps1 -FetchOpus (Windows) or tools/install-voice-integration.sh --fetch-opus (Linux).\n"
          "  2) Pass -DTWOW_VOICE_OPUS_DIR=<path-to-opus-source>, or install system libopus-dev (discovered via pkg-config).\n"
          "  3) Pass -DTWOW_VOICE_ALLOW_NO_OPUS=ON to intentionally build stub-only with server-side Opus TTS/STT offload disabled.")
      endif()
    endif()
    unset(_twow_opus_configured)

    if(WIN32)
      # WinHttpCloudAudioTransport uses <winhttp.h>; ServerAudioPipeline uses BCryptGenRandom; StandaloneOffloadServer uses ws2_32.
      target_link_libraries(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE winhttp bcrypt ws2_32)
    else()
      find_package(Threads REQUIRED)
      find_package(OpenSSL REQUIRED)
      target_link_libraries(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE Threads::Threads)
      if(TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
        target_link_libraries(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE OpenSSL::SSL OpenSSL::Crypto)
      else()
        # Ildourol/core/cmake/find/FindOpenSSL.cmake defines variables without imported targets.
        if(OPENSSL_INCLUDE_DIR)
          target_include_directories(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE ${OPENSSL_INCLUDE_DIR})
        endif()
        target_link_libraries(${TWOW_VOICE_INTEGRATION_TARGET} PRIVATE ${OPENSSL_LIBRARIES} ${OPENSSL_EXTRA_LIBRARIES})
      endif()
    endif()
  endif()

  if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/README.md")
    install(FILES "${CMAKE_CURRENT_LIST_DIR}/README.md"
      DESTINATION "modules/mod-twow-voice-integration")
  endif()
  if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sql")
    install(DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/sql/"
      DESTINATION "modules/mod-twow-voice-integration/sql")
  endif()
  if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/docs")
    install(DIRECTORY "${CMAKE_CURRENT_LIST_DIR}/docs/"
      DESTINATION "modules/mod-twow-voice-integration/docs")
  endif()
endif()
