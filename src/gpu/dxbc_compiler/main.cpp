/**
 * @file        gpu/dxbc_compiler/main.cpp
 * @brief       Compiles a shader for Direct3D 12 to a header with the DXBC bytes, with the
 *              d3dcompiler_47.dll that is part of Windows, so that a build needs no fxc.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include <windows.h>

#include <d3dcompiler.h>
#include <shellapi.h>

namespace {

struct Compiler {
  decltype(&D3DCompileFromFile) compile = nullptr;
  decltype(&D3DStripShader) strip = nullptr;
};

bool LoadCompiler(Compiler& compiler_out) {
  HMODULE module = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!module) {
    std::fprintf(stderr, "d3dcompiler_47.dll could not be loaded, error %lu\n", GetLastError());
    return false;
  }
  compiler_out.compile = reinterpret_cast<decltype(&D3DCompileFromFile)>(
      reinterpret_cast<void*>(GetProcAddress(module, "D3DCompileFromFile")));
  compiler_out.strip = reinterpret_cast<decltype(&D3DStripShader)>(
      reinterpret_cast<void*>(GetProcAddress(module, "D3DStripShader")));
  if (!compiler_out.compile || !compiler_out.strip) {
    std::fprintf(stderr, "d3dcompiler_47.dll does not have the functions that are needed\n");
    return false;
  }
  return true;
}

bool Compile(const Compiler& compiler, const std::wstring& stage, const wchar_t* source,
             ID3DBlob** code_out) {
  std::string target;
  for (wchar_t letter : stage) {
    target += static_cast<char>(letter);
  }
  target += "_5_1";

  ID3DBlob* code = nullptr;
  ID3DBlob* messages = nullptr;
  HRESULT result =
      compiler.compile(source, nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, "main", target.c_str(),
                       D3DCOMPILE_ALL_RESOURCES_BOUND, 0, &code, &messages);
  if (messages) {
    std::fprintf(stderr, "%s", static_cast<const char*>(messages->GetBufferPointer()));
    messages->Release();
  }
  if (FAILED(result)) {
    std::fprintf(stderr, "%ls: compilation failed, 0x%08lX\n", source,
                 static_cast<unsigned long>(result));
    return false;
  }

  result = compiler.strip(code->GetBufferPointer(), code->GetBufferSize(),
                          D3DCOMPILER_STRIP_REFLECTION_DATA | D3DCOMPILER_STRIP_DEBUG_INFO |
                              D3DCOMPILER_STRIP_PRIVATE_DATA,
                          code_out);
  code->Release();
  if (FAILED(result)) {
    std::fprintf(stderr, "%ls: stripping failed, 0x%08lX\n", source,
                 static_cast<unsigned long>(result));
    return false;
  }
  return true;
}

bool WriteHeader(const wchar_t* path, const std::wstring& array, ID3DBlob* code) {
  std::ofstream file(std::filesystem::path(path), std::ios::binary);
  file << "const BYTE ";
  for (wchar_t letter : array) {
    file << static_cast<char>(letter);
  }
  file << "[] = {";
  const auto* bytes = static_cast<const unsigned char*>(code->GetBufferPointer());
  for (std::size_t i = 0; i < code->GetBufferSize(); ++i) {
    file << (i % 16 == 0 ? "\n    " : " ") << static_cast<unsigned>(bytes[i]) << ',';
  }
  file << "\n};\n";
  file.close();
  if (!file) {
    std::fprintf(stderr, "%ls: the file could not be written\n", path);
    return false;
  }
  return true;
}

}  // namespace

int main() {
  // The wide command line keeps a path that the code page of the system can't spell.
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv || argc != 5) {
    std::fprintf(stderr, "usage: dxbc_compiler <vs|hs|ps|cs> <source> <header> <array>\n");
    return 1;
  }
  Compiler compiler;
  ID3DBlob* code = nullptr;
  if (!LoadCompiler(compiler) || !Compile(compiler, argv[1], argv[2], &code)) {
    return 1;
  }
  const bool is_written = WriteHeader(argv[3], argv[4], code);
  code->Release();
  return is_written ? 0 : 1;
}
