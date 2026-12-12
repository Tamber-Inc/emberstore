# SQLite comes in as the plain amalgamation, which has no CMake of its own, so
# the zip is download-only and the target is built here.
enable_language(C)

CPMAddPackage(
        NAME sqlite3
        URL https://www.sqlite.org/2026/sqlite-amalgamation-3520000.zip
        DOWNLOAD_ONLY YES)

if (sqlite3_ADDED AND NOT TARGET sqlite3)
    add_library(sqlite3 STATIC ${sqlite3_SOURCE_DIR}/sqlite3.c)
    target_include_directories(sqlite3 SYSTEM PUBLIC ${sqlite3_SOURCE_DIR})
    # dlopen and pthreads live outside libc on older glibc.
    find_package(Threads REQUIRED)
    target_link_libraries(sqlite3 PUBLIC ${CMAKE_DL_LIBS} Threads::Threads)
endif ()

add_executable(LogBench Main.cpp SqliteBench.cpp)
target_link_libraries(LogBench PRIVATE emberstore sqlite3)
target_compile_options(LogBench PRIVATE ${EMBERSTORE_WARNINGS})
