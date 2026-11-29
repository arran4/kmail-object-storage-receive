# SPDX-FileCopyrightText: 2026 Arran Ubels <arran4@gmail.com>
# SPDX-License-Identifier: BSD-2-Clause

cmake_minimum_required(VERSION 3.22)
project(kmail-object-storage-receive VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)
find_package(Qt6 CONFIG REQUIRED COMPONENTS Core)

add_library(object_storage_maildrop STATIC src/maildrop.cpp src/maildrop.h)
target_link_libraries(object_storage_maildrop PUBLIC Qt6::Core)
target_include_directories(object_storage_maildrop PUBLIC src)

if(BUILD_TESTING)
    find_package(Qt6 CONFIG REQUIRED COMPONENTS Test)
    add_executable(maildrop_test tests/maildrop_test.cpp)
    set_target_properties(maildrop_test PROPERTIES AUTOMOC ON)
    target_link_libraries(maildrop_test PRIVATE object_storage_maildrop Qt6::Test)
    add_test(NAME maildrop_test COMMAND maildrop_test)
endif()
