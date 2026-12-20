cmake_minimum_required(VERSION 3.24)
project(logos_lez_indexer_module LANGUAGES CXX)

find_package(LogosSdk REQUIRED)
find_package(nlohmann_json REQUIRED)

set(LOGOS_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated" CACHE PATH
    "Directory containing generated lez_indexer_module bindings")
set(LEZ_INDEXER_UPSTREAM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH
    "Directory containing upstream lez-indexer-module sources (src/lez_ffi_marshalling.{h,cpp})")
set(LOGOS_INDEXER_FFI_INCLUDE_DIR "" CACHE PATH
    "Directory containing LEZ v0.3.1 indexer_ffi.h")
set(LOGOS_INDEXER_FFI_LIB_DIR "" CACHE PATH
    "Directory containing libindexer_ffi.{so,dylib}")
set(LOGOS_PLACEMENT "process" CACHE STRING "Logos placement mode (must be process)")
option(LOGOS_SHARED_RUNTIME "Link the shared C++ runtime (requires LOGOS_PLACEMENT=process)" OFF)

if(NOT LOGOS_INDEXER_FFI_INCLUDE_DIR OR NOT LOGOS_INDEXER_FFI_LIB_DIR)
    message(FATAL_ERROR "LOGOS_INDEXER_FFI_INCLUDE_DIR and LOGOS_INDEXER_FFI_LIB_DIR are required")
endif()

add_library(logos_lez_indexer_module SHARED
    "${LOGOS_GENERATED_DIR}/lez_indexer_module_module.cpp"
    src/lez_indexer_confinement.cpp
    src/lez_indexer_logos.cpp
    "${LEZ_INDEXER_UPSTREAM_DIR}/src/lez_ffi_marshalling.cpp"
)

target_include_directories(logos_lez_indexer_module PRIVATE
    "${LOGOS_GENERATED_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${LEZ_INDEXER_UPSTREAM_DIR}/src"
)

target_include_directories(logos_lez_indexer_module SYSTEM PRIVATE
    "${LOGOS_INDEXER_FFI_INCLUDE_DIR}"
)

target_link_libraries(logos_lez_indexer_module PRIVATE
    nlohmann_json::nlohmann_json
)

if(APPLE)
    target_link_libraries(logos_lez_indexer_module PRIVATE
        "${LOGOS_INDEXER_FFI_LIB_DIR}/libindexer_ffi.dylib"
    )
    # Single deterministic LC_RPATH pointing strictly to our pinned indexer_ffi derivation (G549).
    set_target_properties(logos_lez_indexer_module PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "${LOGOS_INDEXER_FFI_LIB_DIR}"
        INSTALL_RPATH_USE_LINK_PATH FALSE
    )
else()
    target_link_libraries(logos_lez_indexer_module PRIVATE
        "${LOGOS_INDEXER_FFI_LIB_DIR}/libindexer_ffi.so"
    )
    set_target_properties(logos_lez_indexer_module PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "${LOGOS_INDEXER_FFI_LIB_DIR}"
        INSTALL_RPATH_USE_LINK_PATH FALSE
    )
endif()

# Strict warnings on our own C++20 module code (keep upstream lez_ffi_marshalling.cpp warning-tolerant).
set_source_files_properties(
    src/lez_indexer_confinement.cpp
    src/lez_indexer_logos.cpp
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Wpedantic;-Werror"
)

set(_cfg_args
    TARGET logos_lez_indexer_module
    EXPORTS_MAP "${LOGOS_GENERATED_DIR}/lez_indexer_module.map"
    EXPORTS_EXP "${LOGOS_GENERATED_DIR}/lez_indexer_module.exp"
    PLACEMENT "${LOGOS_PLACEMENT}"
)
if(LOGOS_SHARED_RUNTIME)
    list(APPEND _cfg_args SHARED_RUNTIME)
endif()

logos_configure_module_target(${_cfg_args})
