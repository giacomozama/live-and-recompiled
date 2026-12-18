# compress.cmake - kit.tar.xz in the current folder, of the paths below it named in PATHS (comma separated), for
# tools/package.cmake, which runs these all at once, each in its own folder:  cmake -DPATHS=a,b [-DQUIET=ON] -P tools/compress.cmake
#
# Two threads, in blocks of xz's own size for the level, which costs next to nothing. xz itself shows how far it is,
# unless QUIET; without it (Windows) CMake compresses, silently, and on one thread before CMake 4.3
cmake_minimum_required(VERSION 3.25)
string(REPLACE "," ";" paths "${PATHS}")
find_program(XZ xz)
set(args FORMAT gnutar)
set(tar kit.tar)
if(NOT XZ)
    set(tar kit.tar.xz)
    list(APPEND args COMPRESSION XZ COMPRESSION_LEVEL 9)
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.3)
        list(APPEND args THREADS 2)
    endif()
endif()
# relative paths are those of the current folder
file(ARCHIVE_CREATE OUTPUT ${tar} PATHS ${paths} ${args})
if(XZ)
    set(verbose -v)
    if(QUIET)
        set(verbose)
    endif()
    # xz shows its progress only on a terminal, which CMake's pipes are not: its messages go to /dev/tty, if any
    execute_process(COMMAND sh -c "if (: >/dev/tty) 2>/dev/null; then exec 2>/dev/tty; fi; exec \"$0\" -9 -T2 \"$@\" kit.tar"
        ${XZ} ${verbose} COMMAND_ERROR_IS_FATAL ANY)
endif()
