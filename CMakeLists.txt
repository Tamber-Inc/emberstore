cmake_minimum_required(VERSION 3.25)

project(emberstore LANGUAGES CXX)

if (APPLE)
    enable_language(OBJCXX)
endif ()

option(EMBERSTORE_ASAN "Build with AddressSanitizer" OFF)
option(EMBERSTORE_BUILD_BENCHMARKS
        "Build Apps/LogBench, which downloads SQLite to compare against" OFF)
option(EMBERSTORE_BUILD_EXAMPLES
        "Build Apps/DogAdoption, a demo of the append-only log" OFF)

if (EMBERSTORE_ASAN)
    if (MSVC)
        add_compile_options(/fsanitize=address)
    else ()
        add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address)
    endif ()
endif ()

# Warnings-as-errors for this repo's own targets only — dependencies are built
# with their own flags.
if (MSVC)
    set(EMBERSTORE_WARNINGS /W4 /WX)
else ()
    set(EMBERSTORE_WARNINGS -Wall -Werror)
endif ()

include(cmake/CPM.cmake)

if (NOT TARGET eacp-core)
    CPMAddPackage(
            NAME eacp
            GITHUB_REPOSITORY eyalamirmusic/eacp
            GIT_TAG main
            EXCLUDE_FROM_ALL YES)
endif ()

if (NOT TARGET Miro)
    CPMAddPackage(
            NAME Miro
            GITHUB_REPOSITORY eyalamirmusic/Miro
            GIT_TAG main
            EXCLUDE_FROM_ALL YES)
endif ()

add_library(emberstore STATIC
        emberstore/AtomicFile.cpp
        emberstore/IndexedLogCompaction.cpp
        emberstore/IndexedLogStore.cpp
        emberstore/LogChecksum.cpp
        emberstore/LogFile.cpp
        emberstore/LogFormat.cpp
        emberstore/LogIndex.cpp
        emberstore/LogIndexMerge.cpp
        emberstore/LogIndexWriter.cpp
        emberstore/PeriodicSync.cpp)

# The file-watching backend is per-platform — FSEvents, ReadDirectoryChangesW,
# inotify — and a platform without one fails the build rather than silently
# doing nothing. So is the append-only log's file IO, because a real sync to
# disk differs: F_FULLFSYNC on macOS, fdatasync on Linux, FlushFileBuffers on
# Windows. (Inter-process locking now comes from eacp, which carries its
# own per-platform backend.)
if (APPLE)
    target_sources(emberstore PRIVATE
            emberstore/FileWatcher-macOS.mm
            emberstore/LogFileIO-Posix.cpp
            emberstore/DiskSync-macOS.cpp)
    target_link_libraries(emberstore PUBLIC
            "-framework CoreServices" "-framework Foundation")
elseif (WIN32)
    target_sources(emberstore PRIVATE
            emberstore/FileWatcher-Windows.cpp
            emberstore/LogFileIO-Windows.cpp)
elseif (LINUX)
    # inotify is in glibc; no extra library to link.
    target_sources(emberstore PRIVATE
            emberstore/FileWatcher-Linux.cpp
            emberstore/LogFileIO-Posix.cpp
            emberstore/DiskSync-Linux.cpp)
else ()
    message(FATAL_ERROR "emberstore: no filesystem backend for this platform")
endif ()

target_include_directories(emberstore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(emberstore PUBLIC cxx_std_20)
target_compile_options(emberstore PRIVATE ${EMBERSTORE_WARNINGS})
# eacp-network carries the interprocess lock (eacp::IPC::Lock) that Document.h
# now leans on; PUBLIC because that lock leaks through our public headers.
target_link_libraries(emberstore PUBLIC eacp-core eacp-network Miro)

if (PROJECT_IS_TOP_LEVEL)
    enable_testing()
    add_subdirectory(tests)
endif ()

if (EMBERSTORE_BUILD_BENCHMARKS OR EMBERSTORE_BUILD_EXAMPLES)
    add_subdirectory(Apps)
endif ()
