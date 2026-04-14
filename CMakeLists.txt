cmake_minimum_required(VERSION 3.10.0)
project(yta VERSION 0.1.0 LANGUAGES C CXX)
add_executable(yta main.cpp glad.c xdg-shell-protocol.c wlr-layer-shell-unstable-v1-client-protocol.c)
set_target_properties(yta PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
include_directories(.)
target_link_libraries(yta PRIVATE glfw GL wayland-client wayland-cursor wayland-egl m EGL)

add_custom_command(TARGET yta POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_SOURCE_DIR}/shaders
        $<TARGET_FILE_DIR:yta>/shaders
)
