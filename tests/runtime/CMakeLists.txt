cmake_minimum_required(VERSION 3.20)
project(preflash_runtime_tests C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()
include(FetchContent)
FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz)
FetchContent_Declare(json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz)
# A real project brings its own LVGL. The folder named here doesn't exist, which
# leaves LVGL's own build out of it: the sources are compiled below.
FetchContent_Declare(lvgl
    URL https://github.com/lvgl/lvgl/archive/refs/tags/v9.3.0.tar.gz
    URL_HASH SHA256=4933becfd3603b29158a5d04138139582836ef2bc17beb6c39dccda9cb0d32e7
    SOURCE_SUBDIR no-cmake-build)
# The 9.2 sources, for the integration test that builds a project on them. Nothing builds them here.
FetchContent_Declare(lvgl92
    URL https://github.com/lvgl/lvgl/archive/refs/tags/v9.2.2.tar.gz
    URL_HASH SHA256=129b4e00e06639fa79d7e8a6cab3c1ecce2445b1a246652ccd34f22e7b17ad6f
    SOURCE_SUBDIR no-cmake-build)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest json lvgl lvgl92)

file(GLOB_RECURSE LVGL_SOURCES CONFIGURE_DEPENDS ${lvgl_SOURCE_DIR}/src/*.c)
add_library(lvgl STATIC ${LVGL_SOURCES})
target_include_directories(lvgl SYSTEM PUBLIC ${lvgl_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/lvgl)
target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE LV_KCONFIG_IGNORE)

get_filename_component(RUNTIME_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../runtime ABSOLUTE)

# A new runtime source or test file is picked up by dropping it in place.
# main() lives in host/main.cpp, which the suite replaces with gtest_main, and the
# sound card is SDL's, which the suite does without: a stand-in takes its place.
file(GLOB_RECURSE RUNTIME_SOURCES CONFIGURE_DEPENDS ${RUNTIME_DIR}/src/*.cpp)
list(FILTER RUNTIME_SOURCES EXCLUDE REGEX "/src/host/(main|sdl_audio)\\.cpp$")
list(APPEND RUNTIME_SOURCES ${RUNTIME_DIR}/replay/no_sdl_audio.cpp)
# The window process's socket server has no SDL in it, so the suite builds it.
# Nor do its layout and buttons held.
list(APPEND RUNTIME_SOURCES ${RUNTIME_DIR}/window/link.cpp ${RUNTIME_DIR}/window/layout.cpp
     ${RUNTIME_DIR}/window/pad.cpp)
file(GLOB TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*_test.cpp)

# The runtime is compiled once and shared by the tests and the restart helper.
# Firmware gets these from sdkconfig.h; the suite has none, so it says so here.
add_library(runtime_objs OBJECT ${RUNTIME_SOURCES})
target_include_directories(runtime_objs PUBLIC ${RUNTIME_DIR}/include ${RUNTIME_DIR}/src ${RUNTIME_DIR})
target_compile_definitions(runtime_objs PUBLIC CONFIG_FREERTOS_HZ=1000
                           CONFIG_ESP_TASK_WDT_INIT=1 CONFIG_ESP_TASK_WDT_TIMEOUT_S=5)
# The crash report walks the stack by frame pointer, which GCC drops when optimising.
if(NOT APPLE)
  target_compile_options(runtime_objs PUBLIC -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer)
endif()
find_package(CURL REQUIRED)
target_link_libraries(runtime_objs PUBLIC nlohmann_json::nlohmann_json lvgl CURL::libcurl)

# Restarting re-executes the binary, so the test needs one it can afford to lose.
add_executable(restart_helper helpers/restart_helper.cpp)
target_link_libraries(restart_helper PRIVATE runtime_objs)

# The serial pump swaps the process's own fds, so its tests run it in another process.
add_executable(serial_helper helpers/serial_helper.cpp)
target_link_libraries(serial_helper PRIVATE runtime_objs)

# So does the virtual serial port, which restarts and plays both ends of its terminal.
add_executable(port_helper helpers/port_helper.cpp)
target_link_libraries(port_helper PRIVATE runtime_objs)

# And a crash takes its process with it.
add_executable(crash_helper helpers/crash_helper.cpp)
target_link_libraries(crash_helper PRIVATE runtime_objs)

add_executable(runtime_tests ${TEST_SOURCES} from_c.c)
target_link_libraries(runtime_tests PRIVATE runtime_objs GTest::gtest_main)
target_compile_definitions(runtime_tests PRIVATE RESTART_HELPER="$<TARGET_FILE:restart_helper>"
                           SERIAL_HELPER="$<TARGET_FILE:serial_helper>"
                           PORT_HELPER="$<TARGET_FILE:port_helper>"
                           CRASH_HELPER="$<TARGET_FILE:crash_helper>")
add_dependencies(runtime_tests restart_helper serial_helper port_helper crash_helper)

enable_testing()
include(GoogleTest)
gtest_discover_tests(runtime_tests PROPERTIES TIMEOUT 60)
