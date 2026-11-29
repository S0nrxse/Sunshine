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
if(NOT EXISTS ${TP}/moonlight-common-c/src/Limelight.h)
  message(FATAL_ERROR "Run ${CMAKE_CURRENT_SOURCE_DIR}/deps.sh first")
endif()

# moonlight-common-c, built with its own CMake project, unmodified.
add_subdirectory(${TP}/moonlight-common-c ${CMAKE_BINARY_DIR}/moonlight-common-c EXCLUDE_FROM_ALL)

# libgamestream from moonlight-embedded: pairing, serverinfo, applist, launch, quit.
# discover.c (mDNS/avahi) and sps.c (H.264 SPS fixups) are not needed.
set(GS ${TP}/moonlight-embedded/libgamestream)
add_library(gamestream STATIC ${GS}/client.c ${GS}/http.c ${GS}/mkcert.c ${GS}/xml.c)
target_include_directories(gamestream PUBLIC ${GS} ${TP}/moonlight-common-c/src)
target_link_libraries(gamestream PUBLIC moonlight-common-c CURL::libcurl OpenSSL::SSL OpenSSL::Crypto
  EXPAT::EXPAT PkgConfig::UUID Threads::Threads)
target_compile_options(gamestream PRIVATE -Wno-deprecated-declarations -w)

add_executable(noah-bench-client src/bench.c)
target_link_libraries(noah-bench-client PRIVATE gamestream PkgConfig::AV m)
target_compile_options(noah-bench-client PRIVATE -Wall -Wextra -Wno-unused-parameter)
