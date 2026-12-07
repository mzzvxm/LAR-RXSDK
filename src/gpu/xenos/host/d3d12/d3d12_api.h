/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2018 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <ObjBase.h>

#if __has_include(<DXProgrammableCapture.h>)
#include <DXProgrammableCapture.h>
#else
// mingw-w64 has no DXProgrammableCapture.h (Windows SDK): declare the one
// interface used, PIX's programmatic capture.
#include <unknwn.h>
MIDL_INTERFACE("9f251514-9d4d-4902-9d60-18988ab7d4b5")
IDXGraphicsAnalysis : public IUnknown {
 public:
  virtual void STDMETHODCALLTYPE BeginCapture() = 0;
  virtual void STDMETHODCALLTYPE EndCapture() = 0;
};
#ifdef __CRT_UUID_DECL
__CRT_UUID_DECL(IDXGraphicsAnalysis, 0x9f251514, 0x9d4d, 0x4902, 0x9d, 0x60, 0x18, 0x98, 0x8a,
                0xb7, 0xd4, 0xb5)
#endif
#endif
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <dxgidebug.h>
#include <wrl/client.h>
#include <dxcapi.h>
#include "DxbcConverter.h"
#if defined(__MINGW32__) && defined(__CRT_UUID_DECL) && !defined(__ID3D12GraphicsCommandList8_INTERFACE_DEFINED__)
// Older mingw-w64 headers stop at List7. Keep the List8 layout and IID from DirectX-Headers.
struct ID3D12GraphicsCommandList8 : public ID3D12GraphicsCommandList7 {
  virtual void STDMETHODCALLTYPE OMSetFrontAndBackStencilRef(UINT FrontStencilRef,
                                                              UINT BackStencilRef) = 0;
};
__CRT_UUID_DECL(ID3D12GraphicsCommandList8, 0xee936ef9, 0x599d, 0x4d28, 0x93, 0x8e, 0x23, 0xc4, 0xad,
                0x05, 0xce, 0x51)
#endif
#if defined(__MINGW32__) && defined(__CRT_UUID_DECL)
// mingw-w64's __uuidof needs a declaration per interface; the DXC headers
// only carry MSVC's __declspec(uuid).
__CRT_UUID_DECL(IDxbcConverter, 0x5f956ed5, 0x78d1, 0x4b15, 0x82, 0x47, 0xf7, 0x18, 0x76, 0x14,
                0xa0, 0x41)
__CRT_UUID_DECL(IDxcUtils, 0x4605c4cb, 0x2019, 0x492a, 0xad, 0xa4, 0x65, 0xf2, 0x0b, 0xb7, 0xd6,
                0x7f)
__CRT_UUID_DECL(IDxcCompiler, 0x8c210bf3, 0x011f, 0x4422, 0x8d, 0x70, 0x6f, 0x9a, 0xcb, 0x8d,
                0xb6, 0x17)
#endif
#if defined(__MINGW32__) && !defined(D3D12_COMPARISON_FUNC_NONE)
// mingw-w64's d3d12.h has no D3D12_COMPARISON_FUNC_NONE, which the Windows SDK declares as 0. Written as
// its value; a mingw-w64 that declares it later is not in conflict (the enumerator is declared first).
#define D3D12_COMPARISON_FUNC_NONE static_cast<D3D12_COMPARISON_FUNC>(0)
#endif

// clang-format on
