if (EMBERSTORE_BUILD_BENCHMARKS)
    add_subdirectory(LogBench)
    add_subdirectory(CatalogueBench)
endif ()

if (EMBERSTORE_BUILD_EXAMPLES)
    add_subdirectory(DogAdoption)
endif ()
