cmake_minimum_required(VERSION 3.20)

include(FetchContent)

find_package(SDL3 3.2 CONFIG QUIET)
if(NOT SDL3_FOUND AND UNIX AND NOT APPLE)
    find_package(X11 QUIET)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LILITH_WAYLAND QUIET wayland-client)
    endif()
    if(NOT X11_FOUND AND NOT LILITH_WAYLAND_FOUND)
        message(STATUS "Lilith: skipping target 'lilith' (neither SDL3 nor X11/Wayland dev headers found)")
        return()
    endif()
endif()
if(NOT SDL3_FOUND)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        SDL3
        GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
        GIT_TAG f6864924f76e1a0b4abaefc76ae2ed22b1a8916e # release-3.2.8
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(SDL3)
endif()

FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG f5befd2d29e66809cd1110a152e375a7f1981f06 # v1.91.9b
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(imgui)

# Third-party Dear ImGui target: warning-isolated (no blackwall_enable_warnings,
# SYSTEM PUBLIC includes so Lilith's /W4 /WX or -Wall -Wextra -Werror stays clean).
add_library(lilith_imgui STATIC
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_sdlrenderer3.cpp"
)
target_include_directories(lilith_imgui SYSTEM PUBLIC
    "${imgui_SOURCE_DIR}"
    "${imgui_SOURCE_DIR}/backends"
)
target_link_libraries(lilith_imgui PUBLIC SDL3::SDL3)

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/lilith.desktop.in"
    "${CMAKE_CURRENT_BINARY_DIR}/lilith.desktop"
    @ONLY
)

set(LILITH_SOURCES
    src/main.cpp
)
if(WIN32)
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/lilith.rc.in"
        "${CMAKE_CURRENT_BINARY_DIR}/lilith.rc"
        @ONLY
    )
    list(APPEND LILITH_SOURCES
        "${CMAKE_CURRENT_BINARY_DIR}/lilith.rc"
        "${CMAKE_CURRENT_SOURCE_DIR}/lilith.manifest"
    )
endif()

add_executable(lilith ${LILITH_SOURCES})
target_link_libraries(lilith PRIVATE
    lilith_core
    lilith_imgui
    SDL3::SDL3
)
get_target_property(_lilith_sdl3_includes SDL3::SDL3 INTERFACE_INCLUDE_DIRECTORIES)
if(_lilith_sdl3_includes)
    target_include_directories(lilith SYSTEM PRIVATE ${_lilith_sdl3_includes})
endif()
blackwall_enable_warnings(lilith)
