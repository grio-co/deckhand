cmake_minimum_required(VERSION 3.25)
project(DeckHand VERSION 0.1.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
option(DECKHAND_WITH_API "Build the REST/WebSocket API server into the app (needs OpenSSL)" ON)
option(DECKHAND_WITH_SQLCIPHER "Link SQLCipher (needed to import encrypted source libraries)" ON)
enable_testing()
if(MSVC)
  add_compile_options(/W4 /utf-8 /permissive- /Zc:__cplusplus /EHsc /wd4100 /wd4244 /wd4267 /wd4127)
  add_link_options(/MANIFEST:NO)  # our .rc files carry the manifest; the linker's own would be a duplicate (CVT1100)
else()
  add_compile_options(-Wall -Wextra)
endif()
if(WIN32)
  # Windows 10 and later. NOMINMAX / LEAN_AND_MEAN keep <windows.h> from breaking std::min and the winsock order.
  add_compile_definitions(_WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A000000 WIN32_LEAN_AND_MEAN NOMINMAX
    _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS)
  enable_language(RC)
  if(MINGW)
    add_compile_definitions(__USE_MINGW_ANSI_STDIO=1)  # C99 printf/snprintf (%zu, %lld) instead of the old msvcrt ones
  endif()
endif()

# ---- third party -----------------------------------------------------------
# OpenSSL: one pinned version for every platform (scripts/openssl.env; updating: docs/OPENSSL.md), static. macOS links the
# build from scripts/build-openssl.sh, passed as -DOPENSSL_ROOT=<prefix>; Linux and Windows find it with find_package
# (-DOPENSSL_ROOT_DIR=<prefix> -DOPENSSL_USE_STATIC_LIBS=ON, as scripts/build-linux.sh and the Windows image do).
file(STRINGS ${CMAKE_SOURCE_DIR}/scripts/openssl.env _dh_ossl_pin REGEX "^OPENSSL_VERSION=")
string(REPLACE "OPENSSL_VERSION=" "" DECKHAND_OPENSSL_PINNED "${_dh_ossl_pin}")
function(dh_check_openssl_version found)
  if(NOT found STREQUAL DECKHAND_OPENSSL_PINNED)
    message(WARNING "OpenSSL ${found} is not the pinned ${DECKHAND_OPENSSL_PINNED} (scripts/openssl.env). Builds that ship "
      "must use the pinned version: scripts/build-openssl.sh builds it.")
  endif()
endfunction()
if(APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(OPENSSL_ROOT "" CACHE PATH "Static OpenSSL prefix from scripts/build-openssl.sh (it prints the prefix)")
  if(NOT EXISTS "${OPENSSL_ROOT}/lib/libssl.a" OR NOT EXISTS "${OPENSSL_ROOT}/lib/libcrypto.a")
    message(FATAL_ERROR "OpenSSL not found (OPENSSL_ROOT='${OPENSSL_ROOT}'). Build the pinned version and pass its prefix:\n"
      "  cmake -S . -B build -DOPENSSL_ROOT=\"$(scripts/build-openssl.sh)\"\n"
      "(scripts/build-macos.sh and scripts/build-embed.sh do this themselves.)")
  endif()
  file(STRINGS "${OPENSSL_ROOT}/include/openssl/opensslv.h" _dh_ossl_v REGEX "define +OPENSSL_VERSION_STR +\"")
  string(REGEX REPLACE ".*\"([^\"]+)\".*" "\\1" _dh_ossl_v "${_dh_ossl_v}")
  dh_check_openssl_version("${_dh_ossl_v}")
endif()
if(NOT APPLE AND NOT WIN32)
  find_package(PkgConfig REQUIRED)
endif()
option(DECKHAND_SYSTEM_SQLITE "Use the system/package SQLite or SQLCipher instead of the vendored SQLCipher (no FTS5 guarantee)" OFF)
add_library(dh_sqlite INTERFACE)
if(NOT DECKHAND_SYSTEM_SQLITE)
  # One SQLCipher for every platform: the pinned amalgamation in third_party/sqlcipher (see its README), built here with
  # the features DeckHand needs (FTS5 for the library search index). With DECKHAND_WITH_SQLCIPHER=OFF the same source is
  # compiled without the codec: plain SQLite, no crypto library needed.
  add_library(dh_sqlcipher STATIC third_party/sqlcipher/sqlite3.c)
  target_include_directories(dh_sqlcipher SYSTEM PUBLIC third_party/sqlcipher)
  target_compile_definitions(dh_sqlcipher PRIVATE SQLITE_ENABLE_FTS5 SQLITE_TEMP_STORE=2 SQLITE_THREADSAFE=1 SQLITE_DQS=0
    SQLITE_OMIT_LOAD_EXTENSION SQLITE_DEFAULT_MEMSTATUS=0)
  target_compile_options(dh_sqlcipher PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
  set(THREADS_PREFER_PTHREAD_FLAG ON)
  find_package(Threads REQUIRED)
  target_link_libraries(dh_sqlcipher PUBLIC Threads::Threads)
  set(_dh_sqlite_link "")
  if(DECKHAND_WITH_SQLCIPHER)
    target_compile_definitions(dh_sqlcipher PRIVATE SQLITE_HAS_CODEC SQLITE_EXTRA_INIT=sqlcipher_extra_init
      SQLITE_EXTRA_SHUTDOWN=sqlcipher_extra_shutdown)
    target_compile_definitions(dh_sqlite INTERFACE DECKHAND_WITH_SQLCIPHER=1)
    if(APPLE)
      # CommonCrypto (part of the OS): the database needs no OpenSSL, on iOS as well as macOS.
      target_compile_definitions(dh_sqlcipher PRIVATE SQLCIPHER_CRYPTO_CC)
      target_link_libraries(dh_sqlcipher PUBLIC "-framework Security")
      set(_dh_sqlite_link " -framework Security")
    else()
      # OpenSSL's libcrypto, the library the API server and sync encryption already use.
      if(WIN32)
        set(OPENSSL_USE_STATIC_LIBS ON)
      endif()
      find_package(OpenSSL REQUIRED)
      target_compile_definitions(dh_sqlcipher PRIVATE SQLCIPHER_CRYPTO_OPENSSL)
      target_link_libraries(dh_sqlcipher PUBLIC OpenSSL::Crypto)
      if(WIN32)
        target_link_libraries(dh_sqlcipher PUBLIC ws2_32 crypt32 advapi32 user32 gdi32)
      endif()
    endif()
  endif()
  target_compile_definitions(dh_sqlite INTERFACE DECKHAND_VENDORED_SQLITE=1)
  target_link_libraries(dh_sqlite INTERFACE dh_sqlcipher)
  if(APPLE)
    file(GENERATE OUTPUT ${CMAKE_BINARY_DIR}/sqlite_link.txt CONTENT "$<TARGET_FILE:dh_sqlcipher>${_dh_sqlite_link}")
  endif()
else()
  # The system's library: Homebrew's static SQLCipher on macOS, the distribution's libsqlcipher on Linux, vcpkg's
  # sqlcipher port on Windows, or plain SQLite with DECKHAND_WITH_SQLCIPHER=OFF. These are often built without FTS5.
  if(DECKHAND_WITH_SQLCIPHER AND APPLE)
    set(SQLCIPHER_ROOT "/opt/homebrew/opt/sqlcipher" CACHE PATH "SQLCipher prefix")
    set(OPENSSL_CRYPTO "${OPENSSL_ROOT}/lib/libcrypto.a" CACHE FILEPATH "libcrypto used by SQLCipher")
    target_include_directories(dh_sqlite SYSTEM INTERFACE ${SQLCIPHER_ROOT}/include/sqlcipher)
    target_compile_definitions(dh_sqlite INTERFACE SQLITE_HAS_CODEC DECKHAND_WITH_SQLCIPHER=1)
    target_link_libraries(dh_sqlite INTERFACE ${SQLCIPHER_ROOT}/lib/libsqlcipher.a ${OPENSSL_CRYPTO} z)
  elseif(DECKHAND_WITH_SQLCIPHER AND WIN32)
    # Windows: SQLCipher built against OpenSSL (scripts/windows/Dockerfile for MinGW, vcpkg's `sqlcipher` port for MSVC).
    # Headers are looked up as <prefix>/include/sqlcipher/sqlite3.h so a plain SQLite header is never picked up.
    find_package(OpenSSL REQUIRED)
    set(_dh_prefixes ${CMAKE_PREFIX_PATH} ${CMAKE_FIND_ROOT_PATH} ${SQLCIPHER_ROOT})
    find_path(SQLCIPHER_INCLUDE_DIR sqlite3.h HINTS ${_dh_prefixes} PATH_SUFFIXES include/sqlcipher NO_DEFAULT_PATH)
    find_library(SQLCIPHER_LIBRARY NAMES sqlcipher libsqlcipher HINTS ${_dh_prefixes} PATH_SUFFIXES lib NO_DEFAULT_PATH)
    if(NOT SQLCIPHER_INCLUDE_DIR OR NOT SQLCIPHER_LIBRARY)
      message(FATAL_ERROR "SQLCipher not found: set CMAKE_PREFIX_PATH (or SQLCIPHER_ROOT) to a prefix with include/sqlcipher/sqlite3.h and lib/sqlcipher")
    endif()
    target_include_directories(dh_sqlite SYSTEM INTERFACE ${SQLCIPHER_INCLUDE_DIR})
    target_compile_definitions(dh_sqlite INTERFACE SQLITE_HAS_CODEC DECKHAND_WITH_SQLCIPHER=1)
    # An imported target, so that CMake keeps libsqlcipher before the libcrypto it needs on the static link line.
    add_library(dh_sqlcipher_lib STATIC IMPORTED)
    set_target_properties(dh_sqlcipher_lib PROPERTIES IMPORTED_LOCATION "${SQLCIPHER_LIBRARY}"
      INTERFACE_LINK_LIBRARIES "OpenSSL::Crypto;crypt32;ws2_32;advapi32;user32;gdi32")
    target_link_libraries(dh_sqlite INTERFACE dh_sqlcipher_lib)
  elseif(DECKHAND_WITH_SQLCIPHER)
    # Linux: the distribution's SQLCipher (libsqlcipher-dev), found through pkg-config.
    pkg_check_modules(SQLCIPHER REQUIRED IMPORTED_TARGET sqlcipher)
    target_compile_definitions(dh_sqlite INTERFACE SQLITE_HAS_CODEC DECKHAND_WITH_SQLCIPHER=1)
    target_link_libraries(dh_sqlite INTERFACE PkgConfig::SQLCIPHER)
  else()
    find_package(SQLite3 REQUIRED)
    target_link_libraries(dh_sqlite INTERFACE SQLite::SQLite3)
  endif()
  if(APPLE)
    if(DECKHAND_WITH_SQLCIPHER)
      file(WRITE ${CMAKE_BINARY_DIR}/sqlite_link.txt "${SQLCIPHER_ROOT}/lib/libsqlcipher.a ${OPENSSL_CRYPTO} -lz")
    else()
      file(WRITE ${CMAKE_BINARY_DIR}/sqlite_link.txt "-lsqlite3")
    endif()
  endif()
endif()

add_library(dh_miniaudio STATIC third_party/miniaudio/miniaudio_impl.c)
target_include_directories(dh_miniaudio SYSTEM PUBLIC third_party/miniaudio)
target_compile_definitions(dh_miniaudio PUBLIC MA_NO_DECODING MA_NO_ENCODING MA_NO_GENERATION
  MA_NO_RESOURCE_MANAGER MA_NO_NODE_GRAPH MA_NO_ENGINE)
target_compile_options(dh_miniaudio PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)
if(APPLE)
  target_compile_definitions(dh_miniaudio PUBLIC MA_NO_RUNTIME_LINKING)
  target_link_libraries(dh_miniaudio PUBLIC "-framework CoreFoundation" "-framework CoreAudio" "-framework AudioToolbox")
elseif(WIN32)
  # Windows: WASAPI (shared mode) through miniaudio; its COM and mmdevice entry points are resolved at run time.
  target_link_libraries(dh_miniaudio PUBLIC ole32 winmm)
else()
  # Linux: leave runtime linking on. miniaudio then dlopen()s PulseAudio, ALSA and JACK when the output
  # opens and picks the first that works, so the binary needs none of them at build or load time.
  find_package(Threads REQUIRED)
  target_link_libraries(dh_miniaudio PUBLIC Threads::Threads ${CMAKE_DL_LIBS} m)
endif()

# ---- schema embedded from the single source file ----------------------------
file(READ src/library/schema.sql DH_SCHEMA_SQL)
file(WRITE ${CMAKE_BINARY_DIR}/gen/deckhand_schema.inc "R\"DHSQL(${DH_SCHEMA_SQL})DHSQL\"")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS src/library/schema.sql)

# dh_lib(name DEPS a b ...): static library from src/<name>/*.cpp, headers in src/<name>/include
function(dh_lib name)
  cmake_parse_arguments(A "" "" "DEPS" ${ARGN})
  file(GLOB srcs CONFIGURE_DEPENDS src/${name}/*.cpp)
  add_library(dh_${name} STATIC ${srcs})
  target_include_directories(dh_${name} PUBLIC src/${name}/include)
  foreach(d ${A_DEPS})
    target_link_libraries(dh_${name} PUBLIC dh_${d})
  endforeach()
endfunction()

add_library(dh_core INTERFACE)
target_include_directories(dh_core INTERFACE src/core/include)

dh_lib(log       DEPS core)
dh_lib(i18n      DEPS core log)
dh_lib(library   DEPS core log sqlite)
target_include_directories(dh_library PRIVATE ${CMAKE_BINARY_DIR}/gen)
dh_lib(import    DEPS core log library)
dh_lib(export    DEPS core log)
dh_lib(analysis  DEPS core log)
dh_lib(capture   DEPS core log analysis)
# Video decks (src/video, docs/VIDEO.md): decode video files and stills, mix them on the CPU, follow the audio decks. macOS decodes with
# AVFoundation (.mm files, also the output window under platform/macos/VideoOutput); other platforms build a stub that reports "not available".
option(DECKHAND_WITH_VIDEO "Build the video decks module (decoding is macOS only for now; elsewhere a stub)" ON)
if(DECKHAND_WITH_VIDEO)
  dh_lib(video DEPS core log api)
  if(APPLE)
    enable_language(OBJCXX)
    target_sources(dh_video PRIVATE src/video/apple_decoder.mm)
    set_source_files_properties(src/video/apple_decoder.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(dh_video PUBLIC "-framework AVFoundation" "-framework CoreMedia" "-framework CoreVideo"
      "-framework ImageIO" "-framework CoreGraphics" "-framework Foundation")
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
      target_sources(dh_video PRIVATE platform/macos/VideoOutput/video_output_window.mm)
      set_source_files_properties(platform/macos/VideoOutput/video_output_window.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
      target_include_directories(dh_video PUBLIC platform/macos/VideoOutput)
      target_link_libraries(dh_video PUBLIC "-framework AppKit" "-framework QuartzCore")
    endif()
  elseif(WIN32)
    # Media Foundation Source Reader for video, WIC for pictures, the Sink Writer for the test movie.
    target_sources(dh_video PRIVATE src/video/mf_decoder.cpp)
    target_link_libraries(dh_video PUBLIC mfplat mfreadwrite mfuuid propsys ole32 oleaut32 uuid windowscodecs)
  elseif(UNIX)
    # Linux: the FFmpeg libraries the audio decoder uses (libavformat/libavcodec/libavutil) plus libswscale for BGRA.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(FFMPEG_VIDEO IMPORTED_TARGET libavformat libavcodec libswscale libavutil)
    endif()
    if(TARGET PkgConfig::FFMPEG_VIDEO)
      target_sources(dh_video PRIVATE src/video/ffmpeg_decoder.cpp src/video/ffmpeg_testing.cpp)
      target_link_libraries(dh_video PUBLIC PkgConfig::FFMPEG_VIDEO)
      target_compile_definitions(dh_video PUBLIC DECKHAND_VIDEO_FFMPEG=1)
    else()
      message(STATUS "video: FFmpeg (libavformat/libavcodec/libswscale/libavutil) not found, video decoding stays a stub")
    endif()
  endif()
endif()
# The vocal detector reads cached stems (src/stems/cache.hpp); the stems module has no dependency back on analysis.
target_link_libraries(dh_analysis PUBLIC dh_stems)
dh_lib(audio     DEPS core log miniaudio plugins)
dh_lib(midi      DEPS core log audio)
dh_lib(broadcast DEPS core log)
dh_lib(sync      DEPS core log library)
dh_lib(api       DEPS core log)
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  # iOS has no OpenSSL and no API server: it links dh_api only for the JSON type, so the TLS/server sources are left out
  # (they include OpenSSL headers). The OpenSSL include/link lines further down then name nothing that is compiled.
  set_property(TARGET dh_api PROPERTY SOURCES src/api/json.cpp src/api/fileio.cpp)
endif()

# Lighting: DMX output (Art-Net, sACN, serial widgets) and the automatic show. Plain C++ and sockets, no dependency;
# every output is off until the user enables it. Off for builds that must not carry it (iOS).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(_dh_lighting_default OFF)
else()
  set(_dh_lighting_default ON)
endif()
option(DECKHAND_WITH_LIGHTING "Build the lighting module (DMX over Art-Net / sACN, automatic light show)" ${_dh_lighting_default})
if(DECKHAND_WITH_LIGHTING)
  dh_lib(lighting DEPS core log analysis broadcast)
  if(WIN32)
    target_link_libraries(dh_lighting PUBLIC ws2_32)
  endif()
endif()

# Plug-in hosting (src/plugins): third-party effect plug-ins in the effect chains. Audio Units (macOS) and VST3 (macOS,
# Windows, Linux); iOS gets a stub with the same interface. System libraries only; the VST3 C API header is vendored in
# third_party/vst3_c_api (BSD-3-Clause).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(_dh_plugins_default OFF)
else()
  set(_dh_plugins_default ON)
endif()
option(DECKHAND_WITH_PLUGINS "Host third-party audio effect plug-ins (Audio Units, VST3; stub on iOS)" ${_dh_plugins_default})
option(DECKHAND_WITH_VST3 "Host VST3 effect plug-ins (needs DECKHAND_WITH_PLUGINS)" ON)
dh_lib(plugins DEPS core log)
# vst3_host.cpp is compiled on every platform (it is only the COM-style host objects), so the vendored header is always on the path.
target_include_directories(dh_plugins SYSTEM PRIVATE third_party/vst3_c_api)
if(DECKHAND_WITH_PLUGINS AND APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
  target_link_libraries(dh_plugins PUBLIC "-framework AudioToolbox" "-framework CoreFoundation" "-framework CoreAudio" "-framework AppKit")
  # Plug-in windows (src/plugins/editor.hpp): the floating panel and the Audio Unit view code are Objective-C++ (ARC).
  enable_language(OBJCXX)
  target_sources(dh_plugins PRIVATE src/plugins/editor_mac.mm src/plugins/au_editor.mm)
  set_source_files_properties(src/plugins/editor_mac.mm src/plugins/au_editor.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
else()
  target_compile_definitions(dh_plugins PUBLIC DECKHAND_PLUGINS_DISABLED=1)  # no Audio Unit backend
endif()
if(DECKHAND_WITH_PLUGINS AND DECKHAND_WITH_VST3 AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
  target_include_directories(dh_plugins SYSTEM PRIVATE third_party/vst3_c_api)
  if(UNIX AND NOT APPLE)
    target_link_libraries(dh_plugins PUBLIC ${CMAKE_DL_LIBS})
  endif()
else()
  target_compile_definitions(dh_plugins PUBLIC DECKHAND_VST3_DISABLED=1)
endif()
add_executable(deckhand-plugin-probe src/plugins/tool/probe_main.cpp)
target_link_libraries(deckhand-plugin-probe dh_plugins)
if(APPLE)
  target_include_directories(dh_api SYSTEM PRIVATE ${OPENSSL_ROOT}/include)
  target_link_libraries(dh_api PUBLIC ${OPENSSL_ROOT}/lib/libssl.a ${OPENSSL_ROOT}/lib/libcrypto.a)
else()
  if(WIN32)
    set(OPENSSL_USE_STATIC_LIBS ON)
  endif()
  find_package(OpenSSL REQUIRED)
  dh_check_openssl_version("${OPENSSL_VERSION}")
  target_link_libraries(dh_api PUBLIC OpenSSL::SSL OpenSSL::Crypto)
  if(WIN32)
    target_link_libraries(dh_api PUBLIC ws2_32 crypt32 advapi32 user32 gdi32)
  endif()
endif()
# Opt-in metadata fill from an open music database (src/metadata, docs/METADATA.md). Always built; without the option, or without a TLS
# library (iOS), the network part is a stub that fails with a clear message. Off at run time until the user enables it.
option(DECKHAND_WITH_METADATA "Build the HTTPS client for the opt-in metadata lookup (OFF = stub)" ON)
dh_lib(metadata DEPS core log library api)
set(_dh_meta_tls OFF)
if(DECKHAND_WITH_METADATA AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
  if(APPLE)
    if(EXISTS "${OPENSSL_ROOT}/lib/libssl.a")
      set(_dh_meta_tls ON)
    endif()
  else()
    set(_dh_meta_tls ON)  # find_package(OpenSSL REQUIRED) above succeeded
  endif()
endif()
if(_dh_meta_tls)
  target_compile_definitions(dh_metadata PRIVATE DECKHAND_METADATA_TLS=1)
  if(APPLE)
    target_include_directories(dh_metadata SYSTEM PRIVATE ${OPENSSL_ROOT}/include)
    # Trust anchors come from the system (Keychain) on macOS: our OpenSSL has no certificate store of its own.
    target_link_libraries(dh_metadata PUBLIC "-framework Security" "-framework CoreFoundation")
  endif()
  if(WIN32)
    target_link_libraries(dh_metadata PUBLIC crypt32)
  endif()
else()
  target_compile_definitions(dh_metadata PRIVATE DECKHAND_METADATA_TLS=0)
endif()
target_compile_definitions(dh_metadata PRIVATE DH_METADATA_APP_VERSION="${PROJECT_VERSION}")
target_include_directories(dh_metadata PRIVATE src/api src/metadata)

# Sync folder encryption uses libcrypto; builds without OpenSSL (API off, e.g. iOS) cannot encrypt or read it.
if(DECKHAND_WITH_API)
  target_compile_definitions(dh_sync PRIVATE DECKHAND_SYNC_CRYPTO=1)
  if(APPLE)
    target_include_directories(dh_sync SYSTEM PRIVATE ${OPENSSL_ROOT}/include)
    target_link_libraries(dh_sync PUBLIC ${OPENSSL_ROOT}/lib/libcrypto.a)
  else()
    target_link_libraries(dh_sync PUBLIC OpenSSL::Crypto)
    if(WIN32)
      target_link_libraries(dh_sync PUBLIC ws2_32 crypt32 advapi32 user32 gdi32)
    endif()
  endif()
endif()
dh_lib(skin      DEPS core log i18n)
dh_lib(gfx       DEPS core log)
dh_lib(services  DEPS core log library audio export analysis)
# The API server needs OpenSSL; platforms without it (iOS) build with -DDECKHAND_WITH_API=OFF.
if(DECKHAND_WITH_API)
  dh_lib(app     DEPS core log library import audio midi gfx services api i18n skin broadcast sync capture metadata)
  target_compile_definitions(dh_app PRIVATE DECKHAND_WITH_API=1)
else()
  dh_lib(app     DEPS core log library import audio midi gfx services i18n skin broadcast sync capture metadata)
  target_compile_definitions(dh_app PRIVATE DECKHAND_WITH_API=0)
endif()

# Video decks: the application side (VideoService) compiles in both cases; only the module needs linking.
if(DECKHAND_WITH_VIDEO)
  target_link_libraries(dh_app PUBLIC dh_video)
  target_compile_definitions(dh_app PRIVATE DECKHAND_WITH_VIDEO=1)
else()
  target_compile_definitions(dh_app PRIVATE DECKHAND_WITH_VIDEO=0)
endif()

# The application's lighting bridge compiles in both cases (a stub without the module); only the module needs linking.
if(DECKHAND_WITH_LIGHTING)
  target_link_libraries(dh_app PUBLIC dh_lighting)
  target_compile_definitions(dh_app PRIVATE DECKHAND_WITH_LIGHTING=1)
else()
  target_compile_definitions(dh_app PRIVATE DECKHAND_WITH_LIGHTING=0)
endif()

# ---- stem separation (offline, cached; see docs/STEMS.md) ---------------------------------------------------
# The module itself is plain C++ and always builds. DECKHAND_WITH_STEMS=OFF compiles it as a stub (stems_available() is
# false, separate() fails). The ONNX Runtime backend is added automatically when third_party/onnxruntime is present
# (scripts/fetch-stems-runtime.sh); without it the default build and CI are unchanged.
option(DECKHAND_WITH_STEMS "Build offline stem separation (disabled = stub)" ON)
set(DH_ORT_DIR ${CMAKE_SOURCE_DIR}/third_party/onnxruntime)
if(EXISTS ${DH_ORT_DIR}/include/onnxruntime_cxx_api.h)
  set(_dh_onnx_default ON)
else()
  set(_dh_onnx_default OFF)
endif()
option(DECKHAND_WITH_ONNX "Link ONNX Runtime for stem models (auto-OFF when third_party/onnxruntime is absent)" ${_dh_onnx_default})
dh_lib(stems     DEPS core)
# Built-in ONNX graph executor (src/stems/graph): no third-party dependency; Accelerate is a system framework on macOS.
file(GLOB dh_stems_graph_srcs CONFIGURE_DEPENDS src/stems/graph/*.cpp)
target_sources(dh_stems PRIVATE ${dh_stems_graph_srcs})
if(APPLE)
  target_link_libraries(dh_stems PUBLIC "-framework Accelerate")
endif()
if(NOT DECKHAND_WITH_STEMS)
  target_compile_definitions(dh_stems PUBLIC DECKHAND_STEMS_DISABLED=1)
endif()
if(DECKHAND_WITH_STEMS AND DECKHAND_WITH_ONNX)
  if(NOT EXISTS ${DH_ORT_DIR}/include/onnxruntime_cxx_api.h)
    message(WARNING "DECKHAND_WITH_ONNX is ON but third_party/onnxruntime is missing: building without it")
  else()
    find_library(DH_ORT_LIB NAMES onnxruntime HINTS ${DH_ORT_DIR}/lib NO_DEFAULT_PATH REQUIRED)
    target_include_directories(dh_stems SYSTEM PRIVATE ${DH_ORT_DIR}/include)
    target_compile_definitions(dh_stems PUBLIC DECKHAND_WITH_ONNX=1)
    target_link_libraries(dh_stems PUBLIC ${DH_ORT_LIB})
    if(NOT WIN32)
      target_link_options(dh_stems PUBLIC "-Wl,-rpath,${DH_ORT_DIR}/lib")
    endif()
  endif()
endif()
target_link_libraries(dh_app PUBLIC dh_stems)
add_executable(deckhand-stems tools/deckhand_stems.cpp)
target_link_libraries(deckhand-stems dh_stems)

# ---- platform glue (C APIs shared by macOS and iOS) ---------------------------
if(APPLE)
  file(GLOB apple_srcs CONFIGURE_DEPENDS platform/apple/*.cpp)
  add_library(dh_platform STATIC ${apple_srcs})
  target_link_libraries(dh_platform PUBLIC dh_audio dh_midi
    "-framework AudioToolbox" "-framework CoreMIDI" "-framework CoreFoundation" "-framework CoreAudio")
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    target_link_libraries(dh_platform PUBLIC "-framework IOKit")  # HID (iOS has no IOHID: hid_apple.cpp compiles to a stub)
  endif()
elseif(WIN32)
  # Windows: Media Foundation decodes (plus built-in PCM WAV/AIFF readers), WinMM does MIDI.
  file(GLOB win_srcs CONFIGURE_DEPENDS platform/windows/*.cpp)
  add_library(dh_platform STATIC ${win_srcs})
  target_link_libraries(dh_platform PUBLIC dh_audio dh_midi mfplat mfreadwrite mfuuid propsys ole32 oleaut32 uuid winmm hid setupapi)
  # IPC (shared memory, control channel, process spawn) and the control sockets.
  target_link_libraries(dh_audio PUBLIC ws2_32 bcrypt advapi32 ole32)
  target_link_libraries(dh_broadcast PUBLIC ws2_32)
  target_link_libraries(dh_api PUBLIC ws2_32)
  # src/app uses a few POSIX names (localtime_r, chmod, ssize_t, __attribute__): map them from the build side.
  target_compile_options(dh_app PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/FI${CMAKE_SOURCE_DIR}/platform/windows/compat/dh_compat.h,-include${CMAKE_SOURCE_DIR}/platform/windows/compat/dh_compat.h>)
  if(MINGW)
    # Run anywhere without the MinGW runtime DLLs next to the exe; winpthread is linked whole so std::thread works.
    # libwinpthread.a carries its own VERSIONINFO resource, which would clash with ours: link a copy without it.
    execute_process(COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=libwinpthread.a OUTPUT_VARIABLE _dh_pthread_a
                    OUTPUT_STRIP_TRAILING_WHITESPACE)
    set(_dh_pthread_flag -lwinpthread)
    if(EXISTS "${_dh_pthread_a}")
      set(_dh_pthread_copy ${CMAKE_BINARY_DIR}/libwinpthread_nores.a)
      file(COPY_FILE "${_dh_pthread_a}" ${_dh_pthread_copy})
      execute_process(COMMAND ${CMAKE_AR} d ${_dh_pthread_copy} version.o ERROR_QUIET)
      set(_dh_pthread_flag ${_dh_pthread_copy})
    endif()
    add_link_options(-static -static-libgcc -static-libstdc++ -Wl,--whole-archive ${_dh_pthread_flag} -Wl,--no-whole-archive)
  endif()
elseif(UNIX)
  # Linux: FFmpeg (libavformat/libavcodec/libswresample, LGPL, dynamic) decodes; the ALSA sequencer does MIDI.
  pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libswresample libavutil)
  pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)
  file(GLOB linux_srcs CONFIGURE_DEPENDS platform/linux/*.cpp)
  add_library(dh_platform STATIC ${linux_srcs})
  target_link_libraries(dh_platform PUBLIC dh_audio dh_midi PkgConfig::FFMPEG PkgConfig::ALSA)
endif()
# The export glue decodes files, and decode_file() lives in the platform library (link order matters to GNU ld).
target_link_libraries(dh_services PUBLIC dh_platform)

# ---- programs -----------------------------------------------------------------
# The audio engine in its own process: owns the output device, recorder and controller hub so the UI can crash
# or hang without stopping the music (ARCHITECTURE.md, "Engine process").
file(GLOB enginehost_srcs CONFIGURE_DEPENDS src/enginehost/*.cpp)
# Console programs on Windows carry a UTF-8 manifest and version info (platform/windows/resources/console.rc).
if(WIN32)
  set(DH_CONSOLE_RC platform/windows/resources/console.rc)
else()
  set(DH_CONSOLE_RC "")
endif()
add_executable(deckhand-engine ${enginehost_srcs} ${DH_CONSOLE_RC})
target_link_libraries(deckhand-engine dh_midi dh_audio dh_platform dh_log)

add_executable(deckhandctl src/cli/main.cpp ${DH_CONSOLE_RC})
target_link_libraries(deckhandctl dh_library dh_import dh_audio dh_services dh_api dh_platform)
target_sources(deckhandctl PRIVATE src/cli/capture_cmd.cpp)  # `deckhandctl capture ...`
target_link_libraries(deckhandctl dh_capture)
target_sources(deckhandctl PRIVATE src/cli/metadata_cmd.cpp)  # `deckhandctl metadata ...`
target_link_libraries(deckhandctl dh_metadata)

file(GLOB test_srcs CONFIGURE_DEPENDS tests/test_*.cpp)
list(FILTER test_srcs EXCLUDE REGEX "test_stems(_graph|_service)?\\.cpp$")  # test_stems depends on dh_stems only (below)
if(NOT DECKHAND_WITH_LIGHTING)
  list(FILTER test_srcs EXCLUDE REGEX "test_lighting[a-z_]*\\.cpp$")
endif()
list(FILTER test_srcs EXCLUDE REGEX "test_video[a-z_]*\\.cpp$")  # built below against dh_video alone
foreach(t ${test_srcs})
  get_filename_component(n ${t} NAME_WE)
  add_executable(${n} ${t} ${DH_CONSOLE_RC})
  target_link_libraries(${n} dh_library dh_import dh_export dh_analysis dh_audio dh_midi dh_gfx dh_api dh_skin dh_i18n
    dh_broadcast dh_sync dh_platform)
  add_test(NAME ${n} COMMAND ${n} WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
endforeach()
if(TARGET test_sync_settings)
  target_include_directories(test_sync_settings PRIVATE src/app/include)
endif()
if(TARGET test_chain_app)
  target_link_libraries(test_chain_app dh_app dh_plugins)
  add_dependencies(test_chain_app deckhand-plugin-probe)
  target_compile_definitions(test_chain_app PRIVATE DH_PLUGIN_PROBE_EXE="$<TARGET_FILE:deckhand-plugin-probe>")
endif()
# The REST routes through the real bridge on a free loopback port (offline engine, stub host); plug-in units use Apple's own delay only.
if(TARGET test_api_routes)
  target_link_libraries(test_api_routes dh_app dh_plugins)
  target_include_directories(test_api_routes PRIVATE src/app)
  add_dependencies(test_api_routes deckhand-plugin-probe)
  target_compile_definitions(test_api_routes PRIVATE DH_PLUGIN_PROBE_EXE="$<TARGET_FILE:deckhand-plugin-probe>")
endif()
# The vocal band's geometry (header only, shared by the main waveform and the overview).
if(TARGET test_vocal_band)
  target_include_directories(test_vocal_band PRIVATE src/app)
endif()
if(TARGET test_plugin_chain)
  target_link_libraries(test_plugin_chain dh_plugins)
  add_dependencies(test_plugin_chain deckhand-plugin-probe deckhand-engine)
  target_compile_definitions(test_plugin_chain PRIVATE DH_PLUGIN_PROBE_EXE="$<TARGET_FILE:deckhand-plugin-probe>")
endif()
if(TARGET test_plugins)
  target_link_libraries(test_plugins dh_plugins)
  add_dependencies(test_plugins deckhand-plugin-probe)
  target_compile_definitions(test_plugins PRIVATE DH_PLUGIN_PROBE_EXE="$<TARGET_FILE:deckhand-plugin-probe>")
endif()
if(DECKHAND_WITH_VIDEO)
  foreach(n test_video test_video_decoder test_video_compose_ref test_video_orient)
    add_executable(${n} tests/${n}.cpp ${DH_CONSOLE_RC})
    target_link_libraries(${n} dh_video)
    add_test(NAME ${n} COMMAND ${n} WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  endforeach()
  # Compositor benchmark: prints ms per frame, not registered with ctest (run it by hand).
  add_executable(test_video_bench tests/test_video_bench.cpp ${DH_CONSOLE_RC})
  target_link_libraries(test_video_bench dh_video)
endif()
# VST3 test modules (tests/vst3_fixture): a tiny gain effect and a crashing twin, assembled as real module bundles under
# <build>/vst3_fixture/. Nothing is installed.
if(DECKHAND_WITH_PLUGINS AND DECKHAND_WITH_VST3 AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
  if(APPLE)
    set(_dh_v3_dir "MacOS")
  elseif(WIN32)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
      set(_dh_v3_dir "arm64-win")
    else()
      set(_dh_v3_dir "x86_64-win")
    endif()
  else()
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
      set(_dh_v3_dir "aarch64-linux")
    else()
      set(_dh_v3_dir "x86_64-linux")
    endif()
  endif()
  function(dh_vst3_fixture target bundle)
    add_library(${target} MODULE tests/vst3_fixture/dh_testplug.cpp)
    if(APPLE)  # the fixture's editor view is a plain NSView (tests/vst3_fixture/dh_testview_mac.mm)
      enable_language(OBJCXX)
      target_sources(${target} PRIVATE tests/vst3_fixture/dh_testview_mac.mm)
      target_link_libraries(${target} PRIVATE "-framework AppKit")
    endif()
    target_include_directories(${target} SYSTEM PRIVATE third_party/vst3_c_api)
    target_compile_definitions(${target} PRIVATE ${ARGN})
    set_target_properties(${target} PROPERTIES PREFIX "" SUFFIX "" OUTPUT_NAME ${bundle}
      LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/vst3_fixture/raw RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/vst3_fixture/raw
      CXX_VISIBILITY_PRESET hidden)
    set(_root ${CMAKE_BINARY_DIR}/vst3_fixture/${bundle}.vst3/Contents)
    if(APPLE)
      file(WRITE ${_root}/Info.plist "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>${bundle}</string><key>CFBundleIdentifier</key><string>test.deckhand.${bundle}</string><key>CFBundlePackageType</key><string>BNDL</string><key>CFBundleVersion</key><string>1</string></dict></plist>\n")
      set(_dest ${_root}/MacOS/${bundle})
    elseif(WIN32)
      set(_dest ${_root}/${_dh_v3_dir}/${bundle}.vst3)
      # MinGW's linker appends .exe to an output without an extension (even a DLL), so give the raw module its real one.
      set_target_properties(${target} PROPERTIES SUFFIX ".vst3")
    else()
      set(_dest ${_root}/${_dh_v3_dir}/${bundle}.so)
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory ${_root}/${_dh_v3_dir}
      COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${target}> ${_dest})
  endfunction()
  dh_vst3_fixture(dh_vst3_testgain DhTestPlug)
  dh_vst3_fixture(dh_vst3_testcrash DhTestCrash DH_FIXTURE_CRASH=1)
  foreach(t test_vst3_host test_plugin_editor test_plugin_editor_engine test_plugin_presets)
    if(TARGET ${t})
      target_link_libraries(${t} dh_plugins)
      add_dependencies(${t} deckhand-plugin-probe dh_vst3_testgain dh_vst3_testcrash)
      if(t STREQUAL "test_plugin_editor_engine" OR t STREQUAL "test_plugin_presets")
        add_dependencies(${t} deckhand-engine)
      endif()
      target_compile_definitions(${t} PRIVATE DH_VST3_FIXTURE_DIR="${CMAKE_BINARY_DIR}/vst3_fixture"
        DH_PLUGIN_PROBE_EXE="$<TARGET_FILE:deckhand-plugin-probe>")
    endif()
  endforeach()
endif()
if(DECKHAND_WITH_LIGHTING)
  foreach(t test_lighting test_lighting_net test_lighting_show)
    if(TARGET ${t})
      target_link_libraries(${t} dh_lighting)
    endif()
  endforeach()
endif()
# The stem playback test writes real stem cache files, so it also links the stem module (and wants the engine process built first).
if(TARGET test_engine_stems)
  target_link_libraries(test_engine_stems dh_stems)
  target_include_directories(test_engine_stems PRIVATE src/audio)
  add_dependencies(test_engine_stems deckhand-engine)
endif()
# The helper-exit test starts the engine helper (null audio, no MIDI).
if(TARGET test_engine_helper_exit)
  add_dependencies(test_engine_helper_exit deckhand-engine)
endif()
# The exporter parses ".dhstems" itself; this test writes through the real StemCache so the layouts cannot drift.
if(TARGET test_export_stems_cache)
  target_link_libraries(test_export_stems_cache dh_stems)
  target_include_directories(test_export_stems_cache PRIVATE src/export)
endif()
# The instance lock test compiles the lock itself (no need for the whole application).
if(TARGET test_instance_lock)
  target_sources(test_instance_lock PRIVATE src/app/instance_lock.cpp)
  target_include_directories(test_instance_lock PRIVATE src/app/include)
endif()
# The controller panel test uses the application layer (preferences, mapping inventory, skin bindings).
# Panels' headless parts: the confirmation dialog, the recording indicators and quit guard, the export report, the shared-playlist glue.
foreach(t test_app_video test_metadata_job test_mixer_prefs test_confirm_dialog test_status_indicators test_export_report test_shared_playlist_ui test_cue_follow_confirm)
  if(TARGET ${t})
    target_link_libraries(${t} dh_app)
    target_include_directories(${t} PRIVATE src/app)
  endif()
endforeach()
if(TARGET test_controller_panel)
  target_link_libraries(test_controller_panel dh_app)
  target_include_directories(test_controller_panel PRIVATE src/app)
endif()
# The keymap test checks the shipped shortcuts against the application's control table, which lives in dh_app.
if(TARGET test_seq_app)
  target_link_libraries(test_seq_app dh_app)
endif()
if(TARGET test_keymap)
  target_link_libraries(test_keymap dh_app)
endif()
# The queue and automix tests compile the application-layer sources directly (they need only library + audio), so they do
# not depend on the whole dh_app (stems, UI).
foreach(t test_queue test_automix test_cue_suggest test_prep_mode test_suggest test_auto_analyse)
  if(TARGET ${t})
    target_sources(${t} PRIVATE src/app/auto_analyse.cpp src/app/play_queue.cpp src/app/automix.cpp src/app/cue_suggest.cpp src/app/prep_mode.cpp src/app/next_tracks.cpp)
    target_link_libraries(${t} dh_services dh_analysis)  # automix takes its default mix points from the phrase analysis
    target_include_directories(${t} PRIVATE src/app/include)
  endif()
endforeach()
if(TARGET test_auto_analyse)
  target_include_directories(test_auto_analyse PRIVATE src/app)  # add_reveal.hpp
endif()
add_executable(test_stems tests/test_stems.cpp ${DH_CONSOLE_RC})
target_link_libraries(test_stems dh_stems)
target_compile_definitions(test_stems PRIVATE DH_STEMS_TEST_DIR="${CMAKE_SOURCE_DIR}/tools/stems_test_models" DH_STEMS_MODELS_DIR="${CMAKE_SOURCE_DIR}/third_party/models")
add_test(NAME test_stems COMMAND test_stems WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
# The stem service (install path end to end, local files in place of downloads): app-layer source on top of dh_stems only.
add_executable(test_stems_service tests/test_stems_service.cpp src/app/stems_service.cpp ${DH_CONSOLE_RC})
target_link_libraries(test_stems_service dh_stems dh_audio dh_platform dh_log)
target_include_directories(test_stems_service PRIVATE src/app/include)
target_compile_definitions(test_stems_service PRIVATE DH_STEMS_MODELS_DIR="${CMAKE_SOURCE_DIR}/third_party/models" DH_RESOURCE_DIR="${CMAKE_SOURCE_DIR}/resources")
add_test(NAME test_stems_service COMMAND test_stems_service WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
add_executable(test_stems_graph tests/test_stems_graph.cpp ${DH_CONSOLE_RC})
target_link_libraries(test_stems_graph dh_stems)
target_include_directories(test_stems_graph PRIVATE src/stems)
target_compile_definitions(test_stems_graph PRIVATE DH_STEMS_TEST_DIR="${CMAKE_SOURCE_DIR}/tools/stems_test_models" DH_STEMS_MODELS_DIR="${CMAKE_SOURCE_DIR}/third_party/models" DH_STEMS_SKELETON_DIR="${CMAKE_SOURCE_DIR}/resources/stem-models/skeletons")
add_test(NAME test_stems_graph COMMAND test_stems_graph WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
# The export glue test needs the services module as well.
target_link_libraries(test_usb_export dh_services)

# ---- Linux platform tests (decoder, ALSA sequencer, text rasteriser) -------------------------
if(UNIX AND NOT APPLE)
  add_executable(test_linux_decoder platform/linux/tests/decoder_test.cpp)
  target_link_libraries(test_linux_decoder dh_platform dh_audio)
  add_test(NAME test_linux_decoder COMMAND test_linux_decoder WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  add_executable(test_linux_midi platform/linux/tests/midi_test.cpp)
  target_link_libraries(test_linux_midi dh_platform dh_midi PkgConfig::ALSA)
  add_test(NAME test_linux_midi COMMAND test_linux_midi WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  add_executable(test_linux_engine_fallback platform/linux/tests/engine_fallback_test.cpp)
  target_link_libraries(test_linux_engine_fallback dh_audio dh_platform)
  add_test(NAME test_linux_engine_fallback COMMAND test_linux_engine_fallback WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
endif()

# ---- Linux shell (SDL3 window, OpenGL 3.3 renderer, Pango text) ---------------------------
if(UNIX AND NOT APPLE)
  option(DECKHAND_BUILD_SHELL "Build the Linux desktop shell (needs SDL3, OpenGL and Pango)" ON)
  if(DECKHAND_BUILD_SHELL)
    find_package(SDL3 CONFIG REQUIRED)
    pkg_check_modules(PANGO REQUIRED IMPORTED_TARGET pangocairo)
    file(GLOB shell_srcs CONFIGURE_DEPENDS platform/linux/shell/*.cpp)
    add_executable(deckhand ${shell_srcs})
    target_include_directories(deckhand PRIVATE src/app/include)
    target_link_libraries(deckhand dh_app dh_platform SDL3::SDL3 PkgConfig::PANGO)
    add_executable(test_linux_text platform/linux/tests/text_test.cpp platform/linux/shell/text.cpp
                   platform/linux/shell/renderer.cpp)
    target_include_directories(test_linux_text PRIVATE src/app/include)
    target_link_libraries(test_linux_text SDL3::SDL3 PkgConfig::PANGO)
    add_test(NAME test_linux_text COMMAND test_linux_text WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    # Resources next to the binary in the share/deckhand layout (controllers/, lang/, skins/).
    set(DH_SHARE ${CMAKE_BINARY_DIR}/share/deckhand)
    add_custom_command(TARGET deckhand POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory ${DH_SHARE}/controllers
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/controllers ${DH_SHARE}/controllers
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/resources/lang ${DH_SHARE}/lang
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/resources/skins ${DH_SHARE}/skins
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/resources/keymaps ${DH_SHARE}/keymaps
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/resources/stem-models ${DH_SHARE}/stem-models)
    include(GNUInstallDirs)
    # deckhand-engine must sit beside deckhand: the app starts it from its own folder (ARCHITECTURE.md, "Engine process").
    install(TARGETS deckhand deckhand-engine deckhandctl RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(FILES ${CMAKE_SOURCE_DIR}/platform/linux/packaging/deckhand.desktop
            DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES ${CMAKE_SOURCE_DIR}/platform/linux/packaging/deckhand.svg
            DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
    # Raster icons for launchers that do not read SVG (16..512 px, generated by tools/make_icons.sh).
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/platform/linux/packaging/icons/hicolor
            DESTINATION ${CMAKE_INSTALL_DATADIR}/icons FILES_MATCHING PATTERN "*.png")
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/controllers/ DESTINATION ${CMAKE_INSTALL_DATADIR}/deckhand/controllers
            FILES_MATCHING PATTERN "*.dhmap")
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/resources/lang ${CMAKE_SOURCE_DIR}/resources/skins ${CMAKE_SOURCE_DIR}/resources/keymaps ${CMAKE_SOURCE_DIR}/resources/stem-models
            DESTINATION ${CMAKE_INSTALL_DATADIR}/deckhand)
  endif()
endif()

# ---- Windows platform tests and shell (Win32 window, Direct3D 11, DirectWrite) --------------------
if(WIN32)
  add_executable(test_windows_decoder platform/windows/tests/decoder_test.cpp ${DH_CONSOLE_RC})
  target_link_libraries(test_windows_decoder dh_platform dh_audio)
  add_test(NAME test_windows_decoder COMMAND test_windows_decoder WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  add_executable(test_windows_midi platform/windows/tests/midi_test.cpp ${DH_CONSOLE_RC})
  target_link_libraries(test_windows_midi dh_platform dh_midi winmm)
  add_test(NAME test_windows_midi COMMAND test_windows_midi WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  add_executable(test_windows_hid platform/windows/tests/hid_test.cpp ${DH_CONSOLE_RC})
  target_link_libraries(test_windows_hid dh_platform dh_midi hid setupapi)
  add_test(NAME test_windows_hid COMMAND test_windows_hid WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  add_executable(test_windows_ipc platform/windows/tests/ipc_test.cpp ${DH_CONSOLE_RC})
  target_link_libraries(test_windows_ipc dh_audio dh_platform ws2_32)
  add_dependencies(test_windows_ipc deckhand-engine)  # the test starts the engine process from its own folder
  add_test(NAME test_windows_ipc COMMAND test_windows_ipc WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
  option(DECKHAND_BUILD_SHELL "Build the Windows desktop shell" ON)
  if(DECKHAND_BUILD_SHELL)
    file(GLOB shell_srcs CONFIGURE_DEPENDS platform/windows/shell/*.cpp)
    add_executable(deckhand WIN32 ${shell_srcs} platform/windows/resources/deckhand.rc)
    target_include_directories(deckhand PRIVATE src/app/include)
    target_link_libraries(deckhand dh_app dh_platform d3d11 dxgi dwrite ole32 shell32 user32 gdi32 imm32 uuid)
    if(MINGW)
      target_link_options(deckhand PRIVATE -municode)  # wWinMain entry point
    endif()
    add_executable(test_windows_text platform/windows/tests/text_test.cpp platform/windows/shell/text.cpp
                   platform/windows/shell/png.cpp ${DH_CONSOLE_RC})
    target_include_directories(test_windows_text PRIVATE src/app/include)
    target_link_libraries(test_windows_text dwrite ole32 user32 uuid)
    add_test(NAME test_windows_text COMMAND test_windows_text WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    # Resources beside the exe in the share/deckhand layout (controllers/, lang/, skins/), as on Linux.
    set(DH_SHARE ${CMAKE_BINARY_DIR}/share/deckhand)
    add_custom_command(TARGET deckhand POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory ${DH_SHARE}/controllers
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/controllers ${DH_SHARE}/controllers
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/resources/lang ${DH_SHARE}/lang
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/resources/skins ${DH_SHARE}/skins
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/resources/keymaps ${DH_SHARE}/keymaps
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/resources/stem-models ${DH_SHARE}/stem-models)
    # deckhand-engine must sit beside deckhand: the app starts it from its own folder.
    install(TARGETS deckhand deckhand-engine deckhandctl RUNTIME DESTINATION .)
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/controllers/ DESTINATION share/deckhand/controllers FILES_MATCHING PATTERN "*.dhmap")
    install(DIRECTORY ${CMAKE_SOURCE_DIR}/resources/lang ${CMAKE_SOURCE_DIR}/resources/skins ${CMAKE_SOURCE_DIR}/resources/keymaps ${CMAKE_SOURCE_DIR}/resources/stem-models DESTINATION share/deckhand)
  endif()
endif()

# Link arguments for shells that link the core outside CMake (see scripts/).
if(APPLE)
  file(WRITE ${CMAKE_BINARY_DIR}/tls_link.txt "${OPENSSL_ROOT}/lib/libssl.a ${OPENSSL_ROOT}/lib/libcrypto.a")
endif()

# Metadata module tests (never touch the network: injected transport and clock).
file(GLOB metadata_tests CONFIGURE_DEPENDS tests/test_metadata_fill*.cpp)
foreach(t ${metadata_tests})
  get_filename_component(n ${t} NAME_WE)
  if(TARGET ${n})
    target_link_libraries(${n} dh_metadata)
    target_include_directories(${n} PRIVATE src/metadata)
  endif()
endforeach()

# Capture module tests: the core library on top of the common test link set.
file(GLOB capture_tests CONFIGURE_DEPENDS tests/test_capture_*.cpp tests/test_flac*.cpp)
foreach(t ${capture_tests})
  get_filename_component(n ${t} NAME_WE)
  if(TARGET ${n})
    target_link_libraries(${n} dh_capture)
  endif()
endforeach()

# No test may reach the network: the metadata HTTPS transport refuses to open a socket while DECKHAND_NO_NETWORK is set.
get_directory_property(_dh_all_tests TESTS)
if(_dh_all_tests)
  set_tests_properties(${_dh_all_tests} PROPERTIES ENVIRONMENT "DECKHAND_NO_NETWORK=1")
endif()
# The 20000-track export takes 70-180 s on the hosted Windows runner, right at the general 180 s limit.
if(TEST test_export)
  set_tests_properties(test_export PROPERTIES TIMEOUT 600)
endif()
