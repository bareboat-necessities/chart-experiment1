cmake_minimum_required(VERSION 3.20)
project(harbor_flyover VERSION 0.1.0 LANGUAGES CXX)

include(CTest)
include(GNUInstallDirs)
set(CMAKE_CXX_EXTENSIONS OFF)
# A plain `cmake -B build` would otherwise build without optimisation.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(GDAL 3.4 REQUIRED)
find_package(Threads REQUIRED)
find_package(Vulkan REQUIRED)
find_package(glfw3 3.3 REQUIRED)
find_program(GLSLC glslc REQUIRED)

function(harbor_target target)
    target_compile_features(${target} PRIVATE cxx_std_20)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

function(embed_shader name stage result)
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${name}.${stage}")
    set(spv "${CMAKE_CURRENT_BINARY_DIR}/${name}_${stage}.spv")
    set(header "${CMAKE_CURRENT_BINARY_DIR}/${name}_${stage}_spv.hpp")
    set(embed_script "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_spirv.cmake")
    add_custom_command(
        OUTPUT "${header}"
        BYPRODUCTS "${spv}"
        COMMAND "${GLSLC}" --target-env=vulkan1.0 -O "${source}" -o "${spv}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUT=${spv}" "-DOUTPUT=${header}"
                "-DNAME=${name}_${stage}" -P "${embed_script}"
        DEPENDS "${source}" "${embed_script}"
        VERBATIM
    )
    set(${result} "${header}" PARENT_SCOPE)
endfunction()

embed_shader(terrain vert terrain_vertex_shader)
embed_shader(terrain frag terrain_fragment_shader)
embed_shader(water vert water_vertex_shader)
embed_shader(water frag water_fragment_shader)

add_library(harbor-terrain STATIC src/cache.cpp src/elevation_raster.cpp src/enc_features.cpp src/terrain.cpp)
target_include_directories(harbor-terrain PUBLIC src)
target_link_libraries(harbor-terrain PRIVATE GDAL::GDAL PUBLIC Threads::Threads)
harbor_target(harbor-terrain)

add_executable(harbor-flyover src/main.cpp src/camera.cpp src/renderer.cpp
    "${terrain_vertex_shader}" "${terrain_fragment_shader}"
    "${water_vertex_shader}" "${water_fragment_shader}")
target_include_directories(harbor-flyover PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(harbor-flyover PRIVATE harbor-terrain glfw Vulkan::Vulkan)
harbor_target(harbor-flyover)

install(TARGETS harbor-flyover RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

if(BUILD_TESTING)
    add_executable(harbor-cache-test tests/cache_test.cpp)
    target_link_libraries(harbor-cache-test PRIVATE harbor-terrain)
    harbor_target(harbor-cache-test)
    add_test(NAME mesh-cache COMMAND harbor-cache-test)
    add_test(NAME command-help COMMAND harbor-flyover --help)

    add_executable(harbor-sounding-test tests/sounding_test.cpp)
    target_link_libraries(harbor-sounding-test PRIVATE harbor-terrain GDAL::GDAL)
    harbor_target(harbor-sounding-test)

    add_executable(harbor-enc-features-test tests/enc_features_test.cpp)
    target_link_libraries(harbor-enc-features-test PRIVATE harbor-terrain GDAL::GDAL)
    harbor_target(harbor-enc-features-test)
    add_test(NAME enc-features COMMAND harbor-enc-features-test)

    add_executable(harbor-elevation-raster-test tests/elevation_raster_test.cpp)
    target_link_libraries(harbor-elevation-raster-test PRIVATE harbor-terrain GDAL::GDAL)
    harbor_target(harbor-elevation-raster-test)
    add_test(NAME elevation-raster COMMAND harbor-elevation-raster-test)

    add_executable(harbor-land-test tests/land_elevation_test.cpp)
    target_link_libraries(harbor-land-test PRIVATE harbor-terrain GDAL::GDAL)
    harbor_target(harbor-land-test)

    add_executable(harbor-dem-terrain-test tests/dem_terrain_test.cpp)
    target_link_libraries(harbor-dem-terrain-test PRIVATE harbor-terrain GDAL::GDAL)
    harbor_target(harbor-dem-terrain-test)
endif()
