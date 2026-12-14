cmake_minimum_required(VERSION 3.16)
project(parallel_image_mvp LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "This project requires Linux (including WSL) for fork and Unix IPC.")
endif()

add_executable(image_mvp src/main.cpp src/image.cpp src/job.cpp src/worker_pool.cpp
    src/inode_fs.cpp src/disk_commands.cpp src/research_labs.cpp src/research_scheduler.cpp src/scheduler.cpp src/http_server.cpp src/server_jobs.cpp)
find_package(Threads REQUIRED)
target_link_libraries(image_mvp PRIVATE Threads::Threads)
target_include_directories(image_mvp SYSTEM PRIVATE third_party/cpp-httplib)
target_compile_features(image_mvp PRIVATE cxx_std_17)
target_compile_options(image_mvp PRIVATE -Wall -Wextra -Wpedantic)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME image_mvp_smoke COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke.py $<TARGET_FILE:image_mvp>
        ${CMAKE_CURRENT_BINARY_DIR}/demo-output)
    set_tests_properties(image_mvp_smoke PROPERTIES TIMEOUT 20)
    add_test(NAME image_mvp_scheduling COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/scheduling.py $<TARGET_FILE:image_mvp>
        ${CMAKE_CURRENT_BINARY_DIR}/scheduling-output)
    set_tests_properties(image_mvp_scheduling PROPERTIES TIMEOUT 25)
    add_test(NAME image_mvp_storage COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/storage.py $<TARGET_FILE:image_mvp>
        ${CMAKE_CURRENT_BINARY_DIR}/storage-output)
    set_tests_properties(image_mvp_storage PROPERTIES TIMEOUT 30)
    add_test(NAME image_mvp_network COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/network.py $<TARGET_FILE:image_mvp>
        ${CMAKE_CURRENT_BINARY_DIR}/network-output)
    set_tests_properties(image_mvp_network PROPERTIES TIMEOUT 40)
    add_test(NAME image_mvp_extensions COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/extensions.py $<TARGET_FILE:image_mvp>
        ${CMAKE_CURRENT_BINARY_DIR}/extensions-output)
    set_tests_properties(image_mvp_extensions PROPERTIES TIMEOUT 50)
    add_test(NAME image_mvp_preemption COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/preemption.py $<TARGET_FILE:image_mvp>)
    set_tests_properties(image_mvp_preemption PROPERTIES TIMEOUT 40)
    add_test(NAME image_mvp_research COMMAND ${Python3_EXECUTABLE} -B
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/research.py $<TARGET_FILE:image_mvp>
        ${CMAKE_CURRENT_BINARY_DIR}/research-output)
    set_tests_properties(image_mvp_research PROPERTIES TIMEOUT 90)
endif()
