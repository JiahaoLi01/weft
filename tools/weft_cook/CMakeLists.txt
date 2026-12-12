# Offline texture cooker (weft-cook) and its reusable library (weft_cook_lib).
# Links vendored bc7enc_rdo and astc-encoder; NEVER linked into any Weft runtime library.

add_library(weft_bc7enc_bridge STATIC EXCLUDE_FROM_ALL bc7_utils_bridge.cpp)
target_include_directories(weft_bc7enc_bridge SYSTEM PRIVATE "${PROJECT_SOURCE_DIR}/third_party/bc7enc_rdo/source")
target_compile_features(weft_bc7enc_bridge PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(weft_bc7enc_bridge PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(weft_bc7enc_bridge PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_library(weft_cook_lib STATIC EXCLUDE_FROM_ALL cook.cpp)
weft_project_options(weft_cook_lib)
target_include_directories(weft_cook_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(weft_cook_lib
    PUBLIC weft::view weft::scene_native
    PRIVATE weft_bc7enc weft_bc7enc_bridge weft_astcenc)

weft_add_executable(weft-cook
    SOURCES main.cpp
    LINK weft_cook_lib)
