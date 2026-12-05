cmake_minimum_required(VERSION 3.22.1)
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
