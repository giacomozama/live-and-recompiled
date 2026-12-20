# LeiaSR on Linux (src/runtime/gpu/sr_present_linux.cpp): Leia's v2 C SDK for Linux from its release on GitHub, pinned
# by hash. Its sr_*.h headers go to that one file, and its static loader's one object into the game's host library, so
# a player kit carries it with the host and Setup links it with no change to the link line. The loader finds the runtime
# (Leia's leiasr-runtime package) when the game first asks for it: nothing of Leia's is needed for the game to start.
# Apache License 2.0 (THIRD_PARTY.txt). Sets XBE_LEIASR_OBJECT and XBE_LEIASR_INCLUDE, empty when left out.
include_guard(GLOBAL)

option(XBE_LEIASR "Build LeiaSR support into the Linux game (downloads Leia's LeiaSR SDK)" ON)
set(XBE_LEIASR_OBJECT "")
set(XBE_LEIASR_INCLUDE "")
if(NOT XBE_LEIASR OR WIN32 OR APPLE OR ANDROID)
    return()
endif()

set(XBE_LEIASR_VERSION 1.39.2)
set(XBE_LEIASR_BUILD 1.39.2+4758.498e2c9156)  # the folder the archive holds
set(XBE_LEIASR_SHA256 f9ee811f1c7800393d9b48540378f1be87d34ebdde973a7159f76bc7447f3aa6)
set(XBE_LEIASR_DIR ${CMAKE_BINARY_DIR}/_deps/leiasr_sdk)
set(archive ${XBE_LEIASR_DIR}/LeiaSR-SDK-${XBE_LEIASR_VERSION}-linux-x64.tar.gz)
set(root ${XBE_LEIASR_DIR}/leiasr-sdk-${XBE_LEIASR_BUILD})

# downloaded once (again only when its hash no longer matches), unpacked once
set(have "")
if(EXISTS ${archive})
    file(SHA256 ${archive} have)
endif()
if(NOT have STREQUAL XBE_LEIASR_SHA256)
    message(STATUS "LeiaSR SDK ${XBE_LEIASR_VERSION}")
    file(DOWNLOAD
        https://github.com/LeiaInc/LeiaSR-Runtime/releases/download/v${XBE_LEIASR_VERSION}/LeiaSR-SDK-${XBE_LEIASR_VERSION}-linux-x64.tar.gz
        ${archive} EXPECTED_HASH SHA256=${XBE_LEIASR_SHA256} STATUS status)
    list(GET status 0 code)
    if(code)
        list(GET status 1 why)
        message(FATAL_ERROR "LeiaSR SDK could not be downloaded (${why}); configure with -DXBE_LEIASR=OFF to build "
            "without LeiaSR on Linux")
    endif()
    file(REMOVE_RECURSE ${root})
endif()
if(NOT EXISTS ${root}/include/sr/sr.h OR NOT EXISTS ${root}/lib/libsrSDK_loader.a)
    file(ARCHIVE_EXTRACT INPUT ${archive} DESTINATION ${XBE_LEIASR_DIR})
endif()

# the loader is one C object (sr_loader.c), needing libdl and pthreads, which the host links already
set(object ${XBE_LEIASR_DIR}/sr_loader.c.o)
if(NOT EXISTS ${object} OR ${root}/lib/libsrSDK_loader.a IS_NEWER_THAN ${object})
    execute_process(COMMAND ${ZIG_HOST_DIR}/zig${HOST_EXE} ar x ${root}/lib/libsrSDK_loader.a sr_loader.c.o
        WORKING_DIRECTORY ${XBE_LEIASR_DIR} COMMAND_ERROR_IS_FATAL ANY)
endif()
set(XBE_LEIASR_OBJECT ${object})
set(XBE_LEIASR_INCLUDE ${root}/include)
