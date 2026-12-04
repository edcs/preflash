# Stands in for ESP-IDF's project.cmake, so that a project's own CMake builds
# natively when IDF_PATH points here. It reads the project and writes only to the
# build folder: sdkconfig and managed_components/ must already be in place, unless Preflash
# points PREFLASH_SDKCONFIG or PREFLASH_MANAGED_COMPONENTS somewhere else.

get_filename_component(PREFLASH_RUNTIME_DIR "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(PREFLASH_GEN_LV_CONFIG "${CMAKE_CURRENT_LIST_DIR}/../gen_lv_config.py")
include("${CMAKE_CURRENT_LIST_DIR}/replaced.cmake")

set(ESP_PLATFORM 1)

function(preflash_stop_stale_project problem)
  message(FATAL_ERROR "${problem}\nrun idf.py reconfigure once with ESP-IDF, then try again.")
endfunction()

# Rewriting a file with the same content would rebuild everything that uses it.
function(preflash_write_if_changed path content)
  set(existing "")
  if(EXISTS "${path}")
    file(READ "${path}" existing)
  endif()
  if(NOT existing STREQUAL content)
    file(WRITE "${path}" "${content}")
  endif()
endfunction()

# Writes sdkconfig.h and, as ESP-IDF does, gives components each option as a
# CMake variable. A macro, so those variables land in the directory's scope.
macro(preflash_load_sdkconfig config_dir)
  set(preflash_sdkconfig "${CMAKE_SOURCE_DIR}/sdkconfig")
  if(NOT "$ENV{PREFLASH_SDKCONFIG}" STREQUAL "")
    set(preflash_sdkconfig "$ENV{PREFLASH_SDKCONFIG}")
  endif()
  if(NOT EXISTS "${preflash_sdkconfig}")
    preflash_stop_stale_project("No sdkconfig in ${CMAKE_SOURCE_DIR}.")
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${preflash_sdkconfig}")

  # A list of lines would split a value at each ; and trip over a [ or ], so the
  # three are swapped for control characters while the file is cut into lines.
  string(ASCII 1 preflash_semicolon)
  string(ASCII 2 preflash_open)
  string(ASCII 3 preflash_close)
  file(READ "${preflash_sdkconfig}" preflash_text)
  string(REPLACE ";" "${preflash_semicolon}" preflash_text "${preflash_text}")
  string(REPLACE "[" "${preflash_open}" preflash_text "${preflash_text}")
  string(REPLACE "]" "${preflash_close}" preflash_text "${preflash_text}")
  string(REPLACE "\r" "" preflash_text "${preflash_text}")
  string(REPLACE "\n" ";" preflash_options "${preflash_text}")
  set(preflash_header "#pragma once\n")
  set(preflash_mentioned "")
  foreach(preflash_option IN LISTS preflash_options)
    if(preflash_option MATCHES "^# (CONFIG_[A-Za-z0-9_]+) is not set")
      list(APPEND preflash_mentioned "${CMAKE_MATCH_1}")
      continue()
    endif()
    if(NOT preflash_option MATCHES "^CONFIG_[A-Za-z0-9_]+=")
      continue()
    endif()
    string(REGEX MATCH "^(CONFIG_[A-Za-z0-9_]+)=(.*)$" _ "${preflash_option}")
    set(preflash_key "${CMAKE_MATCH_1}")
    set(preflash_value "${CMAKE_MATCH_2}")
    list(APPEND preflash_mentioned "${preflash_key}")
    string(REPLACE "${preflash_semicolon}" ";" preflash_value "${preflash_value}")
    string(REPLACE "${preflash_open}" "[" preflash_value "${preflash_value}")
    string(REPLACE "${preflash_close}" "]" preflash_value "${preflash_value}")
    if(preflash_value STREQUAL "n")
      continue()
    endif()
    if(preflash_value STREQUAL "y")
      string(APPEND preflash_header "#define ${preflash_key} 1\n")
    else()
      string(APPEND preflash_header "#define ${preflash_key} ${preflash_value}\n")
    endif()
    string(REGEX REPLACE "^\"(.*)\"$" "\\1" ${preflash_key} "${preflash_value}")
  endforeach()
  # ESP-IDF's own defaults, from the Kconfig files of the components Preflash carries, for an
  # sdkconfig that doesn't mention them. menuconfig writes every option, so a project's
  # sdkconfig usually has them all.
  foreach(preflash_default IN ITEMS
      HTTPD_MAX_REQ_HDR_LEN=512 HTTPD_MAX_URI_LEN=512 HTTPD_ERR_RESP_NO_DELAY=y
      HTTPD_PURGE_BUF_LEN=32 HTTPD_LOG_PURGE_DATA=n HTTPD_WS_SUPPORT=n
      HTTPD_QUEUE_WORK_BLOCKING=n HTTPD_SERVER_EVENT_POST_TIMEOUT=2000
      LWIP_IPV4=y LWIP_IPV6=y LWIP_NETIF_LOOPBACK=y LWIP_MAX_SOCKETS=10 MBEDTLS_SHA1_C=y)
    string(REGEX MATCH "^([A-Z0-9_]+)=(.*)$" _ "${preflash_default}")
    set(preflash_key "CONFIG_${CMAKE_MATCH_1}")
    set(preflash_value "${CMAKE_MATCH_2}")
    if(preflash_key IN_LIST preflash_mentioned OR preflash_value STREQUAL "n")
      continue()
    endif()
    if(preflash_value STREQUAL "y")
      string(APPEND preflash_header "#define ${preflash_key} 1\n")
    else()
      string(APPEND preflash_header "#define ${preflash_key} ${preflash_value}\n")
    endif()
    set(${preflash_key} "${preflash_value}")
  endforeach()
  preflash_write_if_changed("${config_dir}/sdkconfig.h" "${preflash_header}")
endmacro()

# True when the manifest lists something the component manager would download,
# which leaves out the idf version and dependencies on local folders.
function(preflash_manifest_downloads manifest out)
  set(${out} FALSE PARENT_SCOPE)
  if(NOT EXISTS "${manifest}")
    return()
  endif()

  file(STRINGS "${manifest}" lines)
  set(in_dependencies FALSE)
  set(indent "")
  set(pending "")
  foreach(line IN LISTS lines)
    if(line MATCHES "^dependencies:")
      set(in_dependencies TRUE)
      continue()
    elseif(line MATCHES "^[^ #]")
      set(in_dependencies FALSE)
    endif()
    if(NOT in_dependencies)
      continue()
    endif()

    if(line MATCHES "^( +)[\"']?([^ #:\"']+)[\"']?:")
      set(key_indent "${CMAKE_MATCH_1}")
      set(key "${CMAKE_MATCH_2}")
      if(NOT indent)
        set(indent "${key_indent}")
      endif()
      if(key_indent STREQUAL indent)
        if(pending)
          set(${out} TRUE PARENT_SCOPE)
          return()
        endif()
        set(pending "${key}")
        # The flow form, name: { path: ../thing }, keeps its path on this line.
        if(key STREQUAL "idf" OR line MATCHES "^ +[^:]+: *\\{(.*[ ,])?[\"']?path[\"']?:")
          set(pending "")
        endif()
      endif()
    endif()
    # Only a key of the dependency itself, so text that contains "path:" or a key
    # such as override_path doesn't count.
    if(line MATCHES "^( +)[\"']?path[\"']?:")
      string(LENGTH "${CMAKE_MATCH_1}" path_indent)
      string(LENGTH "${indent}" dependency_indent)
      if(path_indent GREATER dependency_indent)
        set(pending "")
      endif()
    endif()
  endforeach()

  if(pending)
    set(${out} TRUE PARENT_SCOPE)
  endif()
endfunction()

function(preflash_check_managed_components component_dirs managed_dir)
  if(IS_DIRECTORY "${managed_dir}")
    return()
  endif()
  foreach(dir IN LISTS component_dirs)
    preflash_manifest_downloads("${dir}/idf_component.yml" downloads)
    if(downloads)
      preflash_stop_stale_project(
        "${dir}/idf_component.yml lists dependencies, but ${CMAKE_SOURCE_DIR} has no managed_components folder.")
    endif()
  endforeach()
endfunction()

# Adds a folder that is a component, or else each component directly inside it.
function(preflash_collect_components dir out)
  set(found "${${out}}")
  if(EXISTS "${dir}/CMakeLists.txt")
    list(APPEND found "${dir}")
  else()
    file(GLOB children "${dir}/*")
    foreach(child IN LISTS children)
      if(EXISTS "${child}/CMakeLists.txt")
        list(APPEND found "${child}")
      endif()
    endforeach()
  endif()
  set(${out} "${found}" PARENT_SCOPE)
endfunction()

function(preflash_is_replaced name out)
  set(${out} FALSE PARENT_SCOPE)
  foreach(pattern IN LISTS PREFLASH_REPLACED_COMPONENTS)
    string(REPLACE "*" ".*" regex "${pattern}")
    if(name MATCHES "^${regex}$")
      set(${out} TRUE PARENT_SCOPE)
      return()
    endif()
  endforeach()
endfunction()

# bootloader_components/ stays out, as those run before the app on real hardware
# and ESP-IDF builds them apart from it. The first folder with a name wins.
function(preflash_find_project_components out)
  set(dirs "")
  foreach(entry IN LISTS EXTRA_COMPONENT_DIRS)
    get_filename_component(entry "${entry}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    if(NOT EXISTS "${entry}")
      message(FATAL_ERROR "Folder in EXTRA_COMPONENT_DIRS doesn't exist: ${entry}")
    endif()
    preflash_collect_components("${entry}" dirs)
  endforeach()
  foreach(entry IN ITEMS main components)
    if(EXISTS "${CMAKE_SOURCE_DIR}/${entry}")
      preflash_collect_components("${CMAKE_SOURCE_DIR}/${entry}" dirs)
    endif()
  endforeach()
  set(managed_dir "${CMAKE_SOURCE_DIR}/managed_components")
  if(NOT "$ENV{PREFLASH_MANAGED_COMPONENTS}" STREQUAL "")
    set(managed_dir "$ENV{PREFLASH_MANAGED_COMPONENTS}")
  endif()
  preflash_check_managed_components("${dirs}" "${managed_dir}")
  if(EXISTS "${managed_dir}")
    preflash_collect_components("${managed_dir}" dirs)
  endif()

  set(names "")
  set(kept "")
  foreach(dir IN LISTS dirs)
    get_filename_component(name "${dir}" NAME)
    preflash_is_replaced("${name}" replaced)
    if(NOT replaced AND NOT name IN_LIST names)
      list(APPEND names "${name}")
      list(APPEND kept "${dir}")
    endif()
  endforeach()
  set(${out} "${kept}" PARENT_SCOPE)
endfunction()

# The file holds an .incbin, not the bytes, so that large assets stay cheap. The
# literal symbol names match the declarations ESP-IDF's docs tell firmware to use.
function(preflash_embed_file file text out)
  get_filename_component(path "${file}" ABSOLUTE BASE_DIR "${COMPONENT_DIR}")
  get_filename_component(filename "${path}" NAME)
  preflash_embed_as("${path}" "${filename}" "${text}" generated)
  set(${out} "${generated}" PARENT_SCOPE)
endfunction()

# The symbols take their name from symbol_source, a file name, as ESP-IDF's do.
function(preflash_embed_as path symbol_source text out)
  string(MAKE_C_IDENTIFIER "${symbol_source}" name)

  set(terminator "")
  if(text)
    set(terminator "    \".byte 0\\n\"\n")
  endif()

  # The last byte keeps the end label inside the section, and on macOS .alt_entry
  # stops the linker from treating it as a separate block it could move.
  set(generated "${CMAKE_CURRENT_BINARY_DIR}/embed/${name}.c")
  if(APPLE)
    set(section "__TEXT,__const")
    set(alt_entry "    \".alt_entry _binary_${name}_end\\n\"\n")
  else()
    set(section ".rodata")
    set(alt_entry "")
  endif()
  string(CONCAT source
    "__asm__(\n"
    "    \".section ${section}\\n\"\n"
    "    \".p2align 4\\n\"\n"
    "    \".globl _binary_${name}_start\\n\"\n"
    "    \"_binary_${name}_start:\\n\"\n"
    "    \".incbin \\\"${path}\\\"\\n\"\n"
    "${terminator}"
    "    \".globl _binary_${name}_end\\n\"\n"
    "${alt_entry}"
    "    \"_binary_${name}_end:\\n\"\n"
    "    \".byte 0\\n\");\n")
  preflash_write_if_changed("${generated}" "${source}")
  set_property(SOURCE "${generated}" APPEND PROPERTY OBJECT_DEPENDS "${path}")
  set(${out} "${generated}" PARENT_SCOPE)
endfunction()

# ESP-IDF's way to embed a file in a component after registering it. The path is relative to
# the CMakeLists.txt that calls it, and RENAME_TO names the symbols in place of the file.
function(target_add_binary_data target embed_file embed_type)
  cmake_parse_arguments(arg "" "RENAME_TO" "DEPENDS" ${ARGN})
  get_filename_component(path "${embed_file}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
  get_filename_component(symbol_source "${path}" NAME)
  if(arg_RENAME_TO)
    set(symbol_source "${arg_RENAME_TO}")
  endif()
  if(embed_type STREQUAL "TEXT")
    set(text TRUE)
  elseif(embed_type STREQUAL "BINARY")
    set(text FALSE)
  else()
    message(FATAL_ERROR "target_add_binary_data: the type is BINARY or TEXT, not ${embed_type}")
  endif()
  get_target_property(type ${target} TYPE)
  if(type STREQUAL "INTERFACE_LIBRARY")
    message(FATAL_ERROR "target_add_binary_data: ${target} has no sources to embed ${embed_file} beside")
  endif()
  preflash_embed_as("${path}" "${symbol_source}" "${text}" generated)
  if(arg_DEPENDS)
    set_property(SOURCE "${generated}" APPEND PROPERTY OBJECT_DEPENDS ${arg_DEPENDS})
  endif()
  target_sources(${target} PRIVATE "${generated}")
endfunction()

function(preflash_component_sources out)
  set(sources "")
  if(arg_SRCS)
    foreach(src IN LISTS arg_SRCS)
      get_filename_component(src "${src}" ABSOLUTE BASE_DIR "${COMPONENT_DIR}")
      list(APPEND sources "${src}")
    endforeach()
  else()
    foreach(dir IN LISTS arg_SRC_DIRS)
      get_filename_component(dir "${dir}" ABSOLUTE BASE_DIR "${COMPONENT_DIR}")
      if(NOT IS_DIRECTORY "${dir}")
        message(FATAL_ERROR "SRC_DIRS entry doesn't exist: ${dir}")
      endif()
      file(GLOB found CONFIGURE_DEPENDS "${dir}/*.c" "${dir}/*.cpp" "${dir}/*.S")
      list(APPEND sources ${found})
    endforeach()
    foreach(src IN LISTS arg_EXCLUDE_SRCS)
      get_filename_component(src "${src}" ABSOLUTE BASE_DIR "${COMPONENT_DIR}")
      list(REMOVE_ITEM sources "${src}")
    endforeach()
  endif()

  foreach(file IN LISTS arg_EMBED_FILES)
    preflash_embed_file("${file}" FALSE generated)
    list(APPEND sources "${generated}")
  endforeach()
  foreach(file IN LISTS arg_EMBED_TXTFILES)
    preflash_embed_file("${file}" TRUE generated)
    list(APPEND sources "${generated}")
  endforeach()

  list(REMOVE_DUPLICATES sources)
  set(${out} "${sources}" PARENT_SCOPE)
endfunction()

# Accepts all of ESP-IDF's arguments, so none of them spills into the list before
# it. REQUIRES and PRIV_REQUIRES have no effect because every component sees every
# include folder; linker fragments, Kconfig files and target lists mean nothing on
# the host.
function(idf_component_register)
  cmake_parse_arguments(arg
    "WHOLE_ARCHIVE"
    "KCONFIG;KCONFIG_PROJBUILD"
    "SRCS;SRC_DIRS;EXCLUDE_SRCS;INCLUDE_DIRS;PRIV_INCLUDE_DIRS;LDFRAGMENTS;REQUIRES;PRIV_REQUIRES;REQUIRED_IDF_TARGETS;EMBED_FILES;EMBED_TXTFILES"
    ${ARGN})

  # ESP-IDF prefixes the target as well. A bare folder name such as test, all or
  # install is one CMake reserves for itself.
  set(lib "__idf_${COMPONENT_NAME}")
  set(includes "")
  foreach(dir IN LISTS arg_INCLUDE_DIRS)
    get_filename_component(dir "${dir}" ABSOLUTE BASE_DIR "${COMPONENT_DIR}")
    list(APPEND includes "${dir}")
  endforeach()
  set_property(GLOBAL APPEND PROPERTY PREFLASH_PROJECT_INCLUDES "${includes}")

  preflash_component_sources(sources)
  if(sources)
    add_library(${lib} STATIC ${sources})
    target_include_directories(${lib} PRIVATE ${includes} ${arg_PRIV_INCLUDE_DIRS})
  else()
    add_library(${lib} INTERFACE)
  endif()
  # As ESP-IDF names it, for components that link to another by its alias.
  add_library(idf::${COMPONENT_NAME} ALIAS ${lib})
  set_property(GLOBAL APPEND PROPERTY PREFLASH_COMPONENT_LIBS "${lib}")
  set_property(GLOBAL PROPERTY "PREFLASH_COMPONENT_${COMPONENT_NAME}_INCLUDE_DIRS" "${includes}")

  set(COMPONENT_LIB "${lib}" PARENT_SCOPE)
  set(COMPONENT_TARGET "${lib}" PARENT_SCOPE)
endfunction()

# Answers for the project's components, which preflash_add_components lists before adding
# any, so one component can ask about another added after it. A managed component answers to
# its short name too, as espressif__cmake_utilities does to cmake_utilities. ESP-IDF's own
# components aren't built here, so asking about one stops the build rather than mislead it.
function(idf_component_get_property var component property)
  get_property(names GLOBAL PROPERTY PREFLASH_COMPONENT_NAMES)
  set(name "")
  if(component IN_LIST names)
    set(name "${component}")
  else()
    foreach(candidate IN LISTS names)
      if(candidate MATCHES "__${component}$")
        set(name "${candidate}")
        break()
      endif()
    endforeach()
  endif()
  if(name STREQUAL "")
    message(FATAL_ERROR "idf_component_get_property: ${component} isn't one of the project's "
                        "components, and Preflash doesn't build ESP-IDF's own")
  endif()
  if(property STREQUAL "COMPONENT_LIB")
    set(value "__idf_${name}")
  elseif(property STREQUAL "COMPONENT_NAME")
    set(value "${name}")
  elseif(property STREQUAL "COMPONENT_ALIAS")
    set(value "idf::${name}")
  elseif(property STREQUAL "COMPONENT_DIR")
    get_property(value GLOBAL PROPERTY "PREFLASH_COMPONENT_${name}_DIR")
  elseif(property STREQUAL "INCLUDE_DIRS")
    get_property(value GLOBAL PROPERTY "PREFLASH_COMPONENT_${name}_INCLUDE_DIRS")
  else()
    message(FATAL_ERROR "idf_component_get_property: Preflash doesn't know ${property}")
  endif()
  set(${var} "${value}" PARENT_SCOPE)
endfunction()

# Built from its sources because its own CMakeLists.txt expects the real ESP-IDF
# build. The project's LV_OS_FREERTOS becomes pthreads, as the host has no FreeRTOS.
function(preflash_add_lvgl dir config_dir)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${PREFLASH_GEN_LV_CONFIG}"
            "${preflash_sdkconfig}" "${config_dir}/preflash_lv_config.h"
            "$ENV{PREFLASH_SANITIZE}"
    RESULT_VARIABLE result)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "Couldn't write the LVGL config from sdkconfig: ${result}")
  endif()

  # The runtime's LVGL port compiles against these headers, so it needs them to be there.
  if(EXISTS "${dir}/lvgl.h")
    set_property(GLOBAL PROPERTY PREFLASH_HAS_LVGL TRUE)
  endif()

  set(COMPONENT_NAME lvgl__lvgl)
  set(COMPONENT_DIR "${dir}")
  file(GLOB_RECURSE sources CONFIGURE_DEPENDS "${dir}/src/*.c")
  set(includes "${dir}" "${dir}/src" "${dir}/..")
  idf_component_register(SRCS ${sources} INCLUDE_DIRS ${includes})
  # The runtime's LVGL port needs these, and no other component's folders.
  set_property(GLOBAL PROPERTY PREFLASH_LVGL_INCLUDES "${includes}")
endfunction()

# ESP-IDF's json component, which is cJSON. ESP-IDF builds it for every project and a main
# with no REQUIRES sees it, so it is always added; the download is cached after the first.
function(preflash_add_json)
  include("${PREFLASH_RUNTIME_DIR}/cache.cmake")
  include(FetchContent)
  if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
    set(extract_timestamp DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  endif()
  # The folder named in SOURCE_SUBDIR doesn't exist, so cJSON's own build stays out of it.
  FetchContent_Declare(preflash_cjson
      URL https://github.com/DaveGamble/cJSON/archive/refs/tags/v1.7.18.tar.gz
      URL_HASH SHA256=3aa806844a03442c00769b83e99970be70fbef03735ff898f4811dd03b9f5ee5
      DOWNLOAD_DIR "${preflash_cache}"
      ${extract_timestamp}
      SOURCE_SUBDIR no-cmake-build)
  FetchContent_MakeAvailable(preflash_cjson)

  set(COMPONENT_NAME json)
  set(COMPONENT_DIR "${preflash_cjson_SOURCE_DIR}")
  set_property(GLOBAL APPEND PROPERTY PREFLASH_COMPONENT_NAMES json)
  set_property(GLOBAL PROPERTY PREFLASH_COMPONENT_json_DIR "${COMPONENT_DIR}")
  idf_component_register(SRCS cJSON.c cJSON_Utils.c INCLUDE_DIRS .)
  # ESP-IDF links it as a plain archive, so a project that carries its own cJSON under
  # another component's name keeps its copy instead of meeting duplicate symbols.
  set_property(GLOBAL APPEND PROPERTY PREFLASH_PLAIN_ARCHIVE_LIBS "${COMPONENT_LIB}")
endfunction()

# A component of ESP-IDF's own that Preflash carries unmodified, in runtime/idf/components, and
# adds to every build as ESP-IDF does. Its sources get Preflash's lwIP sockets whatever they
# include, and a plain archive, so a project that never calls it doesn't link it.
function(preflash_add_carried_component name)
  set(COMPONENT_NAME "${name}")
  set(COMPONENT_DIR "${PREFLASH_RUNTIME_DIR}/idf/components/${name}")
  # Its CMakeLists.txt picks the device's port by this, not ESP-IDF's Linux one.
  set(IDF_TARGET esp32s3)
  set_property(GLOBAL APPEND PROPERTY PREFLASH_COMPONENT_NAMES "${name}")
  set_property(GLOBAL PROPERTY "PREFLASH_COMPONENT_${name}_DIR" "${COMPONENT_DIR}")
  add_subdirectory("${COMPONENT_DIR}" "${CMAKE_BINARY_DIR}/components/${name}")
  # ESP-IDF's code, so its warnings aren't the project's to see.
  target_compile_options(__idf_${name} PRIVATE "SHELL:-include lwip/sockets.h" -w)
  set_property(GLOBAL APPEND PROPERTY PREFLASH_PLAIN_ARCHIVE_LIBS "__idf_${name}")
endfunction()

function(preflash_add_components config_dir)
  preflash_find_project_components(component_dirs)
  foreach(dir IN LISTS component_dirs)
    get_filename_component(name "${dir}" NAME)
    set_property(GLOBAL APPEND PROPERTY PREFLASH_COMPONENT_NAMES "${name}")
    set_property(GLOBAL PROPERTY "PREFLASH_COMPONENT_${name}_DIR" "${dir}")
  endforeach()
  set(has_json FALSE)
  set(names "")
  foreach(dir IN LISTS component_dirs)
    get_filename_component(COMPONENT_NAME "${dir}" NAME)
    list(APPEND names "${COMPONENT_NAME}")
    if(COMPONENT_NAME STREQUAL "json")
      set(has_json TRUE)
    endif()
    set(COMPONENT_DIR "${dir}")
    if(COMPONENT_NAME STREQUAL "lvgl__lvgl")
      preflash_add_lvgl("${dir}" "${config_dir}")
    else()
      add_subdirectory("${dir}" "${CMAKE_BINARY_DIR}/components/${COMPONENT_NAME}")
    endif()
  endforeach()
  if(NOT has_json)
    preflash_add_json()
  endif()
  # A project's own component of the same name stands in for ESP-IDF's, as in ESP-IDF.
  foreach(name IN ITEMS http_parser esp_http_server)
    if(NOT name IN_LIST names)
      preflash_add_carried_component(${name})
    endif()
  endforeach()
  # ESP-IDF links a component's REQUIRES after it; plain archives need that order here too.
  if(TARGET __idf_esp_http_server AND TARGET __idf_http_parser)
    get_target_property(type __idf_esp_http_server TYPE)
    if(NOT type STREQUAL "INTERFACE_LIBRARY")
      target_link_libraries(__idf_esp_http_server PUBLIC __idf_http_parser)
    endif()
  endif()
endfunction()

# The version esp_app_get_description reports, found as ESP-IDF finds it: PROJECT_VER, or else
# the first line of version.txt. Git history is left out, because it changes with every commit.
function(preflash_set_app_version)
  set(version "${PROJECT_VER}")
  if(NOT version AND EXISTS "${CMAKE_SOURCE_DIR}/version.txt")
    file(STRINGS "${CMAKE_SOURCE_DIR}/version.txt" version LIMIT_COUNT 1)
    string(STRIP "${version}" version)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/version.txt")
  endif()
  if(version)
    target_compile_definitions(preflash_runtime PRIVATE "PREFLASH_APP_VERSION=\"${version}\"")
  endif()
endfunction()

# Runs once every component exists, because a component can include headers from
# one that the scan reaches after it.
function(preflash_link_app config_dir)
  get_property(includes GLOBAL PROPERTY PREFLASH_PROJECT_INCLUDES)
  get_property(libs GLOBAL PROPERTY PREFLASH_COMPONENT_LIBS)
  get_property(plain_libs GLOBAL PROPERTY PREFLASH_PLAIN_ARCHIVE_LIBS)
  list(APPEND includes "${PREFLASH_RUNTIME_DIR}/include" "${config_dir}")
  # The runtime sees its own headers, the config and LVGL's, never the project's. A project
  # header named like a system one, such as main/link.h, would otherwise stand in for it.
  get_property(lvgl_includes GLOBAL PROPERTY PREFLASH_LVGL_INCLUDES)
  set(runtime_includes "${PREFLASH_RUNTIME_DIR}/include" "${config_dir}" ${lvgl_includes})

  # PREFLASH lets firmware step around what the simulator doesn't have yet.
  set(definitions ESP_PLATFORM PREFLASH=1)
  if(TARGET __idf_lvgl__lvgl)
    list(APPEND definitions LV_CONF_INCLUDE_SIMPLE
         "LV_CONF_KCONFIG_EXTERNAL_INCLUDE=\"preflash_lv_config.h\"")
  endif()

  # A crash report needs the debug information, whatever build type the project asked for,
  # and every caller, which a tail call would leave off its stack.
  set(options -g -fno-optimize-sibling-calls)
  if(NOT CONFIG_COMPILER_OPTIMIZATION_ASSERTIONS_DISABLE)
    # CMake's release flags would turn off asserts that the firmware's build keeps.
    list(APPEND options -UNDEBUG)
  endif()

  # The target has its own name, so a component can be called app.
  add_executable(preflash_app $<TARGET_OBJECTS:preflash_runtime>)
  set_target_properties(preflash_app PROPERTIES
    OUTPUT_NAME app
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
  target_link_libraries(preflash_app PRIVATE preflash_runtime)

  # The crash report walks the stack by frame pointer, and GCC drops them when optimising.
  # A crash names its build by the GNU build ID, which not every distribution's GCC asks the
  # linker for, so it is asked for here. Apple's linker always writes a UUID.
  if(NOT APPLE)
    list(APPEND options -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer)
    target_link_options(preflash_app PRIVATE "LINKER:--build-id")
  endif()

  foreach(lib IN LISTS libs ITEMS preflash_runtime)
    get_target_property(type ${lib} TYPE)
    if(type STREQUAL "INTERFACE_LIBRARY")
      target_link_libraries(preflash_app PRIVATE ${lib})
      continue()
    endif()
    if(lib STREQUAL "preflash_runtime")
      target_include_directories(${lib} PRIVATE ${runtime_includes})
    else()
      target_include_directories(${lib} PRIVATE ${includes})
    endif()
    target_compile_definitions(${lib} PRIVATE ${definitions})
    target_compile_options(${lib} PRIVATE ${options})
    if(NOT lib STREQUAL "preflash_runtime")
      # ESP-IDF's libstdc++ headers bring in <algorithm> and libc++'s don't, so
      # firmware that compiles there can lean on it without saying so.
      target_compile_options(${lib} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include algorithm>")
      # Whole-archive, so that app_main and constructors survive. Linking the target
      # as well carries over whatever it links to itself.
      target_link_libraries(preflash_app PRIVATE ${lib})
      if(lib IN_LIST plain_libs)
        continue()
      endif()
      if(APPLE)
        target_link_options(preflash_app PRIVATE "LINKER:-force_load,$<TARGET_FILE:${lib}>")
      else()
        target_link_options(preflash_app PRIVATE
            "LINKER:--whole-archive,$<TARGET_FILE:${lib}>,--no-whole-archive")
      endif()
    endif()
  endforeach()
endfunction()

# Replaces CMake's project() as ESP-IDF's does, which is why a project's
# CMakeLists.txt needs nothing after this call to get its app.
macro(project name)
  # CXX_STANDARD 23 below is rejected by CMake older than 3.20, and projects may
  # declare a lower cmake_minimum_required, so stop here with a clear message.
  if(CMAKE_VERSION VERSION_LESS 3.20)
    message(FATAL_ERROR "Preflash needs CMake 3.20 or newer, found ${CMAKE_VERSION}")
  endif()
  set(PREFLASH_CONFIG_DIR "${CMAKE_BINARY_DIR}/config")
  preflash_load_sdkconfig("${PREFLASH_CONFIG_DIR}")

  # The same language levels as ESP-IDF, for code that relies on them.
  set(CMAKE_C_STANDARD 17)
  set(CMAKE_CXX_STANDARD 23)
  if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
  endif()

  _project(${name} C CXX ASM)

  # On everything, runtime included, so that a report crosses the two whole. The build folder
  # is the sanitizer's own: the Go side keeps these objects apart from plain ones.
  if(NOT "$ENV{PREFLASH_SANITIZE}" STREQUAL "")
    add_compile_options(
      "$<$<COMPILE_LANGUAGE:C,CXX>:-fsanitize=$ENV{PREFLASH_SANITIZE}>"
      "$<$<COMPILE_LANGUAGE:C,CXX>:-fno-omit-frame-pointer>")
    add_link_options("-fsanitize=$ENV{PREFLASH_SANITIZE}")
  endif()

  preflash_add_components("${PREFLASH_CONFIG_DIR}")
  add_subdirectory("${PREFLASH_RUNTIME_DIR}" "${CMAKE_BINARY_DIR}/preflash_runtime")
  preflash_set_app_version()
  preflash_link_app("${PREFLASH_CONFIG_DIR}")
endmacro()
