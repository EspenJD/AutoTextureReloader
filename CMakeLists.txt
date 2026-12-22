cmake_minimum_required(VERSION 3.25)
project(AutoTextureReloader VERSION 1.2.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(ATR_RUNTIME_TESTS "Include the opt-in isolated game integration tests" OFF)
option(ATR_BUILD_TESTS "Build standalone watcher and atlas inventory tests" ON)

if(NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "Set GEODE_SDK to your installed Geode SDK directory.")
endif()
if(NOT WIN32)
    message(FATAL_ERROR "Auto Texture Reloader currently targets Geometry Dash on Windows.")
endif()

add_library(${PROJECT_NAME} SHARED src/main.cpp src/TextureReload.cpp src/FileWatcher.cpp
    src/DirectoryWatcher.cpp src/AtlasReload.cpp src/SpriteRefresh.cpp src/TextureWorker.cpp
    src/AtlasInventory.cpp src/NativeAtlasCatalog.cpp)
target_link_libraries(${PROJECT_NAME} windowscodecs ole32 xmllite)
target_compile_definitions(${PROJECT_NAME} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    # Keep local symbols for exact crash-address attribution in optimized
    # builds. The .geode package still contains only the production DLL.
    target_compile_options(${PROJECT_NAME} PRIVATE /Zi)
    target_link_options(${PROJECT_NAME} PRIVATE /DEBUG:FULL /OPT:REF /OPT:ICF)
endif()
if(ATR_RUNTIME_TESTS)
    target_sources(${PROJECT_NAME} PRIVATE tests/RuntimeTests.cpp tests/ReloadLifecycleTests.cpp
        tests/PerformanceTests.cpp tests/StartupTests.cpp)
    target_compile_definitions(${PROJECT_NAME} PRIVATE ATR_RUNTIME_TESTS)
endif()

add_subdirectory("$ENV{GEODE_SDK}" "${CMAKE_CURRENT_BINARY_DIR}/geode")
setup_geode_mod(${PROJECT_NAME} DONT_INSTALL)

if(ATR_BUILD_TESTS)
    enable_testing()
    add_executable(FileWatcherTests tests/FileWatcherTests.cpp src/FileWatcher.cpp src/DirectoryWatcher.cpp)
    target_include_directories(FileWatcherTests PRIVATE src)
    target_compile_definitions(FileWatcherTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    add_test(NAME FileWatcherTests COMMAND FileWatcherTests)
    add_executable(AtlasInventoryTests tests/AtlasInventoryTests.cpp src/AtlasInventory.cpp)
    target_include_directories(AtlasInventoryTests PRIVATE src)
    target_compile_definitions(AtlasInventoryTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(AtlasInventoryTests PRIVATE xmllite ole32)
    add_test(NAME AtlasInventoryTests COMMAND AtlasInventoryTests)
endif()
