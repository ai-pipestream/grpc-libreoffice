cmake_minimum_required(VERSION 3.20)
project(grpc-libreoffice VERSION 0.5.0 LANGUAGES CXX)

include(CTest)

# C++23: served by GCC 15 on the ubuntu:26.04 build/runtime toolchain.
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(GRLIBRE_WERROR "Treat warnings in first-party code as errors" OFF)

add_library(grlibre_flags INTERFACE)
target_compile_options(grlibre_flags INTERFACE -Wall -Wextra -Wnon-virtual-dtor)
if(GRLIBRE_WERROR)
  target_compile_options(grlibre_flags INTERFACE -Werror -Wno-error=deprecated-declarations)
endif()

# LibreOfficeKit is header-only at build time; the worker dlopens the office
# core at runtime from GRLIBRE_LO_PATH.
set(GRLIBRE_LOK_INCLUDE_DIR "/usr/include" CACHE PATH
  "Directory containing the LibreOfficeKit/ header directory")
if(NOT EXISTS "${GRLIBRE_LOK_INCLUDE_DIR}/LibreOfficeKit/LibreOfficeKit.hxx")
  message(FATAL_ERROR "LibreOfficeKit headers not found under ${GRLIBRE_LOK_INCLUDE_DIR}; "
    "install libreofficekit-dev or set GRLIBRE_LOK_INCLUDE_DIR")
endif()

# Typed content extraction attaches to the in-process UNO model of the
# document LibreOfficeKit loaded, so the worker also builds against the
# LibreOffice SDK: URE headers, cppumaker-generated type headers, and the
# URE stub libraries.
set(GRLIBRE_LO_SDK_DIR "/usr/lib/libreoffice/sdk" CACHE PATH
  "LibreOffice SDK directory (cppumaker and linker stubs)")
set(GRLIBRE_LO_PROGRAM_DIR "/usr/lib/libreoffice/program" CACHE PATH
  "LibreOffice program directory (type databases and runtime URE libraries)")
set(GRLIBRE_URE_INCLUDE_DIRS
  "/usr/include/libreoffice;/usr/include/x86_64-linux-gnu/libreoffice" CACHE STRING
  "URE header directories from the LibreOffice SDK")
if(NOT EXISTS "${GRLIBRE_LO_SDK_DIR}/bin/cppumaker")
  message(FATAL_ERROR "cppumaker not found under ${GRLIBRE_LO_SDK_DIR}/bin; "
    "install libreoffice-dev or set GRLIBRE_LO_SDK_DIR")
endif()

set(UNO_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/uno_include")
set(UNO_STAMP "${UNO_INCLUDE_DIR}/.generated")
add_custom_command(
  OUTPUT "${UNO_STAMP}"
  COMMAND "${GRLIBRE_LO_SDK_DIR}/bin/cppumaker" -Gc "-O${UNO_INCLUDE_DIR}"
          "${GRLIBRE_LO_PROGRAM_DIR}/types.rdb"
          "${GRLIBRE_LO_PROGRAM_DIR}/types/offapi.rdb"
  COMMAND ${CMAKE_COMMAND} -E touch "${UNO_STAMP}"
  DEPENDS "${GRLIBRE_LO_PROGRAM_DIR}/types.rdb"
          "${GRLIBRE_LO_PROGRAM_DIR}/types/offapi.rdb"
  COMMENT "Generating UNO C++ type headers with cppumaker"
  VERBATIM)
add_custom_target(uno_headers DEPENDS "${UNO_STAMP}")

include(FetchContent)
set(gRPC_INSTALL OFF CACHE BOOL "" FORCE)
set(gRPC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(protobuf_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(protobuf_INSTALL OFF CACHE BOOL "" FORCE)
set(ABSL_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(grpc
  GIT_REPOSITORY https://github.com/grpc/grpc.git
  GIT_TAG v1.83.0
  GIT_SHALLOW TRUE
  GIT_SUBMODULES_RECURSE TRUE)
FetchContent_MakeAvailable(grpc)

# libwebp provides the WebP page-image encoding; PNG and JPEG come from the
# vendored stb writer. Built static, tools and extras off.
set(WEBP_BUILD_ANIM_UTILS OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_CWEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_DWEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_GIF2WEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_IMG2WEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_VWEBP OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_WEBPINFO OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_LIBWEBPMUX OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_WEBPMUX OFF CACHE BOOL "" FORCE)
set(WEBP_BUILD_EXTRAS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(libwebp
  GIT_REPOSITORY https://chromium.googlesource.com/webm/libwebp
  GIT_TAG v1.6.0
  GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(libwebp)

find_package(Threads REQUIRED)

# The PNG encoder deflates through the zlib gRPC already builds in module
# mode and links into the worker; zlib's CMake does not propagate its include
# dirs (gRPC carries the same workaround), so spell them out here. If the
# gRPC pin ever stops providing the target, fail at configure time rather
# than silently falling back to stb's weaker built-in compressor.
if(NOT TARGET zlibstatic)
  message(FATAL_ERROR "zlibstatic target not found; the PNG encoder requires "
    "gRPC's module-mode bundled zlib (gRPC_ZLIB_PROVIDER=module)")
endif()
set(GRLIBRE_ZLIB_INCLUDE_DIRS
  "${grpc_SOURCE_DIR}/third_party/zlib"
  "${grpc_BINARY_DIR}/third_party/zlib")

# tcmalloc's per-thread caches serve the server's concurrent streams and the
# worker's paint/encode pipeline better than glibc malloc under contention.
option(GRLIBRE_TCMALLOC "Link tcmalloc_minimal into the binaries" ON)
if(GRLIBRE_TCMALLOC)
  find_library(GRLIBRE_TCMALLOC_LIB tcmalloc_minimal)
  if(NOT GRLIBRE_TCMALLOC_LIB)
    message(FATAL_ERROR "tcmalloc_minimal not found; install libgoogle-perftools-dev "
      "or configure with -DGRLIBRE_TCMALLOC=OFF")
  endif()
endif()

set(GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/proto")
set(OFFICE_PROTO "${PROTO_DIR}/ai/pipestream/office/v1/office_service.proto")
set(DOCUMENT_PROTO "${PROTO_DIR}/ai/pipestream/document/v1/document.proto")
# Vendored verbatim from gRParse beside document.proto, which imports them for
# Document.analyses (the OpenNLP analyses; this service never fills them).
set(OPENNLP_PROTOS
  "${PROTO_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.proto"
  "${PROTO_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.proto")
add_custom_command(
  OUTPUT "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.pb.h"
         "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.grpc.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.grpc.pb.h"
         "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.cc"
         "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.h"
         "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.pb.cc"
         "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.pb.h"
         "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.pb.cc"
         "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.pb.h"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${GENERATED_DIR}"
  COMMAND $<TARGET_FILE:protoc>
  ARGS --proto_path=${PROTO_DIR}
       --proto_path=${protobuf_SOURCE_DIR}/src
       --cpp_out=${GENERATED_DIR}
       --grpc_out=${GENERATED_DIR}
       --plugin=protoc-gen-grpc=$<TARGET_FILE:grpc_cpp_plugin>
       ${OFFICE_PROTO} ${DOCUMENT_PROTO} ${OPENNLP_PROTOS}
  DEPENDS ${OFFICE_PROTO} ${DOCUMENT_PROTO} ${OPENNLP_PROTOS} protoc grpc_cpp_plugin
  VERBATIM)
add_library(office_proto
  "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/office/v1/office_service.grpc.pb.cc"
  "${GENERATED_DIR}/ai/pipestream/document/v1/document.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_document.pb.cc"
  "${GENERATED_DIR}/org/apache/opennlp/grpc/v1/opennlp_annotations.pb.cc")
target_include_directories(office_proto PUBLIC "${GENERATED_DIR}")
target_link_libraries(office_proto PUBLIC grpc++)

add_library(grlibre_core
  src/event_frame.cpp
  src/worker_runner.cpp
  src/render_service.cpp
  src/document_passwords.cpp
  src/cell_runs.cpp
  src/docling_map.cpp)
target_include_directories(grlibre_core PUBLIC src)
# The one version source: GetServiceInfo reports the project version.
target_compile_definitions(grlibre_core PUBLIC
  GRLIBRE_VERSION="${PROJECT_VERSION}")
target_link_libraries(grlibre_core
  PUBLIC office_proto Threads::Threads
  PRIVATE grlibre_flags)

add_executable(grlibre-server src/main.cpp)
target_link_libraries(grlibre-server PRIVATE grlibre_core grpc++_reflection grlibre_flags)
if(GRLIBRE_TCMALLOC)
  target_link_libraries(grlibre-server PRIVATE ${GRLIBRE_TCMALLOC_LIB})
endif()

add_executable(grlibre-worker
  src/worker_main.cpp
  src/lok_engine.cpp
  src/picture_prewarm.cpp
  src/uno_extract.cpp
  src/list_label.cpp
  src/table_grid.cpp
  src/symbol_font.cpp
  src/redaction_text.cpp
  src/shown_font.cpp
  src/symbol_repeats.cpp
  src/text_portions.cpp
  src/writer_characters.cpp
  src/png_encode.cpp
  src/gif_palette.cpp
  src/event_frame.cpp
  src/document_passwords.cpp)
add_dependencies(grlibre-worker uno_headers)
target_include_directories(grlibre-worker PRIVATE
  src
  "${GRLIBRE_LOK_INCLUDE_DIR}"
  "${GRLIBRE_LOK_INCLUDE_DIR}/LibreOfficeKit"
  "${UNO_INCLUDE_DIR}"
  ${GRLIBRE_URE_INCLUDE_DIRS}
  third_party/stb
  ${GRLIBRE_ZLIB_INCLUDE_DIRS})
# The UNO binary interface contract for gcc-family toolchains on Linux.
set_source_files_properties(src/uno_extract.cpp src/text_portions.cpp
  src/redaction_text.cpp src/shown_font.cpp src/symbol_repeats.cpp src/writer_characters.cpp src/list_label.cpp src/table_grid.cpp PROPERTIES
  COMPILE_DEFINITIONS "LINUX;UNX;CPPU_ENV=gcc3")
target_link_directories(grlibre-worker PRIVATE "${GRLIBRE_LO_SDK_DIR}/lib")
target_link_libraries(grlibre-worker PRIVATE office_proto zlibstatic webp
  uno_sal uno_cppu uno_cppuhelpergcc3
  ${CMAKE_DL_LIBS} Threads::Threads grlibre_flags)
# CMake links executables with -rdynamic, which would export the bundled
# zlib the encoder pulls in; the dlopen'd office core imports deflate* and
# would rebind onto gRPC's zlib fork instead of the system zlib it was
# built against. Keep the bundled copy private to this binary.
target_link_options(grlibre-worker PRIVATE "LINKER:--exclude-libs,libz.a")
# The URE runtime libraries live in the LibreOffice program directory, which
# is not on the default linker search path.
set_target_properties(grlibre-worker PROPERTIES
  BUILD_RPATH "${GRLIBRE_LO_PROGRAM_DIR}"
  INSTALL_RPATH "${GRLIBRE_LO_PROGRAM_DIR}")
if(GRLIBRE_TCMALLOC)
  target_link_libraries(grlibre-worker PRIVATE ${GRLIBRE_TCMALLOC_LIB})
endif()

if(BUILD_TESTING)
  set(GRLIBRE_TESTS event-frame-test png-encode-test gif-palette-test worker-runner-test
      worker-render-test render-service-test docling-map-test metafile-picture-test
      hidden-text-test list-label-test symbol-font-test nested-table-test inline-object-test)
  add_executable(event-frame-test tests/event_frame_test.cpp src/event_frame.cpp)
  target_include_directories(event-frame-test PRIVATE src)
  target_link_libraries(event-frame-test PRIVATE Threads::Threads grlibre_flags)

  add_executable(worker-runner-test tests/worker_runner_test.cpp)
  target_link_libraries(worker-runner-test PRIVATE grlibre_core grlibre_flags)

  add_executable(png-encode-test tests/png_encode_test.cpp src/png_encode.cpp)
  target_include_directories(png-encode-test PRIVATE src third_party/stb
    ${GRLIBRE_ZLIB_INCLUDE_DIRS})
  target_link_libraries(png-encode-test PRIVATE zlibstatic webp grlibre_flags)

  add_executable(gif-palette-test tests/gif_palette_test.cpp src/gif_palette.cpp)
  target_include_directories(gif-palette-test PRIVATE src)
  target_link_libraries(gif-palette-test PRIVATE grlibre_flags)

  add_executable(worker-render-test tests/worker_render_test.cpp)
  target_link_libraries(worker-render-test PRIVATE grlibre_core grlibre_flags)

  add_executable(metafile-picture-test tests/metafile_picture_test.cpp)
  target_link_libraries(metafile-picture-test PRIVATE grlibre_core grlibre_flags)

  add_executable(hidden-text-test tests/hidden_text_test.cpp)
  target_link_libraries(hidden-text-test PRIVATE grlibre_core grlibre_flags)

  add_executable(inline-object-test tests/inline_object_test.cpp)
  target_link_libraries(inline-object-test PRIVATE grlibre_core grlibre_flags)

  add_executable(nested-table-test tests/nested_table_test.cpp)
  target_link_libraries(nested-table-test PRIVATE grlibre_core grlibre_flags)

  add_executable(list-label-test tests/list_label_test.cpp)
  target_link_libraries(list-label-test PRIVATE grlibre_core grlibre_flags)

  add_executable(symbol-font-test tests/symbol_font_test.cpp src/symbol_font.cpp)
  target_include_directories(symbol-font-test PRIVATE src)
  target_link_libraries(symbol-font-test PRIVATE grlibre_flags)

  add_executable(render-service-test tests/render_service_test.cpp)
  target_link_libraries(render-service-test PRIVATE grlibre_core grlibre_flags)

  add_executable(docling-map-test tests/docling_map_test.cpp)
  target_link_libraries(docling-map-test PRIVATE grlibre_core grlibre_flags)

  foreach(test_name ${GRLIBRE_TESTS})
    add_test(NAME ${test_name} COMMAND ${test_name})
  endforeach()
  set_tests_properties(worker-render-test render-service-test metafile-picture-test hidden-text-test list-label-test nested-table-test inline-object-test PROPERTIES
    ENVIRONMENT "GRLIBRE_WORKER=$<TARGET_FILE:grlibre-worker>;GRLIBRE_SERVER=$<TARGET_FILE:grlibre-server>"
    SKIP_RETURN_CODE 77)
endif()
