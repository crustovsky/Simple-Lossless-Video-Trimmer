cmake_minimum_required(VERSION 3.25)
project(trimmer VERSION 0.2.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

include(FetchContent)

FetchContent_Declare(
  imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG v1.92.0
  GIT_SHALLOW ON
)
FetchContent_Declare(
  json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
  URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
)
FetchContent_Declare(
  catch2
  GIT_REPOSITORY https://github.com/catchorg/Catch2.git
  GIT_TAG v3.7.1
  GIT_SHALLOW ON
)
FetchContent_Declare(
  nfd
  GIT_REPOSITORY https://github.com/btzy/nativefiledialog-extended.git
  GIT_TAG v1.3.0
  GIT_SHALLOW ON
)
# Portal-backed dialogs on Linux (xdg-desktop-portal over dbus), no GTK
# link; on Windows/macOS NFD uses the native APIs regardless.
set(NFD_PORTAL ON CACHE BOOL "" FORCE)
set(NFD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(imgui json catch2 nfd)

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

# Self-contained release binary: link glfw/epoxy/mpv statically from a
# prefix built by packaging/build-static-deps.sh (put its lib/pkgconfig
# first on PKG_CONFIG_PATH). Default OFF: dev and distro builds link the
# system shared libs.
option(TRIMMER_STATIC_DEPS "Link glfw, epoxy and mpv statically" OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(glfw3 REQUIRED IMPORTED_TARGET glfw3)
pkg_check_modules(mpv REQUIRED IMPORTED_TARGET mpv)
pkg_check_modules(epoxy REQUIRED IMPORTED_TARGET epoxy)
find_package(OpenGL REQUIRED)

if(TRIMMER_STATIC_DEPS)
  # _STATIC_LDFLAGS carries the full pkg-config --static link line
  # (Libs.private closure: ffmpeg libs, libass, libplacebo, ...).
  set(GLFW_DEP ${glfw3_STATIC_LDFLAGS})
  set(MPV_DEP ${mpv_STATIC_LDFLAGS})
  set(EPOXY_DEP ${epoxy_STATIC_LDFLAGS})
  target_include_directories(imgui PUBLIC ${glfw3_STATIC_INCLUDE_DIRS})
else()
  set(GLFW_DEP PkgConfig::glfw3)
  set(MPV_DEP PkgConfig::mpv)
  set(EPOXY_DEP PkgConfig::epoxy)
endif()

target_link_libraries(imgui PUBLIC ${GLFW_DEP} OpenGL::GL)

# UI-free logic; shared by the app and tests.
add_library(trimmer_core STATIC
  src/cutter.cpp
  src/model.cpp
  src/paths.cpp
  src/subprocess.cpp
  src/waveform.cpp
)
target_include_directories(trimmer_core PUBLIC src)
target_link_libraries(trimmer_core PUBLIC nlohmann_json::nlohmann_json)
target_compile_options(trimmer_core PRIVATE -Wall -Wextra)

add_executable(trimmer
  src/main.cpp
  src/timeline.cpp
)
target_link_libraries(trimmer PRIVATE trimmer_core imgui nfd ${MPV_DEP}
                      ${EPOXY_DEP})
if(TRIMMER_STATIC_DEPS)
  target_include_directories(trimmer PRIVATE ${mpv_STATIC_INCLUDE_DIRS}
                             ${epoxy_STATIC_INCLUDE_DIRS})
endif()
target_compile_definitions(trimmer PRIVATE GLFW_INCLUDE_NONE)
target_compile_options(trimmer PRIVATE -Wall -Wextra)

include(GNUInstallDirs)
install(TARGETS trimmer RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES packaging/trimmer.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
foreach(size 16 32 48 64 128 256)
  install(FILES packaging/icons/trimmer-${size}.png
          DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/${size}x${size}/apps
          RENAME trimmer.png)
endforeach()

enable_testing()
add_executable(trimmer_tests
  tests/test_cutter.cpp
  tests/test_model.cpp
  tests/test_waveform.cpp
)
target_link_libraries(trimmer_tests PRIVATE trimmer_core Catch2::Catch2WithMain)
target_compile_options(trimmer_tests PRIVATE -Wall -Wextra)
add_test(NAME trimmer_tests COMMAND trimmer_tests)

# End-to-end export check against the real ffmpeg: generated clips go
# through probe/scan/export and every output frame is compared by hash
# with the source frame it must be. Skips (exit 77) when ffmpeg or its
# x264/x265 encoders are missing.
add_executable(trimmer_e2e tests/e2e_export.cpp)
target_link_libraries(trimmer_e2e PRIVATE trimmer_core)
target_compile_options(trimmer_e2e PRIVATE -Wall -Wextra)
add_test(NAME export_e2e
         COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.sh
                 $<TARGET_FILE:trimmer_e2e> ${CMAKE_CURRENT_BINARY_DIR}/e2e)
set_tests_properties(export_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
