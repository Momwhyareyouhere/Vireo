cmake_minimum_required(VERSION 3.20)
project(Vireo VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(VIREO_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)

# ---------------------------------------------------------------------------
# Talon: the browser engine (no UI, no platform code)
# ---------------------------------------------------------------------------
add_library(talon STATIC
    src/talon/dom/Node.cpp
    src/talon/html/Tokenizer.cpp
    src/talon/html/Parser.cpp
)
target_include_directories(talon PUBLIC src)
target_compile_options(talon PRIVATE ${VIREO_WARNINGS})

# ---------------------------------------------------------------------------
# Vireo: the browser application
# ---------------------------------------------------------------------------
add_executable(vireo src/vireo/main.cpp)
target_link_libraries(vireo PRIVATE talon)
target_compile_options(vireo PRIVATE ${VIREO_WARNINGS})

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
enable_testing()
add_executable(talon_tests tests/html_parser_tests.cpp)
target_link_libraries(talon_tests PRIVATE talon)
add_test(NAME html_parser COMMAND talon_tests)
