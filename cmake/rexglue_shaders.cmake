# rexglue_shaders.cmake
#   rexglue_add_shaders(<name> FORMAT <DXBC|SPIRV> SHADERS <shader>...) - headers of GPU shaders
# Run as a script it writes the depfile of a header with the files that the shader includes, as in
#   cmake -DSOURCE=<shader> -DHEADER=<header> -DDEPFILE=<depfile> -P rexglue_shaders.cmake

if (DEFINED CMAKE_SCRIPT_MODE_FILE)
  cmake_minimum_required(VERSION 3.25)
  set(PENDING "${SOURCE}")
  set(FILES "")
  while (PENDING)
    list(POP_FRONT PENDING FILE)
    if (FILE IN_LIST FILES)
      continue()
    endif ()
    list(APPEND FILES "${FILE}")
    cmake_path(GET FILE PARENT_PATH FOLDER)
    file(STRINGS "${FILE}" LINES REGEX "^[ \t]*#[ \t]*include[ \t]+\"")
    foreach (line IN LISTS LINES)
      string(REGEX MATCH "\"([^\"]+)\"" _ "${line}")
      list(APPEND PENDING "${FOLDER}/${CMAKE_MATCH_1}")
    endforeach ()
  endwhile ()
  string(REPLACE " " "\\ " TARGET "${HEADER}")
  string(REPLACE " " "\\ " FILES "${FILES}")
  list(JOIN FILES " " FILES)
  file(WRITE "${DEPFILE}" "${TARGET}: ${FILES}\n")
  return()
endif ()

set(REXGLUE_SHADERS_SCRIPT "${CMAKE_CURRENT_LIST_FILE}")

# Adds the command that builds the program in src/gpu/<name> and sets <out_var> to it. It is a
# project of its own that is built once, in Release, for the build machine. Cross builds can run it,
# and a change of the configuration does not compile the shaders again. The arguments after
# <out_var> are more files that the program is built from, as GLOB_RECURSE patterns.
function (_rexglue_add_shader_compiler name out_var)
  set(source_dir "${REXGLUE_ROOT}/src/gpu/${name}")
  set(build_dir "${PROJECT_BINARY_DIR}/${name}")
  set(compiler "${build_dir}/bin/${name}")
  if (CMAKE_HOST_WIN32)
    string(APPEND compiler ".exe")
  endif ()

  set(generator "${CMAKE_GENERATOR}")
  if (generator STREQUAL "Ninja Multi-Config")
    set(generator "Ninja")
  endif ()
  set(variables CMAKE_MAKE_PROGRAM CMAKE_C_COMPILER_LAUNCHER CMAKE_CXX_COMPILER_LAUNCHER)
  if (NOT CMAKE_CROSSCOMPILING)
    list(APPEND variables CMAKE_C_COMPILER CMAKE_CXX_COMPILER)
    # The flags of a macOS build name the architecture of the target.
    if (NOT APPLE)
      list(APPEND variables CMAKE_C_FLAGS CMAKE_CXX_FLAGS)
    endif ()
  endif ()
  set(arguments -DCMAKE_BUILD_TYPE=Release)
  foreach (variable IN LISTS variables)
    if (NOT "${${variable}}" STREQUAL "")
      string(REPLACE ";" "$<SEMICOLON>" value "${${variable}}")
      list(APPEND arguments "-D${variable}=${value}")
    endif ()
  endforeach ()

  file(
    GLOB_RECURSE
    sources
    CONFIGURE_DEPENDS
    "${source_dir}/*"
    ${ARGN}
  )
  add_custom_command(
    OUTPUT "${compiler}"
    COMMAND "${CMAKE_COMMAND}" --fresh -S "${source_dir}" -B "${build_dir}" -G "${generator}"
            ${arguments}
    COMMAND "${CMAKE_COMMAND}" --build "${build_dir}" --config Release
    DEPENDS ${sources}
    COMMENT "Building ${name}"
    VERBATIM
  )
  set(${out_var}
      "${compiler}"
      PARENT_SCOPE
  )
endfunction ()

# rexglue_add_shaders(<name> FORMAT <DXBC|SPIRV> SHADERS <folder>/<file>.<stage>=<array>...)
# Compiles <folder>/<file>.<stage>.hlsl below the current source folder to a header with
# the array, for each shader. A target that links the interface library <name> includes it as
#   <current folder below src>/<folder>/bytecode/d3d12_5_1/<file>_<stage>.h for DXBC
#   <current folder below src>/<folder>/vulkan_spirv/<file>_<stage>.h for SPIRV
# The stage is vs, hs, ps or cs for DXBC, and vs, ps or cs for SPIRV. A SPIRV build
# compiles the file as GLSL with XESL_LANGUAGE_GLSL defined.
function (rexglue_add_shaders name)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "" "FORMAT" "SHADERS")
  if (ARG_FORMAT STREQUAL "DXBC")
    if (NOT CMAKE_HOST_WIN32)
      message(FATAL_ERROR "The Direct3D 12 shaders are compiled with d3dcompiler_47.dll of Windows, "
                          "so a build with Direct3D 12 needs a Windows machine."
      )
    endif ()
    _rexglue_add_shader_compiler(dxbc_compiler compiler)
    set(header_folder bytecode/d3d12_5_1)
  elseif (ARG_FORMAT STREQUAL "SPIRV")
    set(glslang_dir "${REXGLUE_ROOT}/thirdparty/glslang")
    _rexglue_add_shader_compiler(
      shader_compiler
      compiler
      "${glslang_dir}/SPIRV/*.cpp"
      "${glslang_dir}/SPIRV/*.h*"
      "${glslang_dir}/glslang/*.cpp"
      "${glslang_dir}/glslang/*.h"
      "${glslang_dir}/StandAlone/DirStackFileIncluder.h"
    )
    set(header_folder vulkan_spirv)
  else ()
    message(FATAL_ERROR "rexglue_add_shaders: FORMAT is DXBC or SPIRV, not '${ARG_FORMAT}'")
  endif ()

  set(include_dir "${PROJECT_BINARY_DIR}/generated")
  file(RELATIVE_PATH below_src "${REXGLUE_ROOT}/src" "${CMAKE_CURRENT_SOURCE_DIR}")
  set(headers "")
  foreach (shader IN LISTS ARG_SHADERS)
    if (NOT shader MATCHES "^(.+)/([^/]+)\\.([vhpc]s)=([A-Za-z0-9]+)$")
      message(FATAL_ERROR "rexglue_add_shaders: '${shader}' is not <folder>/<file>.<stage>=<array>")
    endif ()
    set(folder "${CMAKE_MATCH_1}")
    set(file "${CMAKE_MATCH_2}")
    set(stage "${CMAKE_MATCH_3}")
    set(array "${CMAKE_MATCH_4}")
    set(source_dir "${CMAKE_CURRENT_SOURCE_DIR}/${folder}")
    set(source "${source_dir}/${file}.${stage}.hlsl")
    set(header_dir "${include_dir}/${below_src}/${folder}/${header_folder}")
    set(header "${header_dir}/${file}_${stage}.h")
    file(MAKE_DIRECTORY "${header_dir}")

    add_custom_command(
      OUTPUT "${header}"
      COMMAND "${compiler}" ${stage} "${source}" "${header}" ${array}
      COMMAND "${CMAKE_COMMAND}" "-DSOURCE=${source}" "-DHEADER=${header}" "-DDEPFILE=${header}.d"
              -P "${REXGLUE_SHADERS_SCRIPT}"
      DEPENDS "${source}" "${compiler}" "${REXGLUE_SHADERS_SCRIPT}"
      DEPFILE "${header}.d"
      WORKING_DIRECTORY "${source_dir}"
      COMMENT "Compiling ${below_src}/${folder}/${file}.${stage}.hlsl"
      VERBATIM
    )
    list(APPEND headers "${header}")
  endforeach ()

  add_custom_target(
    ${name}-headers
    COMMENT "Compiling the ${ARG_FORMAT} shaders"
    DEPENDS ${headers}
  )
  set_target_properties(${name}-headers PROPERTIES FOLDER "sdk/utility")
  add_library(${name} INTERFACE)
  target_include_directories(${name} INTERFACE "${include_dir}")
  add_dependencies(${name} ${name}-headers)
endfunction ()
