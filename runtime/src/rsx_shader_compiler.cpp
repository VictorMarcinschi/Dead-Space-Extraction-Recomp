// HLSL compilation with FXC (see rsx_shader_compiler.hpp).
#include "rsx_shader_compiler.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3dcompiler.h>
#endif

namespace rfom::rsx {

bool compile_hlsl(const std::string& source, const char* entry, const char* profile, std::vector<u8>& bytecode,
                  std::string& errors) {
#ifdef _WIN32
    static pD3DCompile compile = [] {
        HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
        return m ? reinterpret_cast<pD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
    }();
    if (!compile) { errors = "d3dcompiler_47.dll (FXC) is not available"; return false; }
    ID3DBlob *code = nullptr, *messages = nullptr;
    HRESULT hr = compile(source.data(), source.size(), "rsx", nullptr, nullptr, entry, profile,
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &messages);
    errors.clear();
    if (messages) {
        errors.assign(static_cast<const char*>(messages->GetBufferPointer()), messages->GetBufferSize());
        messages->Release();
    }
    if (FAILED(hr) || !code) {
        if (code) code->Release();
        if (errors.empty()) errors = "D3DCompile failed";
        return false;
    }
    auto* p = static_cast<const u8*>(code->GetBufferPointer());
    bytecode.assign(p, p + code->GetBufferSize());
    code->Release();
    return true;
#else
    errors = "HLSL compilation needs Windows";
    return false;
#endif
}

} // namespace rfom::rsx
