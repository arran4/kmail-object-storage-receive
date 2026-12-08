# SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
# SPDX-License-Identifier: BSD-2-Clause

cmake_minimum_required(VERSION 3.22)
project(kmail-object-storage-receive VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)
find_package(Qt6 CONFIG REQUIRED COMPONENTS Core Network)

add_library(object_storage_maildrop STATIC src/maildrop.cpp src/maildrop.h)
target_link_libraries(object_storage_maildrop PUBLIC Qt6::Core)
target_include_directories(object_storage_maildrop PUBLIC src)

add_library(object_storage_s3 STATIC
    src/storage/s3client.cpp
    src/storage/s3client.h
    src/storage/s3exactpathreply.cpp
    src/storage/s3exactpathreply_p.h
    src/storage/s3request.cpp
    src/storage/s3request_p.h
    src/storage/s3response.cpp
    src/storage/s3response_p.h
)
set_target_properties(object_storage_s3 PROPERTIES AUTOMOC ON)
target_link_libraries(object_storage_s3 PUBLIC Qt6::Core PRIVATE Qt6::Network)
target_include_directories(object_storage_s3 PUBLIC src)

if(BUILD_TESTING)
    find_package(Qt6 CONFIG REQUIRED COMPONENTS Test)
    add_executable(maildrop_test tests/maildrop_test.cpp)
    set_target_properties(maildrop_test PROPERTIES AUTOMOC ON)
    target_link_libraries(maildrop_test PRIVATE object_storage_maildrop Qt6::Test)
    add_test(NAME maildrop_test COMMAND maildrop_test)

    foreach(test s3request_test s3client_test)
        add_executable(${test} tests/${test}.cpp)
        set_target_properties(${test} PROPERTIES AUTOMOC ON)
        target_link_libraries(${test} PRIVATE object_storage_s3 Qt6::Network Qt6::Test)
        add_test(NAME ${test} COMMAND ${test})
    endforeach()
endif()
