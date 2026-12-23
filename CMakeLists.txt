cmake_minimum_required(VERSION 3.25)
project(AutoTextureReloader VERSION 1.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(ATR_RUNTIME_TESTS "Include the opt-in isolated game integration tests" OFF)
option(ATR_BUILD_TESTS "Build the standalone tests, which do not need the game" ON)

if(NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "Set GEODE_SDK to your installed Geode SDK directory.")
endif()
if(NOT WIN32)
    message(FATAL_ERROR "Auto Texture Reloader currently targets Geometry Dash on Windows.")
endif()

# PNG decompression; see src/PngDecoder.hpp.
include("$ENV{GEODE_SDK}/cmake/CPM.cmake")
CPMAddPackage(
    NAME libdeflate
    GITHUB_REPOSITORY ebiggers/libdeflate
    GIT_TAG v1.25
    OPTIONS "LIBDEFLATE_BUILD_SHARED_LIB OFF" "LIBDEFLATE_BUILD_GZIP OFF"
        "LIBDEFLATE_COMPRESSION_SUPPORT OFF")

# Everything which does not depend on the game: files, parsing and decoding.
set(ATR_CORE_SOURCES
    src/AtlasDocument.cpp
    src/DirectoryWatcher.cpp
    src/FileRead.cpp
    src/ImageDecoder.cpp
    src/PngDecoder.cpp
    src/ReloadWorker.cpp)

add_library(${PROJECT_NAME} SHARED
    ${ATR_CORE_SOURCES}
    src/FrameTable.cpp
    src/LiveReload.cpp
    src/SpriteTracker.cpp
    src/TextureUpload.cpp
    src/main.cpp)
target_link_libraries(${PROJECT_NAME} libdeflate::libdeflate_static windowscodecs ole32)
target_compile_definitions(${PROJECT_NAME} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    # Keep local symbols for exact crash-address attribution in optimized
    # builds. The .geode package still contains only the production DLL.
    target_compile_options(${PROJECT_NAME} PRIVATE /Zi)
    # The DLL names its symbols without the folder in which it was built.
    target_link_options(${PROJECT_NAME} PRIVATE /DEBUG:FULL /OPT:REF /OPT:ICF /PDBALTPATH:%_PDB%)
endif()
if(ATR_RUNTIME_TESTS)
    target_sources(${PROJECT_NAME} PRIVATE tests/RuntimeTests.cpp tests/ScenarioTests.cpp
        tests/ReloadLifecycleTests.cpp tests/PerformanceTests.cpp tests/BenchmarkTests.cpp)
    target_compile_definitions(${PROJECT_NAME} PRIVATE ATR_RUNTIME_TESTS)
endif()

add_subdirectory("$ENV{GEODE_SDK}" "${CMAKE_CURRENT_BINARY_DIR}/geode")
setup_geode_mod(${PROJECT_NAME} DONT_INSTALL)

if(ATR_BUILD_TESTS)
    enable_testing()
    add_executable(CoreTests tests/CoreTests.cpp ${ATR_CORE_SOURCES})
    target_include_directories(CoreTests PRIVATE src)
    target_link_libraries(CoreTests PRIVATE libdeflate::libdeflate_static windowscodecs ole32)
    target_compile_definitions(CoreTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    add_test(NAME CoreTests COMMAND CoreTests)
endif()
