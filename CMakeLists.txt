cmake_minimum_required(VERSION 3.16)
project(mini_kv_store LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(kv_store src/kv_store.cpp)
target_include_directories(kv_store PUBLIC include)
target_compile_options(kv_store PRIVATE -Wall -Wextra -Wpedantic)

add_executable(kvstore src/main.cpp)
target_link_libraries(kvstore PRIVATE kv_store)
target_compile_options(kvstore PRIVATE -Wall -Wextra -Wpedantic)

include(CTest)
if(BUILD_TESTING)
    add_executable(kv_store_tests tests/kv_store_tests.cpp)
    target_link_libraries(kv_store_tests PRIVATE kv_store)
    target_compile_options(kv_store_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME kv_store_unit COMMAND kv_store_tests)
    add_test(
        NAME kv_store_process_persistence
        COMMAND ${CMAKE_COMMAND}
            -DCLI=$<TARGET_FILE:kvstore>
            -DDB=${CMAKE_CURRENT_BINARY_DIR}/process-persistence.db
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/process_persistence.cmake
    )
endif()
