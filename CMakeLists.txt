cmake_minimum_required(VERSION 3.24)
project(DesktopReveal VERSION 1.1.1 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(DesktopReveal WIN32
    src/main.cpp
    src/CrashLogger.h
    src/CrashLogger.cpp
    src/DesktopReveal.h
    src/DesktopReveal.cpp
    src/MacKeymap.h
    src/MacKeymap.cpp
    src/app.rc
)

set_source_files_properties(src/app.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/app.manifest;${CMAKE_CURRENT_SOURCE_DIR}/src/app.ico"
)

target_include_directories(DesktopReveal PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(DesktopReveal PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    APP_VERSION="${PROJECT_VERSION}"
)

if(MINGW)
    target_compile_options(DesktopReveal PRIVATE -Wall -Wextra)
    target_link_options(DesktopReveal PRIVATE
        -municode
        -static
        -static-libgcc
        -static-libstdc++
        $<$<CONFIG:Release>:-s>
    )
endif()

target_link_libraries(DesktopReveal PRIVATE
    user32
    gdi32
    shell32
    advapi32
    dwmapi
    winmm
    wtsapi32
)
