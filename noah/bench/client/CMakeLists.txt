# Sunshine-NOAH headless bench client. Run ./deps.sh first (pinned sources in third_party/).
cmake_minimum_required(VERSION 3.16)
project(noah-bench-client C)
set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(CURL REQUIRED)
find_package(EXPAT REQUIRED)
pkg_check_modules(UUID REQUIRED IMPORTED_TARGET uuid)
pkg_check_modules(AV REQUIRED IMPORTED_TARGET libavcodec libavutil)

set(TP ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
# NOAH_MLC_VARIANT: "stock" (default) builds moonlight-common-c unmodified; "fix" builds the copy
# with patches/mlc-recovered-shard-length.patch (diagnostic: recovered FEC shards get the length
# of the received ones). Build each variant in its own build directory.
set(NOAH_MLC_VARIANT stock CACHE STRING "moonlight-common-c variant: stock or fix")
if(NOAH_MLC_VARIANT STREQUAL "fix")
  set(MLC ${TP}/moonlight-common-c-fix)
else()
  set(MLC ${TP}/moonlight-common-c)
endif()
if(NOT EXISTS ${MLC}/src/Limelight.h)
  message(FATAL_ERROR "Run ${CMAKE_CURRENT_SOURCE_DIR}/deps.sh first")
endif()

# moonlight-common-c, built with its own CMake project. The source is unmodified for "stock";
# FEC_VERBOSE only adds the "Recovered N video data shards from frame F" log line, which the
# client turns into the per-frame fec_shards column.
add_subdirectory(${MLC} ${CMAKE_BINARY_DIR}/moonlight-common-c EXCLUDE_FROM_ALL)
target_compile_definitions(moonlight-common-c PRIVATE FEC_VERBOSE)

# libgamestream from moonlight-embedded: pairing, serverinfo, applist, launch, quit.
# discover.c (mDNS/avahi) and sps.c (H.264 SPS fixups) are not needed.
set(GS ${TP}/moonlight-embedded/libgamestream)
add_library(gamestream STATIC ${GS}/client.c ${GS}/http.c ${GS}/mkcert.c ${GS}/xml.c)
target_include_directories(gamestream PUBLIC ${GS} ${MLC}/src)
target_link_libraries(gamestream PUBLIC moonlight-common-c CURL::libcurl OpenSSL::SSL OpenSSL::Crypto
  EXPAT::EXPAT PkgConfig::UUID Threads::Threads)
target_compile_options(gamestream PRIVATE -Wno-deprecated-declarations -w)

add_executable(noah-bench-client src/bench.c)
target_link_libraries(noah-bench-client PRIVATE gamestream PkgConfig::AV m)
target_compile_definitions(noah-bench-client PRIVATE NOAH_MLC_VARIANT="${NOAH_MLC_VARIANT}")
target_compile_options(noah-bench-client PRIVATE -Wall -Wextra -Wno-unused-parameter)
