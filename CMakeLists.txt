# ---------------------------------------------------------------------------
# Cambios para el CMakeLists.txt de obs-plugintemplate (https://github.com/obsproject/obs-plugintemplate)
#
# 1) Copia la carpeta plugin/src/ de este proyecto sobre src/ de la plantilla
#    (y NO compiles el plugin-main.c original de la plantilla).
# 2) En su CMakeLists.txt, sustituye la línea
#        target_sources(${CMAKE_PROJECT_NAME} PRIVATE src/plugin-main.c)
#    por el bloque de abajo. Si tu versión de la plantilla ya añade src/plugin-support.c,
#    déjalo como está.
# ---------------------------------------------------------------------------

target_sources(${CMAKE_PROJECT_NAME} PRIVATE
  src/plugin-main.cpp
  src/video-decoder.cpp)

# FFmpeg: lo trae el paquete de dependencias de OBS que descarga la plantilla (.deps/).
find_path(PC_AVCODEC_INCLUDE_DIR libavcodec/avcodec.h REQUIRED)
find_library(PC_AVCODEC_LIB avcodec REQUIRED)
find_library(PC_AVUTIL_LIB avutil REQUIRED)

target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE ${PC_AVCODEC_INCLUDE_DIR})
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ${PC_AVCODEC_LIB} ${PC_AVUTIL_LIB})

if(WIN32)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ws2_32)
endif()

set_target_properties(${CMAKE_PROJECT_NAME} PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
