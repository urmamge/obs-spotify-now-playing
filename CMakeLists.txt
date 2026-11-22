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

if(WIN32)
  # Windows media sessions (WinRT) + GDI+
  target_sources(${CMAKE_PROJECT_NAME} PRIVATE src/plugin-main.c src/now-playing.cpp)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE windowsapp gdiplus shcore)
  set_target_properties(${CMAKE_PROJECT_NAME} PROPERTIES CXX_STANDARD 20)
  target_compile_options(${CMAKE_PROJECT_NAME} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/Zc:char8_t- /bigobj>)
elseif(UNIX AND NOT APPLE)
  # Spotify's MPRIS interface on D-Bus + QPainter (OBS itself ships Qt 6), art via libcurl
  find_package(Qt6 REQUIRED COMPONENTS Core Gui DBus)
  find_package(CURL REQUIRED)
  target_sources(${CMAKE_PROJECT_NAME} PRIVATE src/plugin-main.c src/now-playing-linux.cpp)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Qt6::Core Qt6::Gui Qt6::DBus CURL::libcurl)
  set_target_properties(${CMAKE_PROJECT_NAME} PROPERTIES CXX_STANDARD 20)
else()
  message(FATAL_ERROR "${_name} supports Windows and Linux only.")
endif()

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})
