cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" OFF)
option(ENABLE_QT "Use Qt functionality" OFF)

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

if(ENABLE_FRONTEND_API)
  find_package(obs-frontend-api REQUIRED)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::obs-frontend-api)
endif()

if(ENABLE_QT)
  find_package(Qt6 COMPONENTS Widgets Core)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Qt6::Core Qt6::Widgets)
  target_compile_options(
    ${CMAKE_PROJECT_NAME}
    PRIVATE $<$<C_COMPILER_ID:Clang,AppleClang>:-Wno-quoted-include-in-framework-header -Wno-comma>
  )
  set_target_properties(
    ${CMAKE_PROJECT_NAME}
    PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON
  )
endif()

# --- PhoneCam ---------------------------------------------------------------
target_sources(
  ${CMAKE_PROJECT_NAME}
  PRIVATE src/plugin-main.cpp src/video-decoder.cpp src/decode-worker.cpp
)

# FFmpeg: viene en el paquete de dependencias de OBS que descarga la plantilla (.deps/).
find_path(PC_AVCODEC_INCLUDE_DIR libavcodec/avcodec.h REQUIRED)
find_library(PC_AVCODEC_LIB avcodec REQUIRED)
find_library(PC_AVUTIL_LIB avutil REQUIRED)

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE ${PC_AVCODEC_INCLUDE_DIR})
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ${PC_AVCODEC_LIB} ${PC_AVUTIL_LIB})

if(WIN32)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ws2_32)

  # El plugin lleva SU PROPIA copia de FFmpeg junto al .dll. Así no depende de la versión de
  # FFmpeg que traiga cada OBS (error 126 "falta una librería" al actualizar OBS).
  get_filename_component(_pc_lib_dir "${PC_AVCODEC_LIB}" DIRECTORY)
  get_filename_component(_pc_deps_root "${_pc_lib_dir}" DIRECTORY)
  file(
    GLOB PC_BUNDLED_DLLS
    "${_pc_deps_root}/bin/avcodec-*.dll"
    "${_pc_deps_root}/bin/avutil-*.dll"
    "${_pc_deps_root}/bin/swresample-*.dll"
    "${_pc_deps_root}/bin/libx264-*.dll"
    "${_pc_deps_root}/bin/zlib.dll"
  )
  list(LENGTH PC_BUNDLED_DLLS _pc_dll_count)
  if(_pc_dll_count LESS 5)
    message(FATAL_ERROR "Faltan DLL de FFmpeg para empaquetar (${_pc_dll_count}/5) en ${_pc_deps_root}/bin")
  endif()
  install(FILES ${PC_BUNDLED_DLLS} DESTINATION "${CMAKE_PROJECT_NAME}/bin/64bit")
endif()

set_target_properties(
  ${CMAKE_PROJECT_NAME}
  PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON
)


set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})
