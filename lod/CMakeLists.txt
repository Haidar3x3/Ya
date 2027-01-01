cmake_minimum_required(VERSION 3.22.1)
project(bedrock_lod VERSION 2.20.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(MOD_ID "bedrock_lod")
set(MOD_NAME "BedrockLOD")
set(MOD_AUTHOR "BedrockLOD Contributors")
set(MOD_VERSION "${PROJECT_VERSION}")
set(MOD_LIBRARY_NAME "bedrock_lod")

# Vendored minimal MIT cubiomes 1.21 Winter Drop biome & Overworld spline noise core.
add_library(cubiomes_core STATIC
    third_party/cubiomes/noise.c
    third_party/cubiomes/biomes.c
    third_party/cubiomes/layers.c
    third_party/cubiomes/biomenoise.c
    third_party/cubiomes/xrms.c
)
set_target_properties(cubiomes_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(cubiomes_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/cubiomes")
target_compile_options(cubiomes_core PRIVATE -O3 -w -fvisibility=hidden -ffunction-sections -fdata-sections)

set(LOD_CORE_SOURCES
    src/platform/android.cpp
    src/config.cpp
    src/lod/lod_data.cpp
    src/lod/chunk_cache.cpp
    src/lod/worldgen_lod.cpp
    src/lod/terrain_density.cpp
    src/lod/seed_scanner.cpp
    src/lod/seed_probe.cpp
    src/lod/terrain_simplifier.cpp
    src/lod/lod_manager.cpp
    src/lod/lod_renderer.cpp
    src/lod/save_reader.cpp
    src/lod/pack_colors.cpp
    src/lod/tex_layers.cpp
    src/lod/tree_models.cpp
    src/hooks/bedrock_hooks.cpp
    src/mod.cpp
)

if(ANDROID)
    if(NOT CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a" AND
       NOT CMAKE_ANDROID_ARCH_ABI STREQUAL "armeabi-v7a")
        message(FATAL_ERROR "Unsupported Android ABI: ${CMAKE_ANDROID_ARCH_ABI}")
    endif()

    option(BEDROCK_LOD_USE_PRELOADER "Link against LiteLDev/preloader-android SDK" ON)
    set(PRELOADER_ANDROID_DIR "" CACHE PATH "Path to local LiteLDev/preloader-android checkout")

    if(BEDROCK_LOD_USE_PRELOADER)
        if(PRELOADER_ANDROID_DIR AND EXISTS "${PRELOADER_ANDROID_DIR}/CMakeLists.txt")
            set(LEVI_PRELOADER_SOURCE_DIR "${PRELOADER_ANDROID_DIR}")
            add_subdirectory("${PRELOADER_ANDROID_DIR}" "${CMAKE_BINARY_DIR}/_preloader_android")
        else()
            include(FetchContent)
            FetchContent_Declare(
                preloader_android
                GIT_REPOSITORY https://github.com/LiteLDev/preloader-android.git
                GIT_TAG cc08b40a31471d3e2dedb267f5f17b28da2b0604
            )
            FetchContent_MakeAvailable(preloader_android)
            set(LEVI_PRELOADER_SOURCE_DIR "${preloader_android_SOURCE_DIR}")
        endif()
        set(LEVI_PRELOADER_INCLUDE_DIR "${LEVI_PRELOADER_SOURCE_DIR}/include")
    endif()

    add_library(${MOD_LIBRARY_NAME} SHARED
        src/main.cpp
        src/gfx/textured_draw.cpp
        ${LOD_CORE_SOURCES}
    )

    set_target_properties(${MOD_LIBRARY_NAME} PROPERTIES
        OUTPUT_NAME "${MOD_LIBRARY_NAME}"
    )

    target_include_directories(${MOD_LIBRARY_NAME}
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    )

    if(BEDROCK_LOD_USE_PRELOADER)
        target_compile_definitions(${MOD_LIBRARY_NAME} PRIVATE BEDROCK_LOD_USE_PRELOADER=1)
        target_include_directories(${MOD_LIBRARY_NAME} PRIVATE "${LEVI_PRELOADER_INCLUDE_DIR}")
    endif()

    target_compile_options(${MOD_LIBRARY_NAME} PRIVATE
        -O3
        -Wall
        -Wextra
        -fvisibility=hidden
        -fvisibility-inlines-hidden
    )

    # Android 15+ 16KB ELF page-size alignment requirement (matches LeviLauncher template).
    target_link_options(${MOD_LIBRARY_NAME} PRIVATE
        "-Wl,-z,max-page-size=16384"
        "-Wl,--gc-sections"
    )

    find_library(log-lib log REQUIRED)
    find_library(android-lib android REQUIRED)
    find_library(egl-lib EGL REQUIRED)
    find_library(gles3-lib GLESv3 REQUIRED)

    target_link_libraries(${MOD_LIBRARY_NAME} PRIVATE
        cubiomes_core
        m
        ${log-lib}
        ${android-lib}
        ${egl-lib}
        ${gles3-lib}
        z
    )

    if(TARGET preloader)
        target_link_libraries(${MOD_LIBRARY_NAME} PRIVATE preloader)
    endif()

    if(CMAKE_STRIP)
        add_custom_command(TARGET ${MOD_LIBRARY_NAME} POST_BUILD
            COMMAND "${CMAKE_STRIP}" --strip-unneeded "$<TARGET_FILE:${MOD_LIBRARY_NAME}>"
            COMMENT "Stripping unneeded symbols from $<TARGET_FILE_NAME:${MOD_LIBRARY_NAME}>"
            VERBATIM
        )
    endif()

    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/manifest.json.in"
        "${CMAKE_CURRENT_BINARY_DIR}/manifest.json"
        @ONLY
    )

    set(LEVI_PACKAGE_ROOT "${CMAKE_CURRENT_BINARY_DIR}/package")
    set(LEVI_PACKAGE_MOD_DIR "${LEVI_PACKAGE_ROOT}/${MOD_ID}")
    set(LEVI_PACKAGE_FILE "${CMAKE_CURRENT_BINARY_DIR}/${MOD_ID}-${MOD_VERSION}-${CMAKE_ANDROID_ARCH_ABI}.levipack")

    add_custom_target(levi_package
        COMMAND "${CMAKE_COMMAND}" -E rm -rf "${LEVI_PACKAGE_ROOT}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${LEVI_PACKAGE_MOD_DIR}/config"
        COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:${MOD_LIBRARY_NAME}>" "${LEVI_PACKAGE_MOD_DIR}/lib${MOD_LIBRARY_NAME}.so"
        COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_CURRENT_BINARY_DIR}/manifest.json" "${LEVI_PACKAGE_MOD_DIR}/manifest.json"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/config" "${LEVI_PACKAGE_MOD_DIR}/config"
        COMMAND "${CMAKE_COMMAND}" -E chdir "${LEVI_PACKAGE_ROOT}" "${CMAKE_COMMAND}" -E tar "cf" "${LEVI_PACKAGE_FILE}" --format=zip "${MOD_ID}"
        DEPENDS ${MOD_LIBRARY_NAME}
        COMMENT "Packaging ${LEVI_PACKAGE_FILE} for LeviLauncher"
        VERBATIM
    )
else()
    # Host standalone library + unit tests & benchmark executable
    add_library(bedrock_lod_core STATIC ${LOD_CORE_SOURCES})
    target_include_directories(bedrock_lod_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_include_directories(bedrock_lod_core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
    target_compile_options(bedrock_lod_core PRIVATE -O2 -Wall -Wextra)

    find_package(Threads REQUIRED)
    find_package(ZLIB)
    if(ZLIB_FOUND)
        target_link_libraries(bedrock_lod_core PUBLIC cubiomes_core m ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS})
    else()
        target_link_libraries(bedrock_lod_core PUBLIC cubiomes_core m z Threads::Threads ${CMAKE_DL_LIBS})
    endif()

    add_executable(lod_tests tests/lod_tests.cpp)
    target_link_libraries(lod_tests PRIVATE bedrock_lod_core)
    target_compile_options(lod_tests PRIVATE -O2 -Wall -Wextra)

    enable_testing()
    add_test(NAME bedrock_lod_unit_tests COMMAND lod_tests)
endif()
