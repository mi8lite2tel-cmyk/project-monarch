cmake_minimum_required(VERSION 3.22)
project(monarch_upscaler LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# Vulkan structures are filled as {sType} plus the fields that matter.
set(WARNINGS -Wall -Wextra -Werror -Wno-missing-field-initializers)

find_package(Vulkan REQUIRED)
find_program(GLSLANG NAMES glslangValidator glslang REQUIRED)

# Turns shaders/name.comp into name_comp.h with a uint32_t array name_comp.
# With VARIANT quality it becomes name_quality_comp, compiled with MONARCH_QUALITY defined.
function(add_shaders target)
  cmake_parse_arguments(ARG "" "VARIANT" "" ${ARGN})
  set(suffix "")
  set(define "")
  if(ARG_VARIANT)
    set(suffix "_${ARG_VARIANT}")
    string(TOUPPER "-DMONARCH_${ARG_VARIANT}" define)
  endif()
  foreach(source ${ARG_UNPARSED_ARGUMENTS})
    get_filename_component(name ${source} NAME)
    string(REPLACE "." "${suffix}_" name ${name})
    set(header ${CMAKE_CURRENT_BINARY_DIR}/shaders/${name}.h)
    add_custom_command(OUTPUT ${header}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/shaders
      COMMAND ${GLSLANG} -V --quiet ${define} --vn ${name} ${CMAKE_CURRENT_SOURCE_DIR}/${source} -o ${header}
      DEPENDS ${source} shaders/common.glsl shaders/accumulate.glsl VERBATIM)
    target_sources(${target} PRIVATE ${header})
  endforeach()
  target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/shaders)
endfunction()

add_library(monarch_upscaler STATIC src/upscaler.cpp)
target_include_directories(monarch_upscaler PUBLIC include)
target_compile_options(monarch_upscaler PRIVATE ${WARNINGS})
target_link_libraries(monarch_upscaler PUBLIC Vulkan::Vulkan)
add_shaders(monarch_upscaler shaders/prepare.comp shaders/accumulate.comp shaders/accumulate.frag shaders/fullscreen.vert)
add_shaders(monarch_upscaler shaders/accumulate.comp shaders/accumulate.frag VARIANT quality)

add_executable(upscale-bench bench/main.cpp bench/vk.cpp)
target_compile_options(upscale-bench PRIVATE ${WARNINGS})
target_link_libraries(upscale-bench PRIVATE monarch_upscaler)
add_shaders(upscale-bench bench/scene.comp bench/warp.comp)

# Optional comparison with Arm ASR: a checkout of arm/accuracy-super-resolution-generic-library.
set(MONARCH_ASR_DIR "" CACHE PATH "Arm ASR sources for the bench")
if(MONARCH_ASR_DIR)
  set(asr ${MONARCH_ASR_DIR}/src)
  add_library(arm_asr STATIC ${asr}/components/fsr2/ffxm_fsr2.cpp ${asr}/shared/ffxm_assert.cpp
    ${asr}/shared/ffxm_object_management.cpp ${asr}/backends/vk/ffxm_hash.cpp ${asr}/backends/vk/ffxm_vk.cpp
    ${asr}/backends/shared/ffxm_shader_blobs.cpp ${asr}/backends/shared/blob_accessors/ffxm_fsr2_shaderblobs.cpp)
  target_include_directories(arm_asr SYSTEM PUBLIC ${MONARCH_ASR_DIR}/include ${MONARCH_ASR_DIR}/include/host)
  target_include_directories(arm_asr PRIVATE ${MONARCH_ASR_DIR} ${MONARCH_ASR_DIR}/include/gpu ${asr} ${asr}/components
    ${asr}/backends ${asr}/backends/vk ${asr}/backends/shared ${asr}/backends/shared/blob_accessors
    ${asr}/backends/shared/blob_accessors/prebuilt_shaders)
  # The sources rely on headers that only some compilers include for them.
  target_compile_options(arm_asr PRIVATE -w "SHELL:-include cwchar" "SHELL:-include cstdint" "SHELL:-include cstdlib")
  target_compile_definitions(arm_asr PRIVATE FFXM_ALL)
  # On other systems the backend refuses memory that both CPU and GPU can see, the only kind a software GPU has.
  set_source_files_properties(${asr}/backends/vk/ffxm_vk.cpp PROPERTIES COMPILE_DEFINITIONS __ANDROID__)
  target_link_libraries(arm_asr PUBLIC Vulkan::Vulkan)
  target_link_libraries(upscale-bench PRIVATE arm_asr)
  target_compile_definitions(upscale-bench PRIVATE MONARCH_BENCH_ASR)
  add_shaders(upscale-bench bench/motion.comp)
endif()

enable_testing()
set(CHECK upscale-bench --check --validate --size 480x272 --frames 60 --still 24)
add_test(NAME upscaler COMMAND ${CHECK})
add_test(NAME upscaler_ratio_1_5 COMMAND ${CHECK} --ratio 1.5)
add_test(NAME upscaler_dynamic_resolution COMMAND ${CHECK} --dynamic)
add_test(NAME upscaler_late_pose COMMAND ${CHECK} --latency-ms 50)
add_test(NAME upscaler_quality COMMAND ${CHECK} --quality)
