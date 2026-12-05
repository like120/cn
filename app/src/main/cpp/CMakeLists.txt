cmake_minimum_required(VERSION 3.22.1)

# On-device builds (Code on the Go / Termux): stock NDK android.toolchain.cmake only matches
# CMAKE_HOST_SYSTEM_NAME Linux/Darwin/Windows. When CMake reports host "Android", ANDROID_HOST_TAG
# stays empty and CMAKE_CXX_COMPILER becomes ".../toolchains/llvm/prebuilt//bin/clang++".
# Resolve the actually installed host-prebuilt directory before project() loads the toolchain.
if(DEFINED CMAKE_ANDROID_NDK)
    set(_TOY_NDK_ROOT "${CMAKE_ANDROID_NDK}")
elseif(DEFINED ANDROID_NDK)
    set(_TOY_NDK_ROOT "${ANDROID_NDK}")
endif()
if(DEFINED _TOY_NDK_ROOT AND
   (NOT DEFINED ANDROID_HOST_TAG OR ANDROID_HOST_TAG STREQUAL "" OR
    NOT IS_DIRECTORY "${_TOY_NDK_ROOT}/toolchains/llvm/prebuilt/${ANDROID_HOST_TAG}/bin"))
    if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Android")
        set(_TOY_HOST_CANDIDATES linux-aarch64 linux-x86_64)
    elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
        set(_TOY_HOST_CANDIDATES darwin-arm64 darwin-x86_64)
    elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Windows")
        set(_TOY_HOST_CANDIDATES windows-x86_64)
    else()
        set(_TOY_HOST_CANDIDATES linux-x86_64 linux-aarch64)
    endif()
    file(GLOB _TOY_ALL_PREBUILTS LIST_DIRECTORIES true "${_TOY_NDK_ROOT}/toolchains/llvm/prebuilt/*")
    list(APPEND _TOY_HOST_CANDIDATES ${_TOY_ALL_PREBUILTS})
    list(REMOVE_DUPLICATES _TOY_HOST_CANDIDATES)
    foreach(_TOY_CANDIDATE IN LISTS _TOY_HOST_CANDIDATES)
        if(IS_ABSOLUTE "${_TOY_CANDIDATE}")
            set(_TOY_PREBUILT_DIR "${_TOY_CANDIDATE}")
        else()
            set(_TOY_PREBUILT_DIR "${_TOY_NDK_ROOT}/toolchains/llvm/prebuilt/${_TOY_CANDIDATE}")
        endif()
        if(IS_DIRECTORY "${_TOY_PREBUILT_DIR}/bin" AND IS_DIRECTORY "${_TOY_PREBUILT_DIR}/sysroot")
            get_filename_component(_TOY_HOST_TAG "${_TOY_PREBUILT_DIR}" NAME)
            set(ANDROID_HOST_TAG "${_TOY_HOST_TAG}")
            set(ANDROID_HOST_TAG "${_TOY_HOST_TAG}" CACHE STRING "NDK host prebuilt tag" FORCE)
            if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Android")
                # CMake's own Android-Determine / Determine-Compiler return early on an "Android"
                # host ("native Android builds don't use NDK cross tools"). The NDK legacy
                # toolchain sets clang/clang++, llvm-ar/ranlib/strip, sysroot and all flags purely
                # from ANDROID_HOST_TAG, and does not overwrite it when host != Linux.
                set(ANDROID_USE_LEGACY_TOOLCHAIN_FILE TRUE)
                set(ANDROID_USE_LEGACY_TOOLCHAIN_FILE TRUE CACHE BOOL "Use self-contained NDK toolchain on Android host" FORCE)
            endif()
            message(STATUS "ToyBrowser: using NDK host prebuilt '${_TOY_HOST_TAG}'")
            break()
        endif()
    endforeach()
endif()

project(toybrowser LANGUAGES CXX)

# Repository layout: <root>/app/src/main/cpp/CMakeLists.txt -> <root>/browser
get_filename_component(TOY_ENGINE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../browser" ABSOLUTE)
if(NOT EXISTS "${TOY_ENGINE_ROOT}/include/toy/browser/tab.hpp")
    message(FATAL_ERROR "Toy Browser engine not found at ${TOY_ENGINE_ROOT}. "
                        "Keep app/ and browser/ as siblings in the repository root.")
endif()

file(GLOB_RECURSE TOY_ENGINE_SOURCES CONFIGURE_DEPENDS "${TOY_ENGINE_ROOT}/src/*.cpp")

add_library(toybrowser SHARED
    toy_jni.cpp
    ${TOY_ENGINE_SOURCES}
)

target_compile_features(toybrowser PRIVATE cxx_std_20)
set_target_properties(toybrowser PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

target_include_directories(toybrowser PRIVATE "${TOY_ENGINE_ROOT}/include")

target_compile_options(toybrowser PRIVATE
    -Wall -Wextra -Wpedantic -Werror
    -fexceptions -frtti
    -ffunction-sections -fdata-sections
)

# Statically link the NDK C++ runtime (-DANDROID_STL=c++_static from Gradle) and hide all of its
# symbols so libtoybrowser.so exports ONLY JNI_OnLoad + Java_com_example_cn_ToyEngine_*.
# The version script is required in addition to --exclude-libs because libc++ marks template
# RTTI (std::function / shared_ptr typeinfo under -frtti) with explicit default visibility.
set(TOY_JNI_MAP "${CMAKE_CURRENT_SOURCE_DIR}/toy_jni.map")
set_target_properties(toybrowser PROPERTIES LINK_DEPENDS "${TOY_JNI_MAP}")
target_link_options(toybrowser PRIVATE
    "-Wl,--gc-sections"
    "-Wl,--version-script=${TOY_JNI_MAP}"
    "-Wl,--exclude-libs,libc++_static.a"
    "-Wl,--exclude-libs,libc++abi.a"
    "-Wl,--exclude-libs,libunwind.a"
)

find_library(jnigraphics-lib jnigraphics)
find_library(android-lib android)
find_library(log-lib log)

target_link_libraries(toybrowser PRIVATE
    ${jnigraphics-lib}
    ${android-lib}
    ${log-lib}
)
