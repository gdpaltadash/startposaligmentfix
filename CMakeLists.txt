cmake_minimum_required(VERSION 3.21)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
project(startpos-align VERSION 1.0.0 LANGUAGES C CXX)

add_library(${PROJECT_NAME} SHARED src/main.cpp)

if (NOT DEFINED ENV{GEODE_SDK})
	message(FATAL_ERROR "Define GEODE_SDK con la ruta del SDK 5.11.2")
endif()

# El Codegen que se descarga ya compilado es para Geode 6 y genera codigo incompatible con 5.11.2.
# Con OFF se compila el que viene con los bindings fijados en el workflow.
set(SKIP_BUILDING_CODEGEN OFF)

add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)
setup_geode_mod(${PROJECT_NAME})
