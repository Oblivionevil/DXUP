// A Heroes of the Storm frame at 4K on the GPU, built from the parts DXUP's GPU
// profile of the game shows: a 2048x2048 sun shadow map, a G-buffer pass into
// three targets (RGBA16F color) with D24S8 depth, local lights added to the
// color target (optionally each with its own shadow map), blended particles,
// effects that read the color target right after drawing into it (render
// target -> shader resource -> render target, about 100 times a frame in the
// game), then bloom and tone mapping into an RGBA8 target.
//
// Counts and formats are options, so a calm moment and a teamfight can be
// compared, and the same run with Windows' Direct3D 11, DXUP and DXVK (on
// Windows or Linux) shows which part of the frame a driver makes expensive.
// GPU time of each part comes from timestamp queries; the frame is recorded
// behind a lead-in pass that keeps the GPU busy, so the CPU's draw calls never
// leave the GPU waiting inside the measured parts.
//
//   hots_frame_sim.exe [light|heavy|both|sweep|base] [key=value ...]
//     both: light, then heavy; sweep: the cost of one more light, particle
//     layer, round..., and of the color target's format
//     w=3840 h=2160 frames=100 warm=20 spin=2 (lead-in ms)
//     hdr=rgba16f|r11g11b10f|rgba8 depth=d24s8|d32f
//     opaque=2 (full-screen layers of G-buffer geometry, 64 draws each) suncasters=189
//     lights=N lightsize=0.25 (radius, share of the screen height)
//     shadows=0|1 faces=1|6 shadowsize=512 casters=24 (draws per shadow map) taps=12
//     particles=N psize=0.15 (share of the screen height, 1 = full screen) soft=0|1
//     rounds=N rsize=0.1 (draw into the color target, then read it in another target)
//     post=0|1 out=results.csv (appends one line per run)
// The shaders are compiled once (d3dcompiler_47.dll) and kept in
// hots_frame_sim.shaders next to the executable: copy that file along and the
// program needs no shader compiler (Wine).
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

template<typename T>
class ComPtr {
public:
  ComPtr() = default;
  ComPtr(const ComPtr& other) : m_ptr(other.m_ptr) { if (m_ptr) m_ptr->AddRef(); }
  ComPtr& operator=(const ComPtr& other) {
    if (other.m_ptr) other.m_ptr->AddRef();
    reset();
    m_ptr = other.m_ptr;
    return *this;
  }
  ~ComPtr() { reset(); }
  void reset() { if (m_ptr) m_ptr->Release(); m_ptr = nullptr; }
  T* Get() const { return m_ptr; }
  T** GetAddressOf() { reset(); return &m_ptr; }
  T* operator->() const { return m_ptr; }
  explicit operator bool() const { return m_ptr != nullptr; }
private:
  T* m_ptr = nullptr;
};

namespace {

  struct Options {
    std::string scene = "heavy";
    int w = 3840, h = 2160, frames = 100, warm = 20;
    double spinMs = 2.0;
    std::string hdr = "rgba16f", depth = "d24s8";
    int opaque = 2, bands = 64, sunCasters = 189;
    int lights = 0;
    double lightSize = 0.25;
    int shadows = 0, faces = 1, shadowSize = 512, casters = 24, taps = 12;
    int particles = 0;
    double psize = 0.15;
    int soft = 1;
    int rounds = 0;
    double rsize = 0.1;
    int post = 1;
    std::string out;
  };

  // A calm moment and a teamfight. The counts are a model, not a measurement
  // of the game: change them with key=value.
  void applyScene(Options& o, const std::string& scene) {
    o.scene = scene;
    if (scene == "light") {
      o.lights = 8; o.shadows = 0; o.particles = 40; o.psize = 0.12; o.rounds = 100;
    } else if (scene == "heavy") {
      o.lights = 48; o.shadows = 1; o.particles = 400; o.psize = 0.25; o.rounds = 300;
    } else {
      o.lights = 0; o.shadows = 0; o.particles = 0; o.rounds = 0;
    }
  }

  const char* kParts[] = { "shadows", "gbuffer", "lights", "particles", "rounds", "post" };
  constexpr int kPartCount = 6;

  struct Instance { float rect[4]; float param[4]; float extra[4]; };

  struct Rng {
    uint32_t s;
    explicit Rng(uint32_t seed) : s(seed) { }
    float next() { s = s * 1664525u + 1013904223u; return float(s >> 8) * (1.0f / 16777216.0f); }
    float range(float a, float b) { return a + (b - a) * next(); }
  };

  // ---------------------------------------------------------------- shaders

  const char* kVs = R"(
struct VSIn { float4 rect : RECT; float4 param : PARAM; float4 extra : EXTRA; uint vid : SV_VertexID; };
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; nointerpolation float4 param : TEXCOORD1; nointerpolation float4 extra : TEXCOORD2; };
VSOut main(VSIn i) {
  float2 c = float2(float(i.vid & 1u), float(i.vid >> 1));
  VSOut o;
  o.pos = float4(lerp(i.rect.xy, i.rect.zw, c), i.param.x, 1.0f);
  o.uv = c;
  o.param = i.param;
  o.extra = i.extra;
  return o;
}
)";

  const char* kPsCommon = R"(
cbuffer Frame : register(b0) { float4 screen; float4 shadowInfo; float4 spinInfo; };
struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; nointerpolation float4 param : TEXCOORD1; nointerpolation float4 extra : TEXCOORD2; };
SamplerState anisoWrap : register(s0);
SamplerComparisonState shadowCmp : register(s1);
SamplerState linearClamp : register(s2);
)";

  const char* kPsSpin = R"(
float4 main(PSIn i) : SV_Target {
  float4 a = float4(i.pos.xy * 0.001f, 0.3f, 0.7f);
  uint n = (uint)spinInfo.x;
  [loop] for (uint k = 0; k < n; k++)
    a = frac(a * 1.618f + a.yzwx * 0.5f);
  return a;
}
)";

  const char* kPsCaster = R"(
float4 main(PSIn i) : SV_Target { return float4(i.param.yzw, 1.0f); }
)";

  const char* kPsGbuffer = R"(
Texture2D albedoTex : register(t0);
Texture2D normalTex : register(t1);
Texture2D<float> sunShadow : register(t2);
struct GOut { float4 color : SV_Target0; float4 normal : SV_Target1; float2 depth : SV_Target2; };
GOut main(PSIn i) {
  float2 uv = i.pos.xy * (1.0f / 384.0f) + i.param.yz;
  float4 a = albedoTex.Sample(anisoWrap, uv);
  float3 n = normalTex.Sample(anisoWrap, uv * 1.7f).xyz * 2.0f - 1.0f;
  n = normalize(n + float3(0.0f, 0.0f, 1.5f));
  float2 suv = i.pos.xy * screen.zw;
  float lit = 0.0f;
  [unroll] for (int t = 0; t < 4; t++) {
    float2 o = float2((t & 1) ? 1.0f : -1.0f, (t & 2) ? 1.0f : -1.0f) * (1.0f / 2048.0f);
    lit += sunShadow.SampleCmpLevelZero(shadowCmp, suv + o, i.pos.z - 0.002f);
  }
  lit *= 0.25f;
  float ndl = saturate(dot(n, normalize(float3(0.3f, 0.5f, 0.8f))));
  GOut o;
  o.color = float4(a.rgb * (0.15f + 0.85f * ndl * lit), 1.0f);
  o.normal = float4(n * 0.5f + 0.5f, a.a);
  o.depth = float2(i.pos.z * 100.0f, i.param.w);
  return o;
}
)";

  const char* kPsLight = R"(
Texture2D normalRT : register(t0);
Texture2D<float2> depthRT : register(t1);
Texture2D<float> atlas : register(t2);
float4 main(PSIn i) : SV_Target {
  int3 p = int3(int2(i.pos.xy), 0);
  float3 n = normalRT.Load(p).xyz * 2.0f - 1.0f;
  float d = depthRT.Load(p).x;
  float2 ndc = float2(i.pos.x * screen.z * 2.0f - 1.0f, 1.0f - i.pos.y * screen.w * 2.0f);
  float2 toLight = (i.param.yz - ndc) * float2(screen.x * screen.w, 1.0f);
  float dist = length(toLight) / i.extra.x;
  float att = saturate(1.0f - dist * dist);
  float3 l = normalize(float3(toLight, 0.25f));
  float ndl = saturate(dot(n, l));
  float shadow = 1.0f;
  if (shadowInfo.w > 0.0f) {
    float2 suv = i.extra.zw + i.uv * shadowInfo.z;
    float sum = 0.0f;
    uint taps = (uint)shadowInfo.x;
    [loop] for (uint t = 0; t < taps; t++) {
      float angle = float(t) * 2.39996f;
      float2 o = float2(cos(angle), sin(angle)) * (1.0f + float(t) * 0.25f) * shadowInfo.y;
      sum += atlas.SampleCmpLevelZero(shadowCmp, suv + o, saturate(d * 0.01f));
    }
    shadow = sum / max(float(taps), 1.0f);
  }
  return float4(i.extra.y * att * ndl * shadow * float3(1.0f, 0.8f, 0.6f), 0.0f);
}
)";

  const char* kPsParticle = R"(
Texture2D particleTex : register(t0);
Texture2D<float2> depthRT : register(t1);
float4 main(PSIn i) : SV_Target {
  float4 t = particleTex.Sample(linearClamp, i.uv);
  float alpha = t.a * i.param.y;
#if SOFT
  float sceneDepth = depthRT.Load(int3(int2(i.pos.xy), 0)).x;
  alpha *= saturate((sceneDepth - i.pos.z * 100.0f) * 0.25f);
#endif
  return float4(t.rgb * i.extra.rgb, alpha);
}
)";

  const char* kPsRoundWrite = R"(
float4 main(PSIn i) : SV_Target { return float4(i.extra.rgb * 0.05f, 0.0f); }
)";

  const char* kPsRoundRead = R"(
Texture2D hdr : register(t0);
float4 main(PSIn i) : SV_Target {
  float2 uv = i.pos.xy * screen.zw + (i.uv - 0.5f) * 0.02f;
  return float4(hdr.Sample(linearClamp, uv).rgb * 0.5f, 1.0f);
}
)";

  const char* kPsDown = R"(
Texture2D src : register(t0);
float4 main(PSIn i) : SV_Target {
  int2 p = int2(i.pos.xy) * 2;
  return 0.25f * (src.Load(int3(p, 0)) + src.Load(int3(p + int2(1, 0), 0))
    + src.Load(int3(p + int2(0, 1), 0)) + src.Load(int3(p + int2(1, 1), 0)));
}
)";

  const char* kPsBlur = R"(
Texture2D src : register(t0);
float4 main(PSIn i) : SV_Target {
  static const float w[5] = { 0.227f, 0.195f, 0.122f, 0.054f, 0.016f };
  int2 p = int2(i.pos.xy);
  int2 dir = AXIS ? int2(0, 1) : int2(1, 0);
  float4 s = src.Load(int3(p, 0)) * w[0];
  [unroll] for (int k = 1; k < 5; k++)
    s += (src.Load(int3(p + dir * k, 0)) + src.Load(int3(p - dir * k, 0))) * w[k];
  return s;
}
)";

  const char* kPsTonemap = R"(
Texture2D hdr : register(t0);
Texture2D bloom : register(t1);
float4 main(PSIn i) : SV_Target {
  float3 c = hdr.Load(int3(int2(i.pos.xy), 0)).rgb + bloom.Sample(linearClamp, i.pos.xy * screen.zw).rgb * 0.3f;
  c = saturate((c * (2.51f * c + 0.03f)) / (c * (2.43f * c + 0.59f) + 0.14f));
  return float4(c, 1.0f);
}
)";

  struct ShaderDef { const char* name; bool vertex; const char* source; const char* define; const char* value; };
  const ShaderDef kShaders[] = {
    { "vs_quad", true, kVs, nullptr, nullptr },
    { "ps_spin", false, kPsSpin, nullptr, nullptr },
    { "ps_caster", false, kPsCaster, nullptr, nullptr },
    { "ps_gbuffer", false, kPsGbuffer, nullptr, nullptr },
    { "ps_light", false, kPsLight, nullptr, nullptr },
    { "ps_particle", false, kPsParticle, "SOFT", "0" },
    { "ps_particle_soft", false, kPsParticle, "SOFT", "1" },
    { "ps_round_write", false, kPsRoundWrite, nullptr, nullptr },
    { "ps_round_read", false, kPsRoundRead, nullptr, nullptr },
    { "ps_down", false, kPsDown, nullptr, nullptr },
    { "ps_blur_h", false, kPsBlur, "AXIS", "0" },
    { "ps_blur_v", false, kPsBlur, "AXIS", "1" },
    { "ps_tonemap", false, kPsTonemap, nullptr, nullptr },
  };

  std::wstring exeDir() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dir(path);
    const size_t slash = dir.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : dir.substr(0, slash);
  }

  std::string narrow(const wchar_t* text) {
    char buffer[512] = {};
    WideCharToMultiByte(CP_UTF8, 0, text, -1, buffer, sizeof(buffer) - 1, nullptr, nullptr);
    return buffer;
  }

  uint64_t sourceHash() {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](const char* text) {
      for (; text && *text; text++)
        h = (h ^ uint8_t(*text)) * 1099511628211ull;
      h = (h ^ 0xff) * 1099511628211ull;
    };
    mix(kPsCommon);
    for (const ShaderDef& s : kShaders) {
      mix(s.name);
      mix(s.source);
      mix(s.define);
      mix(s.value);
    }
    return h;
  }

  // Compiled shaders: from hots_frame_sim.shaders when it matches the
  // sources, else compiled with d3dcompiler_47.dll and written there.
  bool loadShaders(std::map<std::string, std::vector<uint8_t>>& blobs, std::string& error) {
    const std::wstring path = exeDir() + L"\\hots_frame_sim.shaders";
    const uint64_t hash = sourceHash();
    if (FILE* f = _wfopen(path.c_str(), L"rb")) {
      uint64_t fileHash = 0;
      uint32_t count = 0;
      bool ok = fread(&fileHash, 8, 1, f) == 1 && fread(&count, 4, 1, f) == 1 && fileHash == hash;
      for (uint32_t i = 0; ok && i < count; i++) {
        uint32_t nameSize = 0, size = 0;
        ok = fread(&nameSize, 4, 1, f) == 1 && nameSize < 256;
        std::string name(nameSize, '\0');
        ok = ok && fread(&name[0], 1, nameSize, f) == nameSize && fread(&size, 4, 1, f) == 1 && size < (1u << 24);
        std::vector<uint8_t> data(size);
        ok = ok && fread(data.data(), 1, size, f) == size;
        if (ok)
          blobs[name] = std::move(data);
      }
      fclose(f);
      if (ok && blobs.size() == sizeof(kShaders) / sizeof(kShaders[0]))
        return true;
      blobs.clear();
    }
    HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = compiler ? reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    if (!compile) {
      error = "no hots_frame_sim.shaders for these shaders and no d3dcompiler_47.dll to compile them";
      return false;
    }
    for (const ShaderDef& s : kShaders) {
      std::string source = s.vertex ? std::string(s.source) : std::string(kPsCommon) + s.source;
      D3D_SHADER_MACRO macros[2] = { { s.define, s.value }, { nullptr, nullptr } };
      ComPtr<ID3DBlob> code, messages;
      HRESULT hr = compile(source.data(), source.size(), s.name, s.define ? macros : nullptr, nullptr, "main",
        s.vertex ? "vs_5_0" : "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.GetAddressOf(), messages.GetAddressOf());
      if (FAILED(hr)) {
        error = std::string("compiling ") + s.name + " failed: "
          + (messages ? std::string(static_cast<const char*>(messages->GetBufferPointer()), messages->GetBufferSize()) : "?");
        return false;
      }
      const uint8_t* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
      blobs[s.name] = std::vector<uint8_t>(bytes, bytes + code->GetBufferSize());
    }
    if (FILE* f = _wfopen(path.c_str(), L"wb")) {
      const uint32_t count = uint32_t(blobs.size());
      fwrite(&hash, 8, 1, f);
      fwrite(&count, 4, 1, f);
      for (const auto& [name, data] : blobs) {
        const uint32_t nameSize = uint32_t(name.size()), size = uint32_t(data.size());
        fwrite(&nameSize, 4, 1, f);
        fwrite(name.data(), 1, nameSize, f);
        fwrite(&size, 4, 1, f);
        fwrite(data.data(), 1, size, f);
      }
      fclose(f);
    }
    return true;
  }

  // Which Direct3D 11 this process runs on: DXUP and DXVK name their config
  // files in their code, Windows' own names neither.
  std::string runtimeName() {
    HMODULE module = GetModuleHandleW(L"d3d11.dll");
    if (!module)
      return "?";
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(module, path, MAX_PATH);
    const uint8_t* base = reinterpret_cast<const uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const size_t size = nt->OptionalHeader.SizeOfImage;
    bool dxup = false, dxvk = false;
    // As narrow and as UTF-16 text.
    auto contains = [](const uint8_t* a, const uint8_t* b, const char* text) {
      const size_t n = std::strlen(text);
      if (std::search(a, b, text, text + n) != b)
        return true;
      std::vector<uint8_t> wide;
      for (size_t i = 0; i < n; i++) {
        wide.push_back(uint8_t(text[i]));
        wide.push_back(0);
      }
      return std::search(a, b, wide.begin(), wide.end()) != b;
    };
    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ
      | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    for (size_t offset = 0; offset < size;) {
      MEMORY_BASIC_INFORMATION info = {};
      if (!VirtualQuery(base + offset, &info, sizeof(info)) || !info.RegionSize)
        break;
      const size_t end = std::min(size, size_t(static_cast<const uint8_t*>(info.BaseAddress) - base) + size_t(info.RegionSize));
      if (info.State == MEM_COMMIT && (info.Protect & kReadable) && !(info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
        const uint8_t* a = base + offset;
        const uint8_t* b = base + end;
        dxup = dxup || contains(a, b, "dxup.conf");
        dxvk = dxvk || contains(a, b, "dxvk.conf");
      }
      offset = end;
    }
    std::string name = dxup ? "DXUP" : dxvk ? "DXVK" : "Windows' Direct3D 11";
    using WineVersion = const char* (CDECL*)();
    if (auto wine = reinterpret_cast<WineVersion>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version"))) {
      if (!dxup && !dxvk)
        name = "Wine's Direct3D 11";
      name += std::string(" on Wine ") + wine();
    }
    return name + " (" + narrow(path) + ")";
  }

  DXGI_FORMAT hdrFormat(const std::string& name) {
    if (name == "r11g11b10f") return DXGI_FORMAT_R11G11B10_FLOAT;
    if (name == "rgba8") return DXGI_FORMAT_R8G8B8A8_UNORM;
    return DXGI_FORMAT_R16G16B16A16_FLOAT;
  }

  double median(std::vector<double> v, double q = 0.5) {
    if (v.empty())
      return 0.0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(q * double(v.size())))];
  }

  struct Texture {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11DepthStencilView> dsv;
    UINT width = 0, height = 0;
  };

  struct Batch { UINT first = 0, count = 0; };

  struct Result {
    std::vector<double> parts[kPartCount];
    std::vector<double> total;
    double part(int i, double q = 0.5) const { return median(parts[i], q); }
  };

  class Sim {
  public:
    bool init(std::string& error) {
      const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
      HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
        m_device.GetAddressOf(), nullptr, m_context.GetAddressOf());
      if (FAILED(hr)) {
        error = "D3D11CreateDevice failed";
        return false;
      }
      ComPtr<IDXGIDevice> dxgiDevice;
      ComPtr<IDXGIAdapter> adapter;
      DXGI_ADAPTER_DESC desc = {};
      if (SUCCEEDED(m_device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(dxgiDevice.GetAddressOf())))
       && SUCCEEDED(dxgiDevice->GetAdapter(adapter.GetAddressOf())) && SUCCEEDED(adapter->GetDesc(&desc)))
        m_adapter = narrow(desc.Description);
      std::map<std::string, std::vector<uint8_t>> blobs;
      if (!loadShaders(blobs, error))
        return false;
      const auto& vs = blobs["vs_quad"];
      hr = m_device->CreateVertexShader(vs.data(), vs.size(), nullptr, m_vs.GetAddressOf());
      const D3D11_INPUT_ELEMENT_DESC elements[] = {
        { "RECT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
        { "PARAM", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
        { "EXTRA", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
      };
      if (SUCCEEDED(hr))
        hr = m_device->CreateInputLayout(elements, 3, vs.data(), vs.size(), m_layout.GetAddressOf());
      for (const ShaderDef& s : kShaders) {
        if (s.vertex || FAILED(hr))
          continue;
        const auto& code = blobs[s.name];
        hr = m_device->CreatePixelShader(code.data(), code.size(), nullptr, m_ps[s.name].GetAddressOf());
      }
      if (FAILED(hr)) {
        error = "creating shaders failed";
        return false;
      }

      D3D11_RASTERIZER_DESC raster = {};
      raster.FillMode = D3D11_FILL_SOLID;
      raster.CullMode = D3D11_CULL_NONE;
      raster.DepthClipEnable = TRUE;
      m_device->CreateRasterizerState(&raster, m_raster.GetAddressOf());
      D3D11_DEPTH_STENCIL_DESC ds = {};
      ds.DepthEnable = TRUE;
      ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
      ds.DepthFunc = D3D11_COMPARISON_LESS;
      m_device->CreateDepthStencilState(&ds, m_depthWrite.GetAddressOf());
      ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
      ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
      m_device->CreateDepthStencilState(&ds, m_depthTest.GetAddressOf());
      ds.DepthEnable = FALSE;
      m_device->CreateDepthStencilState(&ds, m_depthOff.GetAddressOf());
      D3D11_BLEND_DESC blend = {};
      blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      m_device->CreateBlendState(&blend, m_opaque.GetAddressOf());
      blend.RenderTarget[0].BlendEnable = TRUE;
      blend.RenderTarget[0].SrcBlend = blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
      blend.RenderTarget[0].DestBlend = blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
      blend.RenderTarget[0].BlendOp = blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
      m_device->CreateBlendState(&blend, m_additive.GetAddressOf());
      blend.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
      blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
      blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
      blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
      m_device->CreateBlendState(&blend, m_alpha.GetAddressOf());
      D3D11_SAMPLER_DESC sampler = {};
      sampler.Filter = D3D11_FILTER_ANISOTROPIC;
      sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
      sampler.MaxAnisotropy = 8;
      sampler.MaxLOD = D3D11_FLOAT32_MAX;
      m_device->CreateSamplerState(&sampler, m_samplers[0].GetAddressOf());
      sampler.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
      sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      sampler.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
      sampler.MaxAnisotropy = 1;
      m_device->CreateSamplerState(&sampler, m_samplers[1].GetAddressOf());
      sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
      sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
      m_device->CreateSamplerState(&sampler, m_samplers[2].GetAddressOf());

      D3D11_BUFFER_DESC cb = { 48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
      if (FAILED(m_device->CreateBuffer(&cb, nullptr, m_frameCb.GetAddressOf()))) {
        error = "constant buffer failed";
        return false;
      }
      D3D11_QUERY_DESC disjoint = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 }, stamp = { D3D11_QUERY_TIMESTAMP, 0 };
      hr = m_device->CreateQuery(&disjoint, m_disjoint.GetAddressOf());
      for (auto& q : m_stamps)
        if (SUCCEEDED(hr))
          hr = m_device->CreateQuery(&stamp, q.GetAddressOf());
      if (FAILED(hr) || !createSourceTextures(error)) {
        if (error.empty())
          error = "queries failed";
        return false;
      }
      return true;
    }

    const std::string& adapter() const { return m_adapter; }

    // Runs warm + frames frames of the options' scene and returns each
    // part's GPU time (ms) per measured frame.
    bool run(const Options& o, Result& result, std::string& error) {
      if (!prepare(o, error))
        return false;
      result = Result();
      for (int frame = 0; frame < o.warm + o.frames; frame++) {
        record(o);
        double stamps[kPartCount + 1];
        if (!readStamps(kPartCount + 1, stamps))
          continue;
        if (frame < o.warm)
          continue;
        for (int i = 0; i < kPartCount; i++)
          result.parts[i].push_back(stamps[i + 1] - stamps[i]);
        result.total.push_back(stamps[kPartCount] - stamps[0]);
      }
      if (result.total.empty()) {
        error = "no frame without a disjoint timestamp";
        return false;
      }
      return true;
    }

  private:
    bool createSourceTextures(std::string& error) {
      // Albedo and normal map (mip chains, as game textures have) and a
      // round particle sprite.
      auto make = [&](UINT size, auto pixel, Texture& t) {
        std::vector<uint32_t> data(size_t(size) * size);
        for (UINT y = 0; y < size; y++)
          for (UINT x = 0; x < size; x++)
            data[size_t(y) * size + x] = pixel(x, y, size);
        D3D11_TEXTURE2D_DESC desc = { size, size, 0, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
          D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_GENERATE_MIPS };
        if (FAILED(m_device->CreateTexture2D(&desc, nullptr, t.texture.GetAddressOf()))
         || FAILED(m_device->CreateShaderResourceView(t.texture.Get(), nullptr, t.srv.GetAddressOf())))
          return false;
        m_context->UpdateSubresource(t.texture.Get(), 0, nullptr, data.data(), size * 4, 0);
        m_context->GenerateMips(t.srv.Get());
        return true;
      };
      Rng rng(7);
      auto noise = [&](UINT, UINT, UINT) {
        const uint32_t r = uint32_t(rng.range(60, 200)), g = uint32_t(rng.range(60, 200)), b = uint32_t(rng.range(40, 160));
        return r | g << 8 | b << 16 | 0xffu << 24;
      };
      auto normals = [&](UINT, UINT, UINT) {
        const uint32_t x = uint32_t(rng.range(96, 160)), y = uint32_t(rng.range(96, 160));
        return x | y << 8 | 230u << 16 | 0xffu << 24;
      };
      auto sprite = [](UINT x, UINT y, UINT size) {
        const float u = (float(x) + 0.5f) / float(size) * 2.0f - 1.0f, v = (float(y) + 0.5f) / float(size) * 2.0f - 1.0f;
        const float a = std::max(0.0f, 1.0f - std::sqrt(u * u + v * v));
        return 255u | 200u << 8 | 140u << 16 | uint32_t(a * 255.0f) << 24;
      };
      if (!make(1024, noise, m_albedo) || !make(1024, normals, m_normalMap) || !make(256, sprite, m_sprite)) {
        error = "source textures failed";
        return false;
      }
      return true;
    }

    bool color(UINT w, UINT h, DXGI_FORMAT format, Texture& t) {
      t = Texture();
      D3D11_TEXTURE2D_DESC desc = { w, h, 1, 1, format, { 1, 0 }, D3D11_USAGE_DEFAULT,
        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0 };
      t.width = w;
      t.height = h;
      return SUCCEEDED(m_device->CreateTexture2D(&desc, nullptr, t.texture.GetAddressOf()))
        && SUCCEEDED(m_device->CreateRenderTargetView(t.texture.Get(), nullptr, t.rtv.GetAddressOf()))
        && SUCCEEDED(m_device->CreateShaderResourceView(t.texture.Get(), nullptr, t.srv.GetAddressOf()));
    }

    bool depth(UINT w, UINT h, DXGI_FORMAT typeless, DXGI_FORMAT view, DXGI_FORMAT read, Texture& t) {
      t = Texture();
      D3D11_TEXTURE2D_DESC desc = { w, h, 1, 1, typeless, { 1, 0 }, D3D11_USAGE_DEFAULT,
        D3D11_BIND_DEPTH_STENCIL | (read != DXGI_FORMAT_UNKNOWN ? D3D11_BIND_SHADER_RESOURCE : 0u), 0, 0 };
      D3D11_DEPTH_STENCIL_VIEW_DESC dsv = {};
      dsv.Format = view;
      dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
      t.width = w;
      t.height = h;
      if (FAILED(m_device->CreateTexture2D(&desc, nullptr, t.texture.GetAddressOf()))
       || FAILED(m_device->CreateDepthStencilView(t.texture.Get(), &dsv, t.dsv.GetAddressOf())))
        return false;
      if (read == DXGI_FORMAT_UNKNOWN)
        return true;
      D3D11_SHADER_RESOURCE_VIEW_DESC srv = {};
      srv.Format = read;
      srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      srv.Texture2D.MipLevels = 1;
      return SUCCEEDED(m_device->CreateShaderResourceView(t.texture.Get(), &srv, t.srv.GetAddressOf()));
    }

    // Targets for the options' size and formats, the instance data of their
    // draws, the frame constants, and the lead-in's length.
    bool prepare(const Options& o, std::string& error) {
      const std::string key = std::to_string(o.w) + "x" + std::to_string(o.h) + o.hdr + o.depth + std::to_string(o.shadowSize);
      if (key != m_targetKey) {
        const UINT w = UINT(o.w), h = UINT(o.h);
        const bool d32 = o.depth == "d32f";
        bool ok = color(w, h, hdrFormat(o.hdr), m_hdr)
          && color(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, m_normal)
          && color(w, h, DXGI_FORMAT_R16G16_FLOAT, m_linear)
          && depth(w, h, d32 ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS,
               d32 ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_UNKNOWN, m_depth)
          && color(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, m_effect)
          && color(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, m_final)
          && color(w / 2, h / 2, DXGI_FORMAT_R16G16B16A16_FLOAT, m_half)
          && color(w / 4, h / 4, DXGI_FORMAT_R16G16B16A16_FLOAT, m_quarterA)
          && color(w / 4, h / 4, DXGI_FORMAT_R16G16B16A16_FLOAT, m_quarterB)
          && color(1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM, m_spin)
          && depth(2048, 2048, DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM, m_sunDepth)
          && depth(4096, 4096, DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_UNORM, m_atlas);
        // The game's sun shadow map has a B5G6R5 color target next to its depth.
        if (ok && !color(2048, 2048, DXGI_FORMAT_B5G6R5_UNORM, m_sunColor))
          ok = color(2048, 2048, DXGI_FORMAT_R8G8B8A8_UNORM, m_sunColor);
        if (!ok) {
          error = "targets failed for " + key;
          m_targetKey.clear();
          return false;
        }
        m_targetKey = key;
        m_spinIterations = 0;
      }

      // Instance data of every draw.
      std::vector<Instance> all;
      Rng rng(1234);
      auto quad = [&](float cx, float cy, float rx, float ry, float z, float p1, float p2, float p3,
                      float e0 = 0, float e1 = 0, float e2 = 0, float e3 = 0) {
        all.push_back({ { cx - rx, cy - ry, cx + rx, cy + ry }, { z, p1, p2, p3 }, { e0, e1, e2, e3 } });
      };
      const float aspect = float(o.h) / float(o.w);
      auto begin = [&](Batch& b) { b.first = UINT(all.size()); };
      auto finish = [&](Batch& b) { b.count = UINT(all.size()) - b.first; };
      begin(m_fullscreen);
      quad(0, 0, 1, 1, 0, 0, 0, 0);
      finish(m_fullscreen);
      begin(m_sun);
      for (int i = 0; i < o.sunCasters; i++) {
        const float s = rng.range(0.03f, 0.12f);
        quad(rng.range(-1, 1), rng.range(-1, 1), s, s, rng.range(0.2f, 0.9f), rng.next(), rng.next(), rng.next());
      }
      finish(m_sun);
      const int maps = o.shadows ? o.lights * std::max(1, o.faces) : 0;
      begin(m_atlasCasters);
      for (int i = 0; i < maps * o.casters; i++) {
        const float s = rng.range(0.08f, 0.25f);
        quad(rng.range(-1, 1), rng.range(-1, 1), s, s, rng.range(0.1f, 0.9f), 0, 0, 0);
      }
      finish(m_atlasCasters);
      begin(m_opaqueDraws);
      for (int layer = 0; layer < o.opaque; layer++) {
        const float z = 0.9f - 0.4f * float(layer) / float(std::max(1, o.opaque - 1));
        for (int band = 0; band < o.bands; band++) {
          const float y0 = -1.0f + 2.0f * float(band) / float(o.bands), y1 = y0 + 2.0f / float(o.bands);
          all.push_back({ { -1, y0, 1, y1 }, { z, rng.next(), rng.next(), rng.next() }, { 0, 0, 0, 0 } });
        }
      }
      finish(m_opaqueDraws);
      const int tilesPerRow = std::max(1, 4096 / std::max(64, o.shadowSize));
      m_tiles.clear();
      for (int i = 0; i < maps; i++) {
        const int tile = i % (tilesPerRow * tilesPerRow);
        m_tiles.push_back({ float((tile % tilesPerRow) * o.shadowSize), float((tile / tilesPerRow) * o.shadowSize) });
      }
      begin(m_lights);
      for (int i = 0; i < o.lights; i++) {
        const float r = float(o.lightSize) * 2.0f;
        const float cx = rng.range(-0.9f, 0.9f), cy = rng.range(-0.9f, 0.9f);
        const auto tile = maps ? m_tiles[size_t(i) * size_t(std::max(1, o.faces)) % m_tiles.size()] : std::pair<float, float>(0.0f, 0.0f);
        quad(cx, cy, r * aspect, r, 0.0f, cx, cy, 0, r, rng.range(0.5f, 1.5f), tile.first / 4096.0f, tile.second / 4096.0f);
      }
      finish(m_lights);
      begin(m_particles);
      for (int i = 0; i < o.particles; i++) {
        const float s = float(o.psize);
        if (s >= 1.0f)
          quad(0, 0, 1, 1, rng.range(0.05f, 0.4f), rng.range(0.3f, 0.8f), 0, 0, rng.next(), rng.next(), rng.next());
        else
          quad(rng.range(-1, 1), rng.range(-1, 1), s * aspect, s, rng.range(0.05f, 0.4f), rng.range(0.3f, 0.8f), 0, 0,
            rng.next(), rng.next(), rng.next());
      }
      finish(m_particles);
      begin(m_rounds);
      for (int i = 0; i < o.rounds; i++) {
        const float s = float(o.rsize);
        if (s >= 1.0f)
          quad(0, 0, 1, 1, 0, 0, 0, 0, rng.next(), rng.next(), rng.next());
        else
          quad(rng.range(-1, 1), rng.range(-1, 1), s * aspect, s, 0, 0, 0, 0, rng.next(), rng.next(), rng.next());
      }
      finish(m_rounds);
      D3D11_BUFFER_DESC desc = { UINT(all.size() * sizeof(Instance)), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
      D3D11_SUBRESOURCE_DATA init = { all.data(), 0, 0 };
      if (FAILED(m_device->CreateBuffer(&desc, &init, m_instances.GetAddressOf()))) {
        error = "instance buffer failed";
        return false;
      }

      // Lead-in long enough to cover recording the frame.
      if (!m_spinIterations) {
        for (m_spinIterations = 64; m_spinIterations < (1u << 20); m_spinIterations *= 2) {
          setConstants(o);
          m_context->Begin(m_disjoint.Get());
          m_context->End(m_stamps[0].Get());
          bindCommon();
          spin();
          m_context->End(m_stamps[1].Get());
          m_context->End(m_disjoint.Get());
          double stamps[2];
          if (!readStamps(2, stamps) || stamps[1] - stamps[0] >= o.spinMs)
            break;
        }
      }
      setConstants(o);
      return true;
    }

    void setConstants(const Options& o) {
      const float constants[12] = {
        float(o.w), float(o.h), 1.0f / float(o.w), 1.0f / float(o.h),
        float(o.taps), 1.0f / 4096.0f, float(o.shadowSize) / 4096.0f, o.shadows ? 1.0f : 0.0f,
        float(m_spinIterations), 0, 0, 0 };
      m_context->UpdateSubresource(m_frameCb.Get(), 0, nullptr, constants, 0, 0);
    }

    void viewport(float x, float y, float w, float h) {
      const D3D11_VIEWPORT v = { x, y, w, h, 0.0f, 1.0f };
      m_context->RSSetViewports(1, &v);
    }

    void unbindSrvs() {
      ID3D11ShaderResourceView* none[4] = {};
      m_context->PSSetShaderResources(0, 4, none);
    }

    void bindCommon() {
      m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      m_context->IASetInputLayout(m_layout.Get());
      ID3D11Buffer* vb = m_instances.Get();
      const UINT stride = sizeof(Instance), offset = 0;
      m_context->IASetVertexBuffers(1, 1, &vb, &stride, &offset);
      m_context->VSSetShader(m_vs.Get(), nullptr, 0);
      m_context->RSSetState(m_raster.Get());
      ID3D11Buffer* cb = m_frameCb.Get();
      m_context->PSSetConstantBuffers(0, 1, &cb);
      ID3D11SamplerState* samplers[3] = { m_samplers[0].Get(), m_samplers[1].Get(), m_samplers[2].Get() };
      m_context->PSSetSamplers(0, 3, samplers);
    }

    void spin() {
      ID3D11RenderTargetView* target = m_spin.rtv.Get();
      m_context->OMSetRenderTargets(1, &target, nullptr);
      viewport(0, 0, 1920, 1080);
      m_context->OMSetBlendState(m_opaque.Get(), nullptr, 0xffffffff);
      m_context->OMSetDepthStencilState(m_depthOff.Get(), 0);
      m_context->PSSetShader(m_ps["ps_spin"].Get(), nullptr, 0);
      m_context->DrawInstanced(4, 1, 0, m_fullscreen.first);
    }

    void draws(const Batch& batch, UINT first, UINT count) {
      for (UINT i = 0; i < count && first + i < batch.count; i++)
        m_context->DrawInstanced(4, 1, 0, batch.first + first + i);
    }

    void record(const Options& o) {
      const float w = float(o.w), h = float(o.h);
      const float black[4] = {}, farDepth[4] = { 100.0f, 0, 0, 0 };
      m_context->Begin(m_disjoint.Get());
      bindCommon();
      spin();
      m_context->Flush();
      m_context->End(m_stamps[0].Get());

      // Sun shadow map, then each local light's (depth only).
      unbindSrvs();
      ID3D11RenderTargetView* sun = m_sunColor.rtv.Get();
      m_context->OMSetRenderTargets(1, &sun, m_sunDepth.dsv.Get());
      m_context->ClearRenderTargetView(sun, black);
      m_context->ClearDepthStencilView(m_sunDepth.dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
      viewport(0, 0, 2048, 2048);
      m_context->OMSetDepthStencilState(m_depthWrite.Get(), 0);
      m_context->PSSetShader(m_ps["ps_caster"].Get(), nullptr, 0);
      draws(m_sun, 0, m_sun.count);
      if (!m_tiles.empty()) {
        m_context->OMSetRenderTargets(0, nullptr, m_atlas.dsv.Get());
        m_context->ClearDepthStencilView(m_atlas.dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
        m_context->PSSetShader(nullptr, nullptr, 0);
        for (size_t t = 0; t < m_tiles.size(); t++) {
          viewport(m_tiles[t].first, m_tiles[t].second, float(o.shadowSize), float(o.shadowSize));
          draws(m_atlasCasters, UINT(t) * UINT(o.casters), UINT(o.casters));
        }
      }
      m_context->End(m_stamps[1].Get());

      // G-buffer: color (RGBA16F in the game), normals, linear depth.
      ID3D11RenderTargetView* gbuffer[3] = { m_hdr.rtv.Get(), m_normal.rtv.Get(), m_linear.rtv.Get() };
      m_context->OMSetRenderTargets(3, gbuffer, m_depth.dsv.Get());
      m_context->ClearRenderTargetView(gbuffer[0], black);
      m_context->ClearRenderTargetView(gbuffer[1], black);
      m_context->ClearRenderTargetView(gbuffer[2], farDepth);
      m_context->ClearDepthStencilView(m_depth.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
      viewport(0, 0, w, h);
      m_context->OMSetBlendState(m_opaque.Get(), nullptr, 0xffffffff);
      m_context->PSSetShader(m_ps["ps_gbuffer"].Get(), nullptr, 0);
      ID3D11ShaderResourceView* gsrv[3] = { m_albedo.srv.Get(), m_normalMap.srv.Get(), m_sunDepth.srv.Get() };
      m_context->PSSetShaderResources(0, 3, gsrv);
      draws(m_opaqueDraws, 0, m_opaqueDraws.count);
      m_context->End(m_stamps[2].Get());

      // Local lights added to the color target.
      unbindSrvs();
      ID3D11RenderTargetView* hdr = m_hdr.rtv.Get();
      m_context->OMSetRenderTargets(1, &hdr, m_depth.dsv.Get());
      m_context->OMSetDepthStencilState(m_depthOff.Get(), 0);
      m_context->OMSetBlendState(m_additive.Get(), nullptr, 0xffffffff);
      m_context->PSSetShader(m_ps["ps_light"].Get(), nullptr, 0);
      ID3D11ShaderResourceView* lsrv[3] = { m_normal.srv.Get(), m_linear.srv.Get(), m_tiles.empty() ? nullptr : m_atlas.srv.Get() };
      m_context->PSSetShaderResources(0, 3, lsrv);
      draws(m_lights, 0, m_lights.count);
      m_context->End(m_stamps[3].Get());

      // Blended particles, depth tested.
      unbindSrvs();
      m_context->OMSetDepthStencilState(m_depthTest.Get(), 0);
      m_context->OMSetBlendState(m_alpha.Get(), nullptr, 0xffffffff);
      m_context->PSSetShader(m_ps[o.soft ? "ps_particle_soft" : "ps_particle"].Get(), nullptr, 0);
      ID3D11ShaderResourceView* psrv[2] = { m_sprite.srv.Get(), m_linear.srv.Get() };
      m_context->PSSetShaderResources(0, 2, psrv);
      draws(m_particles, 0, m_particles.count);
      m_context->End(m_stamps[4].Get());

      // Effects that read the color target right after drawing into it.
      m_context->OMSetDepthStencilState(m_depthOff.Get(), 0);
      ID3D11RenderTargetView* effect = m_effect.rtv.Get();
      ID3D11ShaderResourceView* hdrSrv = m_hdr.srv.Get();
      for (UINT r = 0; r < m_rounds.count; r++) {
        unbindSrvs();
        m_context->OMSetRenderTargets(1, &hdr, m_depth.dsv.Get());
        m_context->OMSetBlendState(m_additive.Get(), nullptr, 0xffffffff);
        m_context->PSSetShader(m_ps["ps_round_write"].Get(), nullptr, 0);
        m_context->DrawInstanced(4, 1, 0, m_rounds.first + r);
        m_context->OMSetRenderTargets(1, &effect, nullptr);
        m_context->OMSetBlendState(m_opaque.Get(), nullptr, 0xffffffff);
        m_context->PSSetShader(m_ps["ps_round_read"].Get(), nullptr, 0);
        m_context->PSSetShaderResources(0, 1, &hdrSrv);
        m_context->DrawInstanced(4, 1, 0, m_rounds.first + r);
      }
      m_context->End(m_stamps[5].Get());

      // Bloom and tone mapping.
      if (o.post) {
        m_context->OMSetBlendState(m_opaque.Get(), nullptr, 0xffffffff);
        auto pass = [&](Texture& target, const char* shader, ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b) {
          unbindSrvs();
          ID3D11RenderTargetView* rtv = target.rtv.Get();
          m_context->OMSetRenderTargets(1, &rtv, nullptr);
          viewport(0, 0, float(target.width), float(target.height));
          m_context->PSSetShader(m_ps[shader].Get(), nullptr, 0);
          ID3D11ShaderResourceView* srvs[2] = { a, b };
          m_context->PSSetShaderResources(0, 2, srvs);
          m_context->DrawInstanced(4, 1, 0, m_fullscreen.first);
        };
        pass(m_half, "ps_down", m_hdr.srv.Get(), nullptr);
        pass(m_quarterA, "ps_down", m_half.srv.Get(), nullptr);
        pass(m_quarterB, "ps_blur_h", m_quarterA.srv.Get(), nullptr);
        pass(m_quarterA, "ps_blur_v", m_quarterB.srv.Get(), nullptr);
        pass(m_final, "ps_tonemap", m_hdr.srv.Get(), m_quarterA.srv.Get());
        unbindSrvs();
      }
      m_context->End(m_stamps[6].Get());
      m_context->End(m_disjoint.Get());
    }

    bool readStamps(int count, double* ms) {
      D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint = {};
      HRESULT hr;
      while ((hr = m_context->GetData(m_disjoint.Get(), &disjoint, sizeof(disjoint), 0)) == S_FALSE)
        YieldProcessor();
      if (hr != S_OK)
        return false;
      UINT64 ticks[kPartCount + 1] = {};
      for (int i = 0; i < count; i++) {
        while ((hr = m_context->GetData(m_stamps[i].Get(), &ticks[i], sizeof(UINT64), 0)) == S_FALSE)
          YieldProcessor();
        if (hr != S_OK)
          return false;
      }
      if (disjoint.Disjoint || !disjoint.Frequency)
        return false;
      for (int i = 0; i < count; i++)
        ms[i] = double(ticks[i] - ticks[0]) * 1000.0 / double(disjoint.Frequency);
      return true;
    }

    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_context;
    std::string m_adapter = "?";
    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11InputLayout> m_layout;
    std::map<std::string, ComPtr<ID3D11PixelShader>> m_ps;
    ComPtr<ID3D11RasterizerState> m_raster;
    ComPtr<ID3D11DepthStencilState> m_depthWrite, m_depthTest, m_depthOff;
    ComPtr<ID3D11BlendState> m_opaque, m_additive, m_alpha;
    ComPtr<ID3D11SamplerState> m_samplers[3];
    ComPtr<ID3D11Buffer> m_frameCb, m_instances;
    ComPtr<ID3D11Query> m_disjoint, m_stamps[kPartCount + 1];
    Texture m_albedo, m_normalMap, m_sprite;
    Texture m_hdr, m_normal, m_linear, m_depth, m_effect, m_final, m_half, m_quarterA, m_quarterB, m_spin, m_sunColor, m_sunDepth, m_atlas;
    std::string m_targetKey;
    UINT m_spinIterations = 0;
    Batch m_fullscreen, m_sun, m_atlasCasters, m_opaqueDraws, m_lights, m_particles, m_rounds;
    std::vector<std::pair<float, float>> m_tiles;
  };

  std::string describe(const Options& o) {
    char text[512];
    snprintf(text, sizeof(text), "%dx%d hdr %s depth %s: opaque %dx%d, lights %d (r %.2f%s), particles %d (%.2f%s), rounds %d (%.2f)%s",
      o.w, o.h, o.hdr.c_str(), o.depth.c_str(), o.opaque, o.bands, o.lights, o.lightSize,
      o.shadows ? (", shadow maps " + std::to_string(o.shadowSize) + " x" + std::to_string(o.faces) + ", "
        + std::to_string(o.casters) + " casters, " + std::to_string(o.taps) + " taps").c_str() : "",
      o.particles, o.psize, o.soft ? " soft" : "", o.rounds, o.rsize, o.post ? ", post" : "");
    return text;
  }

  void appendCsv(const Options& o, const std::string& runtime, const Result& r) {
    if (o.out.empty())
      return;
    FILE* f = fopen(o.out.c_str(), "a");
    if (!f)
      return;
    fprintf(f, "\"%s\",%s,%s,%s,%d,%d,%d,%d,%d", runtime.c_str(), o.scene.c_str(), o.hdr.c_str(), o.depth.c_str(),
      o.lights, o.shadows, o.particles, o.rounds, o.opaque);
    for (int i = 0; i < kPartCount; i++)
      fprintf(f, ",%.4f", r.part(i));
    fprintf(f, ",%.4f\n", median(r.total));
    fclose(f);
  }

  bool printScene(Sim& sim, const Options& o, const std::string& runtime) {
    Result r;
    std::string error;
    if (!sim.run(o, r, error)) {
      std::printf("%s: %s\n", o.scene.c_str(), error.c_str());
      return false;
    }
    std::printf("\nscene %s, %s\n", o.scene.c_str(), describe(o).c_str());
    std::printf("  %-10s %9s %9s\n", "part", "median ms", "p90 ms");
    for (int i = 0; i < kPartCount; i++)
      std::printf("  %-10s %9.3f %9.3f\n", kParts[i], r.part(i), r.part(i, 0.9));
    std::printf("  %-10s %9.3f %9.3f   (%zu frames)\n", "total", median(r.total), median(r.total, 0.9), r.total.size());
    appendCsv(o, runtime, r);
    return true;
  }

  // The cost of one more of each kind of work, against a frame without it.
  bool sweep(Sim& sim, const Options& start, const std::string& runtime) {
    std::string error;
    Options base = start;
    applyScene(base, "base");
    base.out.clear();
    Result r0;
    auto run = [&](const Options& o, Result& r) {
      if (sim.run(o, r, error))
        return true;
      std::printf("sweep: %s\n", error.c_str());
      return false;
    };
    if (!run(base, r0))
      return false;
    std::printf("\nsweep against a frame without lights, particles and rounds (%dx%d, hdr %s, depth %s)\n",
      base.w, base.h, base.hdr.c_str(), base.depth.c_str());
    std::printf("  base frame: shadows %.3f ms, gbuffer %.3f ms, post %.3f ms, total %.3f ms\n",
      r0.part(0), r0.part(1), r0.part(5), median(r0.total));
    auto each = [&](const Result& r, const Result& b, int part, int count) {
      return (r.part(part) - b.part(part)) * 1000.0 / double(count);
    };
    Result r;
    Options o = base;
    o.lights = 32;
    if (!run(o, r)) return false;
    std::printf("  local light, radius %.2f:                    %8.1f us\n", o.lightSize, each(r, r0, 2, 32));
    o.shadows = 1;
    if (!run(o, r)) return false;
    std::printf("  its shadow map (%d, %d casters):            %8.1f us\n", o.shadowSize, o.casters, each(r, r0, 0, 32));
    std::printf("  light with %d shadow taps:                   %8.1f us\n", o.taps, each(r, r0, 2, 32));
    o = base;
    o.particles = 256;
    o.psize = 0.1;
    o.soft = 0;
    if (!run(o, r)) return false;
    std::printf("  particle, 0.10 of the screen height:          %8.1f us\n", each(r, r0, 3, 256));
    o.particles = 16;
    o.psize = 1.0;
    if (!run(o, r)) return false;
    std::printf("  full-screen particle layer:                   %8.1f us\n", each(r, r0, 3, 16));
    o.soft = 1;
    if (!run(o, r)) return false;
    std::printf("  full-screen soft particle layer:              %8.1f us\n", each(r, r0, 3, 16));
    o = base;
    o.rounds = 128;
    o.rsize = 0.1;
    if (!run(o, r)) return false;
    std::printf("  round (draw 0.10 into color, read it):        %8.1f us\n", each(r, r0, 4, 128));
    o.rounds = 32;
    o.rsize = 1.0;
    if (!run(o, r)) return false;
    std::printf("  full-screen round:                            %8.1f us\n", each(r, r0, 4, 32));

    // The color target's format: what blending and reading it costs.
    for (const char* format : { "rgba16f", "r11g11b10f", "rgba8" }) {
      Options f = base;
      f.hdr = format;
      Result b, layer, round;
      if (!run(f, b)) return false;
      Options fl = f;
      fl.particles = 16;
      fl.psize = 1.0;
      fl.soft = 0;
      Options fr = f;
      fr.rounds = 128;
      fr.rsize = 0.1;
      if (!run(fl, layer) || !run(fr, round)) return false;
      std::printf("  color target %-10s: gbuffer %.3f ms, full-screen layer %.1f us, round %.1f us\n", format,
        b.part(1), each(layer, b, 3, 16), each(round, b, 4, 128));
    }
    (void)runtime;
    return true;
  }

}

int main(int argc, char** argv) {
  Options o;
  std::string scene = "heavy";
  std::vector<std::pair<std::string, std::string>> settings;
  for (int i = 1; i < argc; i++) {
    const std::string arg = argv[i];
    const size_t eq = arg.find('=');
    if (eq == std::string::npos)
      scene = arg;
    else
      settings.push_back({ arg.substr(0, eq), arg.substr(eq + 1) });
  }
  const bool all = scene == "both";
  applyScene(o, all || scene == "sweep" ? "heavy" : scene);
  for (const auto& [key, value] : settings) {
    const int n = std::atoi(value.c_str());
    const double d = std::atof(value.c_str());
    if (key == "w") o.w = n;
    else if (key == "h") o.h = n;
    else if (key == "frames") o.frames = n;
    else if (key == "warm") o.warm = n;
    else if (key == "spin") o.spinMs = d;
    else if (key == "hdr") o.hdr = value;
    else if (key == "depth") o.depth = value;
    else if (key == "opaque") o.opaque = n;
    else if (key == "suncasters") o.sunCasters = n;
    else if (key == "lights") o.lights = n;
    else if (key == "lightsize") o.lightSize = d;
    else if (key == "shadows") o.shadows = n;
    else if (key == "faces") o.faces = n;
    else if (key == "shadowsize") o.shadowSize = n;
    else if (key == "casters") o.casters = n;
    else if (key == "taps") o.taps = n;
    else if (key == "particles") o.particles = n;
    else if (key == "psize") o.psize = d;
    else if (key == "soft") o.soft = n;
    else if (key == "rounds") o.rounds = n;
    else if (key == "rsize") o.rsize = d;
    else if (key == "post") o.post = n;
    else if (key == "out") o.out = value;
    else {
      std::printf("unknown option %s\n", key.c_str());
      return 2;
    }
  }
  Sim sim;
  std::string error;
  if (!sim.init(error)) {
    std::printf("hots_frame_sim: %s\n", error.c_str());
    return 1;
  }
  const std::string runtime = runtimeName();
  std::printf("hots_frame_sim on %s, %s\n", sim.adapter().c_str(), runtime.c_str());
  bool ok = true;
  if (scene == "sweep") {
    ok = sweep(sim, o, runtime);
  } else if (all) {
    // A calm moment and a teamfight with the same settings.
    Options light = o;
    applyScene(light, "light");
    ok = printScene(sim, light, runtime) && printScene(sim, o, runtime);
  } else {
    ok = printScene(sim, o, runtime);
  }
  return ok ? 0 : 1;
}
