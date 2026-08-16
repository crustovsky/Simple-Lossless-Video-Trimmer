cmake_minimum_required(VERSION 3.25)
project(trimmer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(FetchContent)

FetchContent_Declare(
  imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG v1.92.0
  GIT_SHALLOW ON
)
FetchContent_MakeAvailable(imgui)

# Dear ImGui ships no CMakeLists; build it plus the glfw+opengl3 backends.
add_library(imgui STATIC
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${imgui_SOURCE_DIR}/imgui_demo.cpp
  ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
)
target_include_directories(imgui PUBLIC
  ${imgui_SOURCE_DIR}
  ${imgui_SOURCE_DIR}/backends
)

find_package(PkgConfig REQUIRED)
pkg_check_modules(glfw3 REQUIRED IMPORTED_TARGET glfw3)
pkg_check_modules(mpv REQUIRED IMPORTED_TARGET mpv)
pkg_check_modules(epoxy REQUIRED IMPORTED_TARGET epoxy)
find_package(OpenGL REQUIRED)

target_link_libraries(imgui PUBLIC PkgConfig::glfw3 OpenGL::GL)

add_executable(trimmer
  src/main.cpp
)
target_link_libraries(trimmer PRIVATE imgui PkgConfig::mpv PkgConfig::epoxy)
target_compile_definitions(trimmer PRIVATE GLFW_INCLUDE_NONE)
target_compile_options(trimmer PRIVATE -Wall -Wextra)
