add_executable(DogAdoption Main.cpp ShelterDemo.cpp)
target_link_libraries(DogAdoption PRIVATE emberstore)
target_compile_options(DogAdoption PRIVATE ${EMBERSTORE_WARNINGS})
