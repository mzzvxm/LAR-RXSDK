# The HLSL compiler of the SDK build for Direct3D 12. cmake/rexglue_shaders.cmake configures this
# project for the build machine, so it is no part of the SDK project.
cmake_minimum_required(VERSION 3.25)
project(dxbc_compiler LANGUAGES CXX)

add_executable(dxbc_compiler main.cpp)
target_compile_features(dxbc_compiler PRIVATE cxx_std_17)
# The generator expression keeps a multi-config generator from adding a folder per configuration.
set_target_properties(
  dxbc_compiler PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_BINARY_DIR}/bin>"
)
# CommandLineToArgvW. d3dcompiler_47.dll is loaded when the program runs.
target_link_libraries(dxbc_compiler PRIVATE shell32)
