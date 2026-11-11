// HLSL compilation behind one interface (owner's decision: FXC / SM 5.1 now, DXC / SM 6 later).
// FXC is d3dcompiler_47.dll, part of Windows; it is loaded on first use.
#pragma once
#include <rfom/runtime.hpp>
#include <string>
#include <vector>

namespace rfom::rsx {

// profile: "vs_5_1", "ps_5_1", "cs_5_1", ... Returns false with the compiler's messages in `errors`.
bool compile_hlsl(const std::string& source, const char* entry, const char* profile, std::vector<u8>& bytecode,
                  std::string& errors);

} // namespace rfom::rsx
