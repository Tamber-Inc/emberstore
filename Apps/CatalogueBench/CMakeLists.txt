add_executable(CatalogueBench
        CatalogueBenchReport.cpp
        CatalogueBenchRunner.cpp
        CatalogueItemModel.cpp
        Main.cpp)

if (APPLE)
    target_sources(CatalogueBench PRIVATE ProcessMemory-macOS.cpp)
elseif (WIN32)
    target_sources(CatalogueBench PRIVATE ProcessMemory-Windows.cpp)
    target_link_libraries(CatalogueBench PRIVATE psapi)
elseif (LINUX)
    target_sources(CatalogueBench PRIVATE ProcessMemory-Linux.cpp)
else ()
    message(FATAL_ERROR "CatalogueBench: no process memory backend for this platform")
endif ()

target_link_libraries(CatalogueBench PRIVATE emberstore)
target_compile_options(CatalogueBench PRIVATE ${EMBERSTORE_WARNINGS})
