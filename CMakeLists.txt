cmake_minimum_required(VERSION 3.20)
project(Vireo VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------------------
# A light build: building Vireo shouldn't take over the machine.
# ---------------------------------------------------------------------------
# -O2, not CMake's default -O3: compiles ~30% faster in less memory, and the
# browser is just as fast.
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG" CACHE STRING "Release flags" FORCE)

# Each compiler needs ~450 MB for the biggest files, so only a few run at
# once (Ninja would otherwise start one per core, plus two). Raise it on a
# big machine: cmake -B build -DVIREO_JOBS=8
set(VIREO_JOBS 2 CACHE STRING "Compilers to run at once (Ninja)")
set_property(GLOBAL PROPERTY JOB_POOLS vireo_compile=${VIREO_JOBS} vireo_link=1)
set(CMAKE_JOB_POOL_COMPILE vireo_compile)
set(CMAKE_JOB_POOL_LINK vireo_link)

# Compilers run at low priority, so the desktop stays responsive.
option(VIREO_NICE "Run compilers at low CPU priority" ON)
find_program(NICE_PROGRAM nice)
if(VIREO_NICE AND NICE_PROGRAM)
    set_property(GLOBAL PROPERTY RULE_LAUNCH_COMPILE "${NICE_PROGRAM} -n 15")
    set_property(GLOBAL PROPERTY RULE_LAUNCH_LINK "${NICE_PROGRAM} -n 15")
endif()

# The tests are for working on Vireo; a normal build skips them.
option(VIREO_TESTS "Build the tests" OFF)

set(VIREO_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)

# ---------------------------------------------------------------------------
# Talon: the browser engine (no UI, no platform code)
# ---------------------------------------------------------------------------
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(Freetype REQUIRED)
find_package(Fontconfig REQUIRED)
find_package(SDL3 REQUIRED CONFIG)
find_package(PNG REQUIRED)
find_package(GIF REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(TURBOJPEG REQUIRED IMPORTED_TARGET libturbojpeg)
pkg_check_modules(WEBP REQUIRED IMPORTED_TARGET libwebp)
pkg_check_modules(HARFBUZZ REQUIRED IMPORTED_TARGET harfbuzz)

add_library(talon STATIC
    src/talon/dom/Node.cpp
    src/talon/html/Tokenizer.cpp
    src/talon/html/Parser.cpp
    src/talon/net/URL.cpp
    src/talon/net/Connection.cpp
    src/talon/net/Http.cpp
    src/talon/net/Loader.cpp
    src/talon/net/Cache.cpp
    src/talon/js/Parser.cpp
    src/talon/js/Object.cpp
    src/talon/js/Realm.cpp
    src/talon/js/Interpreter.cpp
    src/talon/js/Builtins.cpp
    src/talon/js/BuiltinsText.cpp
    src/talon/js/RegExp.cpp
    src/talon/js/Fiber.cpp
    src/talon/js/Promise.cpp
    src/talon/script/DomBindings.cpp
    src/talon/script/DomApi.cpp
    src/talon/net/Cookies.cpp
    src/talon/text/Encoding.cpp
    src/talon/css/Stylesheet.cpp
    src/talon/css/StyleResolver.cpp
    src/talon/css/Length.cpp
    src/talon/layout/Layout.cpp
    src/talon/layout/SystemFonts.cpp
    src/talon/gfx/Canvas.cpp
    src/talon/gfx/Image.cpp
    src/talon/gfx/Path.cpp
    src/talon/svg/Svg.cpp
    src/talon/paint/Color.cpp
    src/talon/paint/DisplayList.cpp
    src/talon/paint/Gradient.cpp
    src/talon/Page.cpp
)
target_include_directories(talon PUBLIC src)
target_link_libraries(talon PUBLIC OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB Freetype::Freetype Fontconfig::Fontconfig
    PNG::PNG GIF::GIF PkgConfig::TURBOJPEG PkgConfig::WEBP PkgConfig::HARFBUZZ)
target_compile_options(talon PRIVATE ${VIREO_WARNINGS})

# ---------------------------------------------------------------------------
# Vireo: the browser application
# ---------------------------------------------------------------------------
add_executable(vireo src/vireo/main.cpp src/vireo/BrowserWindow.cpp src/vireo/Config.cpp src/vireo/Library.cpp src/vireo/Downloads.cpp)
target_link_libraries(vireo PRIVATE talon SDL3::SDL3)
target_compile_options(vireo PRIVATE ${VIREO_WARNINGS})

# ---------------------------------------------------------------------------
# Tests (cmake -B build -DVIREO_TESTS=ON, then ctest --test-dir build)
# ---------------------------------------------------------------------------
if(NOT VIREO_TESTS)
    return()
endif()
enable_testing()
foreach(name html_parser url http encoding css layout paint image loading svg cookie forms font js script)
    add_executable(${name}_tests tests/${name}_tests.cpp)
    target_link_libraries(${name}_tests PRIVATE talon)
    add_test(NAME ${name} COMMAND ${name}_tests)
endforeach()

# The browser application's own logic (config, address bar input)
add_executable(browser_tests tests/browser_tests.cpp src/vireo/Config.cpp src/vireo/Library.cpp src/vireo/Downloads.cpp)
target_include_directories(browser_tests PRIVATE src/vireo)
target_link_libraries(browser_tests PRIVATE talon)
add_test(NAME browser COMMAND browser_tests)
