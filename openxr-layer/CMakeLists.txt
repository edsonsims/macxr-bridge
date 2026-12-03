# SPDX-License-Identifier: MIT
#
# MacXR Bridge OpenXR layer (XR_APILAYER_MXB_session_tape).
#
#   cmake -S openxr-layer -B build/openxr-layer -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/openxr-layer --config Release
#   ctest --test-dir build/openxr-layer -C Release --output-on-failure
#   cmake --install build/openxr-layer --config Release --prefix <folder>   (library + manifest)

cmake_minimum_required(VERSION 3.16)
project(mxb_openxr_layer VERSION 1.0.0 LANGUAGES C CXX)

option(MXB_LAYER_TESTS "Build the layer tests" ON)
option(MXB_LAYER_LOADER_TEST "Also run the tests through the Khronos loader (builds the OpenXR-SDK loader)" OFF)
set(OPENXR_SDK_SOURCE_DIR "" CACHE PATH "OpenXR-SDK source for the loader test (downloaded when empty)")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# Everything in one folder, for every configuration: the layer, its manifest, the tests and the test runtime.
set(MXB_BIN ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${MXB_BIN})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${MXB_BIN})
foreach(config ${CMAKE_CONFIGURATION_TYPES} ${CMAKE_BUILD_TYPE})
    string(TOUPPER ${config} CONFIG)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${CONFIG} ${MXB_BIN})
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_${CONFIG} ${MXB_BIN})
endforeach()

if(MSVC)
    # Static runtime: the DLL needs nothing installed next to it.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_compile_options(/W3 /permissive- /utf-8)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
    add_compile_options(-Wall -Wextra -Wno-missing-field-initializers)
endif()

find_package(Threads REQUIRED)

set(OPENXR_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/openxr/include)

# --- The layer ---------------------------------------------------------------------------------------------------

set(LAYER XrApiLayer_mxb_session_tape)
add_library(${LAYER} SHARED src/layer.cpp src/tape.cpp)
target_include_directories(${LAYER} PRIVATE include src ${OPENXR_INCLUDE})
target_link_libraries(${LAYER} PRIVATE Threads::Threads)
if(WIN32)
    set_target_properties(${LAYER} PROPERTIES PREFIX "")
endif()
if(MINGW)
    target_link_options(${LAYER} PRIVATE -static -static-libgcc -static-libstdc++)
endif()

# The manifest sits next to the library and names it relatively, so the folder can move as a whole.
file(GENERATE OUTPUT ${MXB_BIN}/${LAYER}.json INPUT ${CMAKE_CURRENT_SOURCE_DIR}/manifest/${LAYER}.json.in)

install(TARGETS ${LAYER} RUNTIME DESTINATION . LIBRARY DESTINATION .)
install(FILES ${MXB_BIN}/${LAYER}.json DESTINATION .)

# --- mxb-tape: look inside a tape ----------------------------------------------------------------------------------

add_executable(mxb-tape tools/mxb_tape.cpp src/tape.cpp)
target_include_directories(mxb-tape PRIVATE src ${OPENXR_INCLUDE})
target_link_libraries(mxb-tape PRIVATE Threads::Threads)
if(MINGW)
    target_link_options(mxb-tape PRIVATE -static)
endif()

# --- Tests ---------------------------------------------------------------------------------------------------------

if(MXB_LAYER_TESTS)
    enable_testing()
    set(MXB_TEST_WORK ${CMAKE_BINARY_DIR}/test-work)
    file(MAKE_DIRECTORY ${MXB_TEST_WORK})

    add_library(mxb_fake_runtime SHARED tests/fake_runtime.cpp)
    target_include_directories(mxb_fake_runtime PRIVATE ${OPENXR_INCLUDE})
    target_link_libraries(mxb_fake_runtime PRIVATE Threads::Threads)
    if(WIN32)
        set_target_properties(mxb_fake_runtime PROPERTIES PREFIX "")
    endif()
    if(MINGW)
        target_link_options(mxb_fake_runtime PRIVATE -static -static-libgcc -static-libstdc++)
    endif()

    add_executable(mxb_layer_tests tests/layer_tests.cpp)
    target_include_directories(mxb_layer_tests PRIVATE ${OPENXR_INCLUDE})
    target_link_libraries(mxb_layer_tests PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    if(MINGW)
        target_link_options(mxb_layer_tests PRIVATE -static)
    endif()
    add_dependencies(mxb_layer_tests ${LAYER} mxb_fake_runtime)
    add_test(NAME layer_direct
             COMMAND mxb_layer_tests direct $<TARGET_FILE:${LAYER}> $<TARGET_FILE:mxb_fake_runtime> ${MXB_TEST_WORK})

    if(MXB_LAYER_LOADER_TEST)
        include(FetchContent)
        if(OPENXR_SDK_SOURCE_DIR)
            FetchContent_Declare(openxr_sdk SOURCE_DIR ${OPENXR_SDK_SOURCE_DIR})
        else()
            FetchContent_Declare(openxr_sdk
                GIT_REPOSITORY https://github.com/KhronosGroup/OpenXR-SDK.git
                GIT_TAG release-1.1.57
                GIT_SHALLOW TRUE)
        endif()
        set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
        set(BUILD_CONFORMANCE_TESTS OFF CACHE BOOL "" FORCE)
        set(BUILD_ALL_EXTENSIONS OFF CACHE BOOL "" FORCE)
        set(BUILD_WITH_SYSTEM_JSONCPP OFF CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(openxr_sdk)

        add_executable(mxb_layer_loader_tests tests/layer_tests.cpp)
        target_compile_definitions(mxb_layer_loader_tests PRIVATE MXB_WITH_LOADER)
        target_include_directories(mxb_layer_loader_tests PRIVATE ${OPENXR_INCLUDE})
        target_link_libraries(mxb_layer_loader_tests PRIVATE openxr_loader Threads::Threads ${CMAKE_DL_LIBS})
        add_dependencies(mxb_layer_loader_tests ${LAYER} mxb_fake_runtime)
        if(MSVC)
            # The SDK builds its static loader against the DLL C runtime (its own CMake policies); match it here.
            # The layer itself keeps the static runtime: it is loaded across a C interface.
            set_property(TARGET mxb_layer_loader_tests PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
        endif()

        file(GENERATE OUTPUT ${MXB_BIN}/fake_runtime.json INPUT ${CMAKE_CURRENT_SOURCE_DIR}/manifest/fake_runtime.json.in)
        add_test(NAME layer_loader
                 COMMAND mxb_layer_loader_tests loader $<TARGET_FILE:${LAYER}> $<TARGET_FILE:mxb_fake_runtime> ${MXB_TEST_WORK})
        set_tests_properties(layer_loader PROPERTIES ENVIRONMENT
            "XR_RUNTIME_JSON=${MXB_BIN}/fake_runtime.json;XR_API_LAYER_PATH=${MXB_BIN};XR_ENABLE_API_LAYERS=XR_APILAYER_MXB_session_tape;XR_LOADER_DEBUG=error")
    endif()
endif()
