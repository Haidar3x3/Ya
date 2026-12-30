cmake_minimum_required(VERSION 3.22)
project(fast_cushion VERSION 0.1.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)
FetchContent_Declare(preloader_android
    GIT_REPOSITORY https://github.com/LiteLDev/preloader-android.git
    GIT_TAG cc08b40a31471d3e2dedb267f5f17b28da2b0604)
FetchContent_MakeAvailable(preloader_android)

add_library(fast_cushion SHARED src/main.cpp)
target_include_directories(fast_cushion PRIVATE "${preloader_android_SOURCE_DIR}/include")
target_compile_options(fast_cushion PRIVATE -O2 -Wall -Wextra -fvisibility=hidden)
target_link_options(fast_cushion PRIVATE "-Wl,-z,max-page-size=16384")
find_library(log-lib log REQUIRED)
target_link_libraries(fast_cushion PRIVATE ${log-lib})
if(TARGET preloader)
    target_link_libraries(fast_cushion PRIVATE preloader)
endif()
