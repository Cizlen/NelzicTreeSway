cmake_minimum_required(VERSION 3.21)
project(NelzicTreeSway VERSION 1.0.9 LANGUAGES CXX)

# ---- CommonLibSSE-NG ---------------------------------------------------------
# git submodule (extern/CommonLibSSE-NG), or point TS_COMMONLIB_DIR at your own checkout.
set(TS_COMMONLIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/extern/CommonLibSSE-NG"
    CACHE PATH "Path to a CommonLibSSE-NG checkout")
if(NOT EXISTS "${TS_COMMONLIB_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "CommonLibSSE-NG not found. Run: git submodule update --init --recursive")
endif()

option(TS_VR "Build the Skyrim VR DLL instead of the SE/AE one" OFF)
if(TS_VR)
    set(ENABLE_SKYRIM_SE OFF CACHE BOOL "VR only" FORCE)
    set(ENABLE_SKYRIM_AE OFF CACHE BOOL "VR only" FORCE)
    set(ENABLE_SKYRIM_VR ON CACHE BOOL "VR only" FORCE)
else()
    set(ENABLE_SKYRIM_VR OFF CACHE BOOL "SE and AE only" FORCE)
endif()
set(BUILD_TESTS OFF CACHE BOOL "Do not build CommonLibSSE-NG tests" FORCE)
add_subdirectory("${TS_COMMONLIB_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/CommonLibSSE-NG" EXCLUDE_FROM_ALL)
include("${TS_COMMONLIB_DIR}/cmake/CommonLibSSE.cmake")

find_package(spdlog CONFIG REQUIRED)

# ---- the plugin --------------------------------------------------------------
add_commonlibsse_plugin(${PROJECT_NAME}
    SOURCES
        src/PCH.h
        src/main.cpp
        src/Analyze.cpp
        src/Analyze.h
        src/Menu.cpp
        src/Menu.h
        src/Settings.cpp
        src/Settings.h
        src/Shader.h
        src/Sway.cpp
        src/Sway.h
        src/Wind.cpp
        src/Wind.h
        src/SKSEMenuFramework.h)

target_compile_features(${PROJECT_NAME} PRIVATE cxx_std_23)
target_precompile_headers(${PROJECT_NAME} PRIVATE src/PCH.h)
target_link_libraries(${PROJECT_NAME} PRIVATE d3d11 d3dcompiler)
# Analyze.cpp is plain C++ shared with the off-Windows test; it does not need the PCH.
set_source_files_properties(src/Analyze.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

if(MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:/Zi>)
    target_link_options(${PROJECT_NAME} PRIVATE
        $<$<NOT:$<CONFIG:Debug>>:/DEBUG /OPT:REF /OPT:ICF>)
endif()
