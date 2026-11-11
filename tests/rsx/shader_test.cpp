// rfom-shader-test: NV40 program translator check over a directory of program binaries
// (vp_*.bin / fp_*.bin written by RFOM_RSX_SURVEY; game data, kept under gamedata/).
//   rfom-shader-test <dir> [--disasm] [--hlsl] [--only <name>] [--decode-only] [--vectors N] [--bits B] [--warp]
// Every program is decoded, translated to HLSL, compiled with FXC (cs_5_1 harness) and run
// on the GPU for N random input vectors; the results are compared with the reference
// interpreter (rsx_program_interp.cpp).
#include "rsx_hlsl.hpp"
#include "rsx_program.hpp"
#include "rsx_shader_compiler.hpp"
#include <bit>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

using namespace rfom;
namespace fs = std::filesystem;

namespace {

std::vector<u8> read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<u8>(std::istreambuf_iterator<char>(in), {});
}

struct Rng {
    u64 s;
    u32 next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return u32(s >> 16); }
    float uniform(float lo, float hi) { return lo + (hi - lo) * float(next() & 0xFFFFFF) / float(0x1000000); }
};

// The test texture: a smooth function of the coordinates, identical in the HLSL harness.
void test_texture(u32 unit, const float c[4], float lod, float out[4]) {
    out[0] = c[0] * 0.5f + float(unit) * 0.125f;
    out[1] = c[1] * 0.25f - c[0] * 0.5f;
    out[2] = c[2] + c[3] * 0.5f + lod * 0.0625f;
    out[3] = 0.75f - c[1] * 0.125f;
}

const char* kHarnessCommon =
    "StructuredBuffer<float4> In : register(t0);\n"
    "StructuredBuffer<float4> Consts : register(t1);\n"
    "RWStructuredBuffer<float4> Out : register(u0);\n"
    "cbuffer Params : register(b0) { uint count; uint rsx_branch_bits; };\n";

const char* kVpHarness =
    "float4 rsx_vc(int i) { return (i >= 0 && i < 468) ? Consts[i] : float4(0.0, 0.0, 0.0, 0.0); }\n"
    "float4 rsx_vtex(uint u, float4 c) { return float4(0.0, 0.0, 0.0, 0.0); }\n"  // (vertex TXL: the interpreter returns 0)
    "%s\n"
    "[numthreads(64, 1, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n{\n"
    "    uint t = id.x;\n    if (t >= count) return;\n"
    "    float4 v[16];\n    [unroll] for (uint k = 0; k < 16u; k++) v[k] = In[t * 16u + k];\n"
    "    float4 o[16];\n    rsx_vp(v, o);\n"
    "    [unroll] for (uint j = 0; j < 16u; j++) Out[t * 16u + j] = o[j];\n}\n";

constexpr u32 kFpOutStride = 129;  // 64 full + 64 half views + kill flag
const char* kFpHarness =
    "static uint g_t;\nstatic bool g_killed;\n"
    "float4 rsx_fc(uint slot) { return Consts[slot]; }\n"
    "float4 rsx_tex(uint unit, float4 c, float lod, uint mode)\n{\n"
    "    return float4(c.x * 0.5 + float(unit) * 0.125, c.y * 0.25 - c.x * 0.5, c.z + c.w * 0.5 + lod * 0.0625, 0.75 - c.y * 0.125);\n}\n"
    "void rsx_kill() { g_killed = true; }\n"
    "#define rsx_ddx(v) ((v) * 0.0)\n"  // (one vector has no neighbours: derivatives 0, as in the reference interpreter)
    "#define rsx_ddy(v) ((v) * 0.0)\n"
    "#define RSX_OUT_FULL(k, v) Out[g_t * 129u + (k)] = (v)\n"
    "#define RSX_OUT_HALF(k, v) Out[g_t * 129u + 64u + (k)] = (v)\n"
    "%s\n"
    "[numthreads(64, 1, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n{\n"
    "    uint t = id.x;\n    if (t >= count) return;\n    g_t = t;\n    g_killed = false;\n"
    "    float4 f[16];\n    [unroll] for (uint k = 0; k < 16u; k++) f[k] = In[t * 16u + k];\n"
    "    rsx_fp(f);\n    Out[t * 129u + 128u] = float4(g_killed ? 1.0 : 0.0, 0.0, 0.0, 0.0);\n}\n";

std::string format_harness(const char* tmpl, const std::string& generated) {
    std::string t = tmpl;
    size_t at = t.find("%s");
    return std::string(kHarnessCommon) + t.substr(0, at) + generated + t.substr(at + 2);
}

// --- minimal D3D12 compute runner ---------------------------------------------------------
struct Gpu {
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    u64 fence_value = 0;
    ID3D12RootSignature* root = nullptr;
    std::string adapter;

    bool init(bool warp) {
        IDXGIFactory6* factory = nullptr;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;
        IDXGIAdapter1* a = nullptr;
        if (warp ? FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&a)))
                 : FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a))))
            return false;
        DXGI_ADAPTER_DESC1 desc;
        a->GetDesc1(&desc);
        char name[128];
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof name, nullptr, nullptr);
        adapter = name;
        if (FAILED(D3D12CreateDevice(a, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return false;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return false;
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))) return false;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list)))) return false;
        list->Close();
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        D3D12_ROOT_PARAMETER params[4]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[0].Descriptor.ShaderRegister = 0;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor.ShaderRegister = 1;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].Descriptor.ShaderRegister = 0;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[3].Constants.ShaderRegister = 0;
        params[3].Constants.Num32BitValues = 2;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 4;
        rd.pParameters = params;
        ID3DBlob *blob = nullptr, *err = nullptr;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
        HRESULT hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
        blob->Release();
        return SUCCEEDED(hr);
    }

    ID3D12Resource* buffer(size_t size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heap;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = std::max<size_t>(size, 256);
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = flags;
        ID3D12Resource* r = nullptr;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
        return r;
    }

    ID3D12Resource* upload(const std::vector<float>& data) {
        ID3D12Resource* r = buffer(data.size() * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
        void* p = nullptr;
        r->Map(0, nullptr, &p);
        std::memcpy(p, data.data(), data.size() * 4);
        r->Unmap(0, nullptr);
        return r;
    }

    std::string run(const std::vector<u8>& cs, const std::vector<float>& in, const std::vector<float>& consts, u32 count,
                    u32 branch_bits, size_t out_floats, std::vector<float>& out) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root;
        pd.CS = {cs.data(), cs.size()};
        ID3D12PipelineState* pso = nullptr;
        if (FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) return "CreateComputePipelineState failed";
        ID3D12Resource* in_buf = upload(in);
        ID3D12Resource* const_buf = upload(consts.empty() ? std::vector<float>(4) : consts);
        ID3D12Resource* out_buf = buffer(out_floats * 4, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ID3D12Resource* rb = buffer(out_floats * 4, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
        alloc->Reset();
        list->Reset(alloc, pso);
        list->SetComputeRootSignature(root);
        list->SetComputeRootShaderResourceView(0, in_buf->GetGPUVirtualAddress());
        list->SetComputeRootShaderResourceView(1, const_buf->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(2, out_buf->GetGPUVirtualAddress());
        u32 params[2] = {count, branch_bits};
        list->SetComputeRoot32BitConstants(3, 2, params, 0);
        list->Dispatch((count + 63) / 64, 1, 1);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = out_buf;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        list->CopyBufferRegion(rb, 0, out_buf, 0, out_floats * 4);
        list->Close();
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, ++fence_value);
        fence->SetEventOnCompletion(fence_value, event);
        WaitForSingleObject(event, INFINITE);
        std::string result;
        if (dev->GetDeviceRemovedReason() != S_OK) result = "GPU device removed";
        else {
            void* p = nullptr;
            D3D12_RANGE range{0, out_floats * 4};
            rb->Map(0, &range, &p);
            out.assign(static_cast<float*>(p), static_cast<float*>(p) + out_floats);
            rb->Unmap(0, nullptr);
        }
        for (IUnknown* u : {static_cast<IUnknown*>(pso), static_cast<IUnknown*>(in_buf), static_cast<IUnknown*>(const_buf),
                            static_cast<IUnknown*>(out_buf), static_cast<IUnknown*>(rb)})
            u->Release();
        return result;
    }
};

// GPU and reference agree: same NaN-ness, same infinities, or close in value. fp16 results
// are 11-bit; transcendental functions are approximations on the GPU.
bool close(float gpu, float ref) {
    if (std::bit_cast<u32>(gpu) == std::bit_cast<u32>(ref)) return true;  // (packed words: the bits are the value)
    if (std::isnan(ref) || std::isnan(gpu)) return std::isnan(ref) && std::isnan(gpu);
    if (std::isinf(ref) || std::isinf(gpu)) return gpu == ref || std::fabs(gpu) > 6e4f && std::fabs(ref) > 6e4f && (gpu > 0) == (ref > 0);
    float d = std::fabs(gpu - ref);
    return d <= 2e-3f * std::max(1.0f, std::fabs(ref));
}

// fp16 results: within 8 half-precision ulps (chains of fp16 operations round at every step,
// and the GPU may fuse multiply-adds).
bool close_half(float gpu, float ref) {
    if (std::isnan(ref) || std::isnan(gpu) || std::isinf(ref) || std::isinf(gpu)) return close(gpu, ref);
    float a = std::max(std::fabs(ref), 6.103515625e-05f);
    float ulp = std::ldexp(1.0f, std::ilogb(a) - 10);
    return std::fabs(gpu - ref) <= 8 * ulp || close(gpu, ref);
}

struct Result {
    u32 vectors = 0, mismatched = 0, skipped = 0;  // skipped: the reference produced NaN
    std::string first;
};

} // namespace

int main(int argc, char** argv) {
    std::string dir, only;
    bool disasm = false, show_hlsl = false, decode_only = false, warp = false;
    u32 vectors = 1024;
    s64 forced_bits = -1;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--disasm") disasm = true;
        else if (a == "--hlsl") show_hlsl = true;
        else if (a == "--decode-only") decode_only = true;
        else if (a == "--warp") warp = true;  // software D3D12 device (tells driver bugs from ours)
        else if (a == "--only" && i + 1 < argc) only = argv[++i];
        else if (a == "--vectors" && i + 1 < argc) vectors = u32(std::atoi(argv[++i]));
        else if (a == "--bits" && i + 1 < argc) forced_bits = s64(std::strtoul(argv[++i], nullptr, 0));
        else if (dir.empty()) dir = a;
        else { std::fprintf(stderr, "unknown argument: %s\n", a.c_str()); return 2; }
    }
    if (dir.empty()) {
        std::fprintf(stderr, "usage: rfom-shader-test <dir> [--disasm] [--hlsl] [--only <name>] [--decode-only] [--vectors N]\n");
        return 2;
    }
    std::vector<fs::path> files;
    for (auto& e : fs::directory_iterator(dir)) {
        std::string n = e.path().filename().string();
        if ((n.rfind("vp_", 0) == 0 || n.rfind("fp_", 0) == 0) && e.path().extension() == ".bin" &&
            (only.empty() || n.find(only) != std::string::npos))
            files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());
    Gpu gpu;
    if (!decode_only) {
        if (!gpu.init(warp)) { std::fprintf(stderr, "cannot create a D3D12 device\n"); return 2; }
        std::printf("GPU: %s, %u vectors per program\n", gpu.adapter.c_str(), vectors);
    }
    int failed = 0, vps = 0, fps = 0, branches = 0, aliased = 0, passed = 0;
    u64 total_skipped = 0;
    for (const fs::path& f : files) {
        std::vector<u8> code = read_file(f);
        std::string name = f.filename().string();
        std::string text, error, hlsl;
        const u64 seed = 0x9E3779B97F4A7C15ull ^ std::hash<std::string>{}(name);
        const u32 enough = std::min<u32>(64, vectors);
        Result res;
        if (name[0] == 'v') {
            vps++;
            std::vector<u32> words(code.size() / 4);
            for (size_t k = 0; k < words.size(); k++) words[k] = read_be32(&code[4 * k]);
            rsx::VertexProgram p = rsx::decode_vp(words.data(), words.size() / 4, 0);
            text = rsx::disassemble(p);
            error = p.error;
            if (p.has_branches) branches++;
            // A random constant set can make every vector NaN (e.g. a count below 1 used as a
            // divisor): then retry with other constants.
            for (int attempt = 0; attempt < 4 && error.empty() && !decode_only; attempt++) {
                Rng rng{seed + u64(attempt) * 0x632BE59BD9B4E019ull};
                res = Result{};
                std::vector<float> in(size_t(vectors) * 64), consts(rsx::kVpConstants * 4), out;
                for (float& x : in) x = rng.uniform(-1.5f, 3.0f);
                for (float& x : consts) x = rng.uniform(-2.0f, 2.0f);
                u32 bits = rng.next();
                if (forced_bits >= 0) bits = u32(forced_bits);
                hlsl = rsx::hlsl_vp(p, bits);
                std::vector<u8> cs;
                std::string msgs;
                hlsl = format_harness(kVpHarness, hlsl);
                if (!rsx::compile_hlsl(hlsl, "main", "cs_5_1", cs, msgs)) error = "FXC: " + msgs;
                else {
                    error = gpu.run(cs, in, consts, vectors, bits, size_t(vectors) * 64, out);
                    for (u32 t = 0; t < vectors && error.empty(); t++) {
                        rsx::VpRun run;
                        std::memcpy(run.in, &in[size_t(t) * 64], sizeof run.in);
                        run.constants = reinterpret_cast<const float(*)[4]>(consts.data());
                        run.branch_bits = bits;
                        if (std::string e = rsx::run_vp(p, run); !e.empty()) { error = "interpreter: " + e; break; }
                        if (run.nonfinite) { res.skipped++; continue; }
                        res.vectors++;
                        bool bad = false;
                        for (u32 o = 0; o < 16 && !bad; o++) {
                            if (!(run.outputs_written >> o & 1)) continue;
                            for (int k = 0; k < 4; k++) {
                                float g = out[size_t(t) * 64 + o * 4 + k], r = run.out[o][k];
                                if (!close(g, r)) {
                                    bad = true;
                                    if (res.first.empty()) {
                                        char buf[160];
                                        std::snprintf(buf, sizeof buf, "vector %u o[%u].%c: gpu %.9g, reference %.9g", t, o, "xyzw"[k], g, r);
                                        res.first = buf;
                                    }
                                    break;
                                }
                            }
                        }
                        if (bad) res.mismatched++;
                    }
                }
                if (res.vectors >= enough) break;
            }
        } else {
            fps++;
            rsx::FragmentProgram p = rsx::decode_fp(code.data(), code.size());
            text = rsx::disassemble(p);
            error = p.error;
            if (error.empty() && p.size != code.size()) error = "decoded size " + std::to_string(p.size) + " of " + std::to_string(code.size());
            bool alias = p.alias_reads > 0;
            if (alias) aliased++;
            for (int attempt = 0; attempt < 4 && error.empty() && !decode_only; attempt++) {
                Rng rng{seed + u64(attempt) * 0x632BE59BD9B4E019ull};
                res = Result{};
                // The inline constants are patched by the game per draw: test with random ones.
                std::vector<float> consts(std::max<u32>(1, p.constants) * 4);
                for (float& x : consts) x = rng.uniform(-2.0f, 2.0f);
                for (rsx::FpInsn& in : p.insns)
                    if (in.src[0].file == rsx::RegFile::Const || in.src[1].file == rsx::RegFile::Const || in.src[2].file == rsx::RegFile::Const)
                        std::memcpy(in.constant, &consts[in.const_slot * 4], 16);
                hlsl = rsx::hlsl_fp(p, alias);
                std::vector<u8> cs;
                std::string msgs;
                hlsl = format_harness(kFpHarness, hlsl);
                if (!rsx::compile_hlsl(hlsl, "main", "cs_5_1", cs, msgs)) error = "FXC: " + msgs;
                else {
                    std::vector<float> in(size_t(vectors) * 64), out;
                    for (float& x : in) x = rng.uniform(-1.5f, 1.5f);
                    error = gpu.run(cs, in, consts, vectors, 0, size_t(vectors) * kFpOutStride * 4, out);
                    for (u32 t = 0; t < vectors && error.empty(); t++) {
                        rsx::FpRun run;
                        std::memcpy(run.attr, &in[size_t(t) * 64], sizeof run.attr);
                        run.sample = test_texture;
                        run.alias = alias;
                        if (std::string e = rsx::run_fp(p, run); !e.empty()) { error = "interpreter: " + e; break; }
                        if (run.nonfinite) { res.skipped++; continue; }
                        res.vectors++;
                        const float* g = &out[size_t(t) * kFpOutStride * 4];
                        bool bad = (g[128 * 4] != 0) != run.killed;
                        if (bad && res.first.empty()) res.first = "vector " + std::to_string(t) + ": kill differs";
                        for (u32 view = 0; view < 2 && !bad && !run.killed; view++) {
                            u64 written = view ? run.half_written : run.full_written;
                            for (u32 r = 0; r < 64 && !bad; r++) {
                                if (!(written >> r & 1)) continue;
                                for (int k = 0; k < 4; k++) {
                                    float gv = g[(view * 64 + r) * 4 + k], rv = view ? run.half[r][k] : run.full[r][k];
                                    if (!(view ? close_half(gv, rv) : close(gv, rv))) {
                                        bad = true;
                                        if (res.first.empty()) {
                                            char buf[160];
                                            std::snprintf(buf, sizeof buf, "vector %u %c%u.%c: gpu %.9g, reference %.9g", t, view ? 'H' : 'R', r,
                                                          "xyzw"[k], gv, rv);
                                            res.first = buf;
                                        }
                                        break;
                                    }
                                }
                            }
                        }
                        if (bad) res.mismatched++;
                    }
                }
                if (res.vectors >= enough) break;
            }
        }
        // Enough vectors must be comparable for the program to count as checked.
        if (error.empty() && !decode_only && res.vectors < enough)
            error = "only " + std::to_string(res.vectors) + " of " + std::to_string(vectors) + " vectors without NaN";
        total_skipped += res.skipped;
        bool ok = error.empty() && res.mismatched == 0;
        if (ok) passed++;
        else failed++;
        if (disasm) std::printf("== %s\n%s\n", name.c_str(), text.c_str());
        if (show_hlsl && !hlsl.empty()) std::printf("== %s (HLSL)\n%s\n", name.c_str(), hlsl.c_str());
        if (!error.empty()) std::printf("FAIL %s: %s\n", name.c_str(), error.c_str());
        else if (res.mismatched)
            std::printf("FAIL %s: %u of %u vectors differ (first: %s)\n", name.c_str(), res.mismatched, res.vectors, res.first.c_str());
    }
    std::printf("%d vertex programs (%d with branches), %d fragment programs (%d with R/H aliasing): %d passed, %d failed"
                " (%llu vectors with NaN in the reference skipped)\n", vps, branches, fps, aliased, passed, failed,
                (unsigned long long)total_skipped);
    return failed ? 1 : 0;
}
