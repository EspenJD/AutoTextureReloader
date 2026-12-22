cmake_minimum_required(VERSION 3.25)
project(AtrQuietHost VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Installed only into the isolated test game by tests/Run-Isolated.ps1. It is a
# separate mod so the package under test contains no harness hooks.
add_library(${PROJECT_NAME} SHARED main.cpp)
target_link_libraries(${PROJECT_NAME} ole32 advapi32)
target_compile_definitions(${PROJECT_NAME} PRIVATE NOMINMAX)
add_subdirectory("$ENV{GEODE_SDK}" "${CMAKE_CURRENT_BINARY_DIR}/geode")
setup_geode_mod(${PROJECT_NAME} DONT_INSTALL)
