# CMake for tmallgenie-bridge
#
# Reuses the open-source part of sepnic/tmallgenie_open (src/ + thirdparty/)
# and links the closed-source prebuilt protocol archive lib/<arch>/
# libtmallgenie_protocol.a.  No ALSA, no PortAudio, no Snowboy: the dummy
# vendor adapter in src/GenieVendor_Dummy.c replaces all audio I/O.

cmake_minimum_required(VERSION 3.14)
project(tmallgenie_bridge C CXX)

# TOP_DIR points at the upstream checkout (override with -DTOP_DIR=...).
# Default: sibling directory of this project.
if(NOT DEFINED TOP_DIR)
    set(TOP_DIR "${CMAKE_SOURCE_DIR}/../tmallgenie_open")
endif()
get_filename_component(TOP_DIR "${TOP_DIR}" ABSOLUTE)

set(BRIDGE_DIR "${CMAKE_SOURCE_DIR}")

set(SYSUTILS_DIR   "${TOP_DIR}/thirdparty/sysutils")
set(NOPOLL_DIR     "${TOP_DIR}/thirdparty/nopoll")
set(LITEPLAYER_DIR "${TOP_DIR}/thirdparty/liteplayer")
set(LITEVAD_DIR    "${TOP_DIR}/thirdparty/litevad")
set(SPEEX_DIR      "${TOP_DIR}/thirdparty/speex")
set(MBEDTLS_DIR    "${TOP_DIR}/thirdparty/mbedtls")

# ---- Architecture -> prebuilt protocol library -----------------------------
message(STATUS "CMAKE_SYSTEM_PROCESSOR = ${CMAKE_SYSTEM_PROCESSOR}")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(PROTOCOL_LIB_DIR "${TOP_DIR}/lib/aarch64-ubuntu")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
    set(PROTOCOL_LIB_DIR "${TOP_DIR}/lib/ubuntu64")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(armv7l|armhf|arm)$")
    set(PROTOCOL_LIB_DIR "${TOP_DIR}/lib/rpi")
else()
    message(FATAL_ERROR "No prebuilt libtmallgenie_protocol.a for ${CMAKE_SYSTEM_PROCESSOR}")
endif()
if(NOT EXISTS "${PROTOCOL_LIB_DIR}/libtmallgenie_protocol.a")
    message(FATAL_ERROR "Missing ${PROTOCOL_LIB_DIR}/libtmallgenie_protocol.a")
endif()
link_directories(${PROTOCOL_LIB_DIR})
message(STATUS "Protocol lib: ${PROTOCOL_LIB_DIR}/libtmallgenie_protocol.a")

# ---- Include paths ---------------------------------------------------------
include_directories(
    ${BRIDGE_DIR}/include
    ${TOP_DIR}/include
    ${TOP_DIR}/src
    ${SYSUTILS_DIR}/include
    ${NOPOLL_DIR}/src
    ${LITEPLAYER_DIR}/include
    ${LITEPLAYER_DIR}/adapter
    ${LITEVAD_DIR}/include
    ${SPEEX_DIR}/include
    ${MBEDTLS_DIR}/include
)

set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -O3 -fPIC -Wall -std=gnu99 -DOS_LINUX")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O3 -fPIC -Wall -std=c++11 -DOS_LINUX")

# ---- Upstream open-source core --------------------------------------------
set(TMALLGENIE_OPEN_SRC
    ${TOP_DIR}/src/base/websocket_client.c
    ${TOP_DIR}/src/core/GenieService.c
    ${TOP_DIR}/src/player/GenieUtpManager.c
    ${TOP_DIR}/src/player/GeniePlayer.c
    ${TOP_DIR}/src/player/vendorplayer/GenieVendorPlayer.c
    ${TOP_DIR}/src/recorder/GenieRecorder.c
    ${TOP_DIR}/src/GenieSdk.c)
add_library(tmallgenie_open STATIC ${TMALLGENIE_OPEN_SRC})
target_compile_options(tmallgenie_open PRIVATE
    -DGENIE_HAVE_SPEEXOGG_ENABLED
    -DNOPOLL_HAVE_SYSUTILS_ENABLED
    -DNOPOLL_HAVE_MBEDTLS_ENABLED)

# ---- sysutils --------------------------------------------------------------
set(SYSUTILS_SRC
    ${SYSUTILS_DIR}/osal/unix/os_log.c
    ${SYSUTILS_DIR}/osal/unix/os_memory.c
    ${SYSUTILS_DIR}/osal/unix/os_thread.c
    ${SYSUTILS_DIR}/osal/unix/os_time.c
    ${SYSUTILS_DIR}/osal/unix/os_timer.c
    ${SYSUTILS_DIR}/osal/unix/os_misc.c
    ${SYSUTILS_DIR}/source/cutils/memdbg.c
    ${SYSUTILS_DIR}/source/cutils/mlooper.c
    ${SYSUTILS_DIR}/source/cutils/mqueue.c
    ${SYSUTILS_DIR}/source/cutils/ringbuf.c
    ${SYSUTILS_DIR}/source/cutils/lockfree_ringbuf.c
    ${SYSUTILS_DIR}/source/httpclient/httpclient.c
    ${SYSUTILS_DIR}/source/json/cJSON.c
    ${SYSUTILS_DIR}/source/json/cJSON_Utils.c)
add_library(sysutils STATIC ${SYSUTILS_SRC})
target_compile_options(sysutils PRIVATE -DSYSUTILS_HAVE_MBEDTLS_ENABLED)

# ---- nopoll (websocket) ----------------------------------------------------
set(NOPOLL_SRC
    ${NOPOLL_DIR}/src/nopoll.c
    ${NOPOLL_DIR}/src/nopoll_conn_opts.c
    ${NOPOLL_DIR}/src/nopoll_decl.c
    ${NOPOLL_DIR}/src/nopoll_listener.c
    ${NOPOLL_DIR}/src/nopoll_loop.c
    ${NOPOLL_DIR}/src/nopoll_conn.c
    ${NOPOLL_DIR}/src/nopoll_ctx.c
    ${NOPOLL_DIR}/src/nopoll_io.c
    ${NOPOLL_DIR}/src/nopoll_log.c
    ${NOPOLL_DIR}/src/nopoll_msg.c)
add_library(nopoll STATIC ${NOPOLL_SRC})
target_compile_options(nopoll PRIVATE
    -DNOPOLL_HAVE_SYSUTILS_ENABLED -DNOPOLL_HAVE_MBEDTLS_ENABLED)

# ---- liteplayer (TTS/music playback -> dummy sink) ------------------------
file(GLOB LITEPLAYER_CODEC_SRC
    ${LITEPLAYER_DIR}/thirdparty/codecs/pvmp3/src/*.cpp
    ${LITEPLAYER_DIR}/thirdparty/codecs/pvaac/*.cpp)
set(LITEPLAYER_SRC
    ${LITEPLAYER_CODEC_SRC}
    ${LITEPLAYER_DIR}/src/esp_adf/audio_element.c
    ${LITEPLAYER_DIR}/src/esp_adf/audio_event_iface.c
    ${LITEPLAYER_DIR}/src/audio_decoder/mp3_pvmp3_wrapper.c
    ${LITEPLAYER_DIR}/src/audio_decoder/mp3_decoder.c
    ${LITEPLAYER_DIR}/src/audio_decoder/aac_pvaac_wrapper.c
    ${LITEPLAYER_DIR}/src/audio_decoder/aac_decoder.c
    ${LITEPLAYER_DIR}/src/audio_decoder/m4a_decoder.c
    ${LITEPLAYER_DIR}/src/audio_decoder/wav_decoder.c
    ${LITEPLAYER_DIR}/src/audio_extractor/mp3_extractor.c
    ${LITEPLAYER_DIR}/src/audio_extractor/aac_extractor.c
    ${LITEPLAYER_DIR}/src/audio_extractor/m4a_extractor.c
    ${LITEPLAYER_DIR}/src/audio_extractor/wav_extractor.c
    ${LITEPLAYER_DIR}/src/liteplayer_adapter.c
    ${LITEPLAYER_DIR}/src/liteplayer_source.c
    ${LITEPLAYER_DIR}/src/liteplayer_parser.c
    ${LITEPLAYER_DIR}/src/liteplayer_main.c
    ${LITEPLAYER_DIR}/src/liteplayer_listplayer.c
    ${LITEPLAYER_DIR}/src/liteplayer_ttsplayer.c
    ${LITEPLAYER_DIR}/adapter/source_httpclient_wrapper.c
    ${LITEPLAYER_DIR}/adapter/source_file_wrapper.c)
add_library(liteplayer STATIC ${LITEPLAYER_SRC})
target_compile_options(liteplayer PRIVATE
    -Wno-error=narrowing
    -DLITEPLAYER_CONFIG_SINK_FIXED_S16LE
    -DOSCL_IMPORT_REF= -DOSCL_EXPORT_REF= -DOSCL_UNUSED_ARG=)
target_include_directories(liteplayer PRIVATE
    ${LITEPLAYER_DIR}/thirdparty/codecs
    ${LITEPLAYER_DIR}/thirdparty/codecs/pvmp3/include
    ${LITEPLAYER_DIR}/thirdparty/codecs/pvmp3/src
    ${LITEPLAYER_DIR}/thirdparty/codecs/pvaac
    ${LITEPLAYER_DIR}/src)

# ---- litevad (VAD, unused for text path but linked by recorder) ----------
set(LITEVAD_SRC
    ${LITEVAD_DIR}/thirdparty/webrtc/src/signal_processing/energy.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/signal_processing/division_operations.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/signal_processing/get_scaling_square.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/signal_processing/resample.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/signal_processing/resample_48khz.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/signal_processing/resample_by_2.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/signal_processing/resample_by_2_internal.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/signal_processing/resample_fractional.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/vad/vad_core.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/vad/vad_filterbank.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/vad/vad_gmm.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/vad/vad_sp.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/vad/webrtc_vad.c
    ${LITEVAD_DIR}/thirdparty/webrtc/src/resampler/resampler.cc
    ${LITEVAD_DIR}/src/litevad.c)
add_library(litevad STATIC ${LITEVAD_SRC})
target_include_directories(litevad PRIVATE ${LITEVAD_DIR}/thirdparty/webrtc/inc)
target_compile_options(litevad PRIVATE -DLITEVAD_HAVE_SYSUTILS_ENABLED)

# ---- speex -----------------------------------------------------------------
file(GLOB SPEEX_SRC ${SPEEX_DIR}/libspeex/*.c ${SPEEX_DIR}/libogg/*.c)
add_library(speex STATIC ${SPEEX_SRC})
target_compile_options(speex PRIVATE
    -DFIXED_POINT -DUSE_KISS_FFT -DEXPORT= -DSPEEX_HAVE_SYSUTILS_ENABLED)

# ---- mbedtls ---------------------------------------------------------------
file(GLOB MBEDTLS_SRC ${MBEDTLS_DIR}/library/*.c)
add_library(mbedtls STATIC ${MBEDTLS_SRC})

# ---- bridge executable -----------------------------------------------------
add_executable(genie-bridge
    ${BRIDGE_DIR}/src/GenieBridge.c
    ${BRIDGE_DIR}/src/GenieVendor_Dummy.c)
target_link_libraries(genie-bridge
    tmallgenie_open tmallgenie_protocol
    liteplayer nopoll litevad speex sysutils
    mbedtls pthread)
