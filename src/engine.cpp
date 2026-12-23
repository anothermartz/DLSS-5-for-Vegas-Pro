#include "engine.h"
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <tuple>
#include <vector>
#include <cstdarg>
#include <cstdio>
#include "nvof_d3d11.h"
#include "nvsdk_ngx.h"
#include "nvsdk_ngx_params.h"
#include "prep.h"
#include "between.h"
#include "motion.h"
#include "finish.h"
using Microsoft::WRL::ComPtr;

static std::wstring TempDir() { wchar_t t[MAX_PATH]{}; GetTempPathW(MAX_PATH, t); return t; }
void NrLog(const char* fmt, ...) {
  static std::mutex m; std::lock_guard<std::mutex> g(m);
  char line[1024]; va_list a; va_start(a, fmt); vsnprintf(line, sizeof line, fmt, a); va_end(a);
  static const std::wstring path = TempDir() + L"dlss5-for-vegas-pro.log";
  // Start over once the log passes 2 MB, so long renders cannot fill the disk.
  WIN32_FILE_ATTRIBUTE_DATA d{};
  const bool big = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d) && d.nFileSizeLow > (2u << 20);
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), big ? L"wb" : L"ab") == 0 && f) {
    SYSTEMTIME s; GetLocalTime(&s);
    fprintf(f, "%02d:%02d:%02d.%03d %s\r\n", s.wHour, s.wMinute, s.wSecond, s.wMilliseconds, line); fclose(f);
  }
}
std::wstring NrRuntimeDir() {
  HMODULE m = nullptr; wchar_t p[1024]{};
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&NrRuntimeDir, &m);
  GetModuleFileNameW(m, p, 1023);
  std::wstring s(p); return s.substr(0, s.find_last_of(L'\\')) + L"\\runtime";
}

namespace {
struct Error { std::string what; };
[[noreturn]] void Fail(const char* what, long code = 0) { char b[256]; snprintf(b, sizeof b, "%s (0x%08lX)", what, code); throw Error{b}; }
void Check(HRESULT hr, const char* what) { if (FAILED(hr)) Fail(what, hr); }
void CheckNgx(NVSDK_NGX_Result r, const char* what) { if (NVSDK_NGX_FAILED(r)) Fail(what, (long)r); }
double Now() { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return c.QuadPart * 1000.0 / f.QuadPart; }
constexpr uint32_t kWaitMs = 20000;
constexpr size_t kMaxSessions = 8;
constexpr uint64_t kIdle = 8;  // a session none of the last 8 renders used is idle; overlapping clips take turns, so theirs are not
constexpr int kDlssNr = 18;  // NGX feature number of DLSS 5 Neural Rendering
// Reads or writes the host's memory; a bad pointer or stride must not take Vegas down.
bool CopyRows(void* dst, int64_t dstPitch, const void* src, int64_t srcPitch, size_t row, int rows) {
  __try { for (int y = 0; y < rows; ++y) memcpy((uint8_t*)dst + y * dstPitch, (const uint8_t*)src + y * srcPitch, row); return true; }
  __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
using Key = std::tuple<uint64_t, int, int, int>;  // effect instance, width, height, format

struct Constants {
  uint32_t w, h, linear, hasMotion; float detail, color, hlStart, hlEnd; float hlMix; uint32_t view, fw, fh; float grid, pad[3];
};
static_assert(sizeof(Constants) == 64, "must match cbuffer");

struct Texture { ComPtr<ID3D12Resource> r; D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON; DXGI_FORMAT fmt{}; };

struct Flow {  // NVIDIA Optical Flow on a Direct3D 11 device that shares textures with D3D12
  NvOFHandle handle = nullptr; const NvofD3D11Api* api = nullptr;
  // The optical flow engine does not wait for fences on the D3D11 context. It only works on private textures, and the
  // D3D11 copies to and from the shared ones put it in order with the D3D12 work on either side.
  ComPtr<ID3D11Texture2D> in11[2], out11, inShared, outShared; Texture in12, out12;
  NvOFGPUBufferHandle inH[2]{}, outH = nullptr;
  uint32_t grid = 4, fw = 0, fh = 0; int quality = 0;
  ~Flow() {
    for (auto h : {inH[0], inH[1], outH}) if (h) api->unregisterResource(h);
    if (handle) api->destroy(handle);
  }
};

struct Session {
  int w = 0, h = 0, format = 0, preset = -1; uint64_t used = 0;
  Texture src, color, depth, motion, neural, result;
  ComPtr<ID3D12Resource> upload, readback, depthUpload; uint8_t *up = nullptr, *back = nullptr;
  uint32_t pitch = 0, depthPitch = 0;
  std::vector<NVSDK_NGX_Handle*> passes;  // one DLSS 5 instance per pass, because each keeps its own history
  int ran = 0;                            // how many of them saw the previous frame
  std::unique_ptr<Flow> flow; bool flowFailed = false; int cur = 0; bool prevValid = false;
  bool haveFrame = false; double last = 0; bool depthDirty = true;
};

class Engine {
 public:
  std::wstring runtime, data;
  ComPtr<ID3D12Device> dev; ComPtr<ID3D12CommandQueue> queue; LUID luid{};
  ComPtr<ID3D12CommandAllocator> alloc[2]; ComPtr<ID3D12GraphicsCommandList> list[2];
  ComPtr<ID3D12Fence> fence; HANDLE event = nullptr; uint64_t value = 0;
  ComPtr<ID3D12RootSignature> root; ComPtr<ID3D12PipelineState> prep, between, move, finish;
  ComPtr<ID3D12DescriptorHeap> heap; UINT step = 0;
  ComPtr<ID3D12QueryHeap> stamps; ComPtr<ID3D12Resource> stampBuf; uint64_t* stampPtr = nullptr; uint64_t freq = 1;
  HMODULE core = nullptr; NVSDK_NGX_Parameter* params = nullptr;
  NVSDK_NGX_Result (*ngxCreate)(ID3D12GraphicsCommandList*, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**){};
  NVSDK_NGX_Result (*ngxEval)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*){};
  NVSDK_NGX_Result (*ngxRelease)(NVSDK_NGX_Handle*){};
  ComPtr<ID3D11Device5> dev11; ComPtr<ID3D11DeviceContext4> ctx11; ComPtr<ID3D11Fence> fence11;
  HMODULE ofLib = nullptr; NvofD3D11Api of{};
  ComPtr<IDXGIAdapter3> adapter; std::map<Key, std::unique_ptr<Session>> sessions; uint64_t tick = 0;

  // ---- start-up -------------------------------------------------------------------------
  void Start(const std::wstring& dir) {
    runtime = dir; data = TempDir() + L"dlss5-for-vegas-pro"; CreateDirectoryW(data.c_str(), nullptr);
    ComPtr<IDXGIFactory6> fac; Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&fac)), "DXGI factory");
    ComPtr<IDXGIAdapter1> pick;
    for (UINT i = 0;; ++i) {
      ComPtr<IDXGIAdapter1> a; DXGI_ADAPTER_DESC1 d{};
      if (FAILED(fac->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)))) break;
      a->GetDesc1(&d); if (d.VendorId == 0x10DE) { pick = a; luid = d.AdapterLuid; NrLog("GPU: %ls", d.Description); break; }
    }
    if (!pick) Fail("no NVIDIA GPU found");
    Check(D3D12CreateDevice(pick.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12 device");
    D3D12_COMMAND_QUEUE_DESC q{}; Check(dev->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)), "queue");
    for (int i = 0; i < 2; ++i) {
      Check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc[i])), "allocator");
      Check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[i].Get(), nullptr, IID_PPV_ARGS(&list[i])), "list");
      list[i]->Close();
    }
    Check(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)), "fence");
    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    pick.As(&adapter); Pipelines(); Ngx(pick.Get());
    try { StartFlow(pick.Get()); } catch (const Error& e) { NrLog("motion estimation unavailable: %s", e.what.c_str()); dev11.Reset(); }
  }
  void Pipelines() {
    D3D12_DESCRIPTOR_RANGE r[2]{};
    r[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0}; r[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 3};
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p[0].Constants = {0, 0, sizeof(Constants) / 4};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[1].DescriptorTable = {2, r};
    D3D12_ROOT_SIGNATURE_DESC d{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> b, e; Check(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e), "root signature");
    Check(dev->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&root)), "root signature");
    auto make = [&](const BYTE* c, size_t n, ComPtr<ID3D12PipelineState>& o) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC s{}; s.pRootSignature = root.Get(); s.CS = {c, n};
      Check(dev->CreateComputePipelineState(&s, IID_PPV_ARGS(&o)), "pipeline");
    };
    make(g_prep, sizeof g_prep, prep); make(g_between, sizeof g_between, between); make(g_motion, sizeof g_motion, move); make(g_finish, sizeof g_finish, finish);
    D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 20, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    Check(dev->CreateDescriptorHeap(&h, IID_PPV_ARGS(&heap)), "descriptor heap"); step = dev->GetDescriptorHandleIncrementSize(h.Type);
    D3D12_QUERY_HEAP_DESC qh{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 6, 0}; Check(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&stamps)), "query heap");
    stampBuf = Buffer(64, D3D12_HEAP_TYPE_READBACK); stampBuf->Map(0, nullptr, (void**)&stampPtr); queue->GetTimestampFrequency(&freq);
  }
  static std::wstring DriverFolder() {
    for (auto key : {L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore"}) {
      wchar_t v[MAX_PATH]{}; DWORD n = sizeof v;
      if (!RegGetValueW(HKEY_LOCAL_MACHINE, key, L"FullPath", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, v, &n) &&
          GetFileAttributesW((std::wstring(v) + L"\\nvngx.dll").c_str()) != INVALID_FILE_ATTRIBUTES) return v;
    }
    // Registry entry missing: look for desktop and laptop driver packages.
    wchar_t sys[MAX_PATH]{}; GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring rootDir = std::wstring(sys) + L"\\DriverStore\\FileRepository\\";
    WIN32_FIND_DATAW f; HANDLE h = FindFirstFileW((rootDir + L"nv*.inf_amd64_*").c_str(), &f); std::wstring best; FILETIME bt{};
    if (h != INVALID_HANDLE_VALUE) {
      do if (GetFileAttributesW((rootDir + f.cFileName + L"\\nvngx.dll").c_str()) != INVALID_FILE_ATTRIBUTES && CompareFileTime(&f.ftCreationTime, &bt) > 0) { best = rootDir + f.cFileName; bt = f.ftCreationTime; }
      while (FindNextFileW(h, &f));
      FindClose(h);
    }
    return best;
  }
  template <class T> static void Get(HMODULE m, const char* n, T& out) { out = (T)(void*)GetProcAddress(m, n); if (!out) Fail(n); }
  void Ngx(IDXGIAdapter1*) {
    const std::wstring dir = DriverFolder(); if (dir.empty()) Fail("NVIDIA driver NGX folder not found");
    core = LoadLibraryExW((dir + L"\\nvngx.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!core) Fail("driver nvngx.dll failed to load", GetLastError());
    NVSDK_NGX_Result (*init)(const char*, int, const char*, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version, const void*);
    NVSDK_NGX_Result (*caps)(NVSDK_NGX_Parameter**);
    Get(core, "NVSDK_NGX_D3D12_Init_ProjectID", init); Get(core, "NVSDK_NGX_D3D12_GetCapabilityParameters", caps);
    if (GetFileAttributesW((runtime + L"\\nvngx_dlssnr.dll").c_str()) == INVALID_FILE_ATTRIBUTES) Fail("nvngx_dlssnr.dll is missing from the plugin's runtime folder; see the README");
    // The driver looks for nvngx_dlssnr.dll in this folder, checks it and loads it.
    const wchar_t* paths[] = {runtime.c_str()}; NVSDK_NGX_FeatureCommonInfo info{}; info.PathListInfo.Path = paths; info.PathListInfo.Length = 1;
    CheckNgx(init("3f6c1f0e-52d7-4a0b-9c4b-8a1e6d2b7f35", 0, "1.0", data.c_str(), dev.Get(), NVSDK_NGX_Version_API, &info), "NGX init");
    CheckNgx(caps(&params), "NGX parameters");
    int available = 0, why = 0; params->Get("DLSSNR.Available", &available); params->Get("DLSSNR.FeatureInitResult", &why);
    if (!available) Fail("the NVIDIA driver could not start DLSS 5; it needs an RTX 50 series GPU, driver 616.92 or newer and an unmodified nvngx_dlssnr.dll", why);
    Get(core, "NVSDK_NGX_D3D12_CreateFeature", ngxCreate); Get(core, "NVSDK_NGX_D3D12_EvaluateFeature", ngxEval); Get(core, "NVSDK_NGX_D3D12_ReleaseFeature", ngxRelease);
    NrLog("DLSS 5 ready");
  }
  void StartFlow(IDXGIAdapter1* a) {
    ComPtr<ID3D11Device> d; ComPtr<ID3D11DeviceContext> c;
    Check(D3D11CreateDevice(a, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d, nullptr, &c), "D3D11 device");
    Check(d.As(&dev11), "D3D11.4 device"); Check(c.As(&ctx11), "D3D11.4 context");
    HANDLE h = nullptr; Check(dev->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &h), "share fence");
    const HRESULT hr = dev11->OpenSharedFence(h, IID_PPV_ARGS(&fence11)); CloseHandle(h); Check(hr, "open fence");
    ofLib = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); if (!ofLib) Fail("nvofapi64.dll");
    NV_OF_STATUS(NVOFAPI * make)(uint32_t, NvofD3D11Api*); Get(ofLib, "NvOFAPICreateInstanceD3D11", make);
    if (auto s = make(2u << 4, &of)) Fail("optical flow API", s);
  }

  // ---- resources ------------------------------------------------------------------------
  ComPtr<ID3D12Resource> Buffer(uint64_t n, D3D12_HEAP_TYPE t) {
    D3D12_HEAP_PROPERTIES hp{t}; D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = n; d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; ComPtr<ID3D12Resource> r;
    Check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, t == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r)), "buffer");
    return r;
  }
  Texture Tex(int w, int h, DXGI_FORMAT f) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT}; D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = w; d.Height = h;
    d.DepthOrArraySize = d.MipLevels = 1; d.Format = f; d.SampleDesc.Count = 1; d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; Texture t; t.fmt = f;
    Check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, t.state, nullptr, IID_PPV_ARGS(&t.r)), "texture"); return t;
  }
  Texture Shared(int w, int h, DXGI_FORMAT f, UINT bind, ComPtr<ID3D11Texture2D>& t11) {
    D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1; d.BindFlags = bind;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED; Check(dev11->CreateTexture2D(&d, nullptr, &t11), "shared texture");
    ComPtr<IDXGIResource1> r; t11.As(&r); HANDLE sh = nullptr; Check(r->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sh), "share texture");
    Texture t; t.fmt = f; const HRESULT hr = dev->OpenSharedHandle(sh, IID_PPV_ARGS(&t.r)); CloseHandle(sh); Check(hr, "open shared texture"); return t;
  }
  std::unique_ptr<Flow> MakeFlow(int w, int h, int quality) {
    auto f = std::make_unique<Flow>(); f->api = &of; f->quality = quality;
    if (auto s = of.create(dev11.Get(), ctx11.Get(), &f->handle)) Fail("optical flow session", s);
    uint32_t n = 0; std::vector<uint32_t> g;
    if (!of.caps(f->handle, NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES, nullptr, &n) && n && n < 16) { g.resize(n); of.caps(f->handle, NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES, g.data(), &n); }
    f->grid = 4; if (!g.empty() && std::find(g.begin(), g.end(), 4u) == g.end()) f->grid = *std::max_element(g.begin(), g.end());
    NV_OF_INIT_PARAMS p{}; p.width = w; p.height = h; p.outGridSize = (NV_OF_OUTPUT_VECTOR_GRID_SIZE)f->grid; p.mode = NV_OF_MODE_OPTICALFLOW;
    p.perfLevel = quality == 1 ? NV_OF_PERF_LEVEL_FAST : quality == 3 ? NV_OF_PERF_LEVEL_SLOW : NV_OF_PERF_LEVEL_MEDIUM;
    if (auto s = of.init(f->handle, &p)) Fail("optical flow init", s);
    f->fw = (w + f->grid - 1) / f->grid; f->fh = (h + f->grid - 1) / f->grid;
    const UINT bind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS; f->in12 = Shared(w, h, DXGI_FORMAT_B8G8R8A8_UNORM, bind, f->inShared);
    auto own = [&](const ComPtr<ID3D11Texture2D>& like, ComPtr<ID3D11Texture2D>& t) { D3D11_TEXTURE2D_DESC d{}; like->GetDesc(&d); d.MiscFlags = 0; Check(dev11->CreateTexture2D(&d, nullptr, &t), "motion texture"); };
    for (int i = 0; i < 2; ++i) {
      own(f->inShared, f->in11[i]);
      if (auto s = of.registerResource(f->handle, f->in11[i].Get(), &f->inH[i])) Fail("optical flow input", s);
    }
    f->out12 = Shared(f->fw, f->fh, DXGI_FORMAT_R16G16_SINT, bind, f->outShared); own(f->outShared, f->out11);
    if (auto s = of.registerResource(f->handle, f->out11.Get(), &f->outH)) Fail("optical flow output", s);
    return f;
  }

  // ---- command helpers ------------------------------------------------------------------
  void Open(int i) { Check(alloc[i]->Reset(), "allocator reset"); Check(list[i]->Reset(alloc[i].Get(), nullptr), "list reset"); }
  void Run(int i) { Check(list[i]->Close(), "close list"); ID3D12CommandList* l = list[i].Get(); queue->ExecuteCommandLists(1, &l); }
  void WaitFence() {
    if (fence->GetCompletedValue() < value) { fence->SetEventOnCompletion(value, event); if (WaitForSingleObject(event, kWaitMs) != WAIT_OBJECT_0) Fail("GPU did not finish in time"); }
  }
  void WaitGpu() {
    Check(queue->Signal(fence.Get(), ++value), "signal"); WaitFence();
    if (FAILED(dev->GetDeviceRemovedReason())) Fail("GPU was reset", dev->GetDeviceRemovedReason());
  }
  void To(int i, Texture& t, D3D12_RESOURCE_STATES s) {
    D3D12_RESOURCE_BARRIER b{};
    if (t.state == s) { if (s != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) return; b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; b.UAV.pResource = t.r.Get(); }
    else b.Transition = {t.r.Get(), 0, t.state, s};
    list[i]->ResourceBarrier(1, &b); t.state = s;
  }
  void Dispatch(int i, ID3D12PipelineState* pso, int slot, std::initializer_list<Texture*> srv, std::initializer_list<Texture*> uav, const Constants& c) {
    auto cpu = [&](int n) { auto h = heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(slot * 5 + n) * step; return h; };
    int n = 0;
    for (int k = 0; k < 3; ++k) {
      Texture* t = k < (int)srv.size() ? srv.begin()[k] : nullptr; D3D12_SHADER_RESOURCE_VIEW_DESC d{}; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels = 1; d.Format = t ? t->fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
      dev->CreateShaderResourceView(t ? t->r.Get() : nullptr, &d, cpu(n++)); if (t) To(i, *t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    for (int k = 0; k < 2; ++k) {
      Texture* t = k < (int)uav.size() ? uav.begin()[k] : nullptr; D3D12_UNORDERED_ACCESS_VIEW_DESC d{}; d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; d.Format = t ? t->fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
      dev->CreateUnorderedAccessView(t ? t->r.Get() : nullptr, nullptr, &d, cpu(n++)); if (t) To(i, *t, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    auto* l = list[i].Get(); ID3D12DescriptorHeap* hs[] = {heap.Get()}; l->SetDescriptorHeaps(1, hs); l->SetComputeRootSignature(root.Get()); l->SetPipelineState(pso);
    l->SetComputeRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0); auto g = heap->GetGPUDescriptorHandleForHeapStart(); g.ptr += UINT64(slot * 5) * step;
    l->SetComputeRootDescriptorTable(1, g); l->Dispatch((c.w + 7) / 8, (c.h + 7) / 8, 1);
  }
  void Stamp(int i, int n) { list[i]->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, n); }
  void CopyTex(int i, Texture& t, ID3D12Resource* buf, uint32_t pitch, bool toTexture) {
    const auto d = t.r->GetDesc(); D3D12_TEXTURE_COPY_LOCATION a{t.r.Get()}, b{buf}; a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    b.PlacedFootprint.Footprint = {t.fmt, (UINT)d.Width, d.Height, 1, pitch}; To(i, t, toTexture ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (toTexture) list[i]->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr); else list[i]->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
  }

  // ---- DLSS NR --------------------------------------------------------------------------
  void SetParams(const NrFrame& f, Session& s, bool reset) {
    auto u = [&](const char* k, unsigned v) { params->Set(k, v); }; auto x = [&](const char* k, float v) { params->Set(k, v); };
    for (auto k : {"Width", "OutWidth", "DLSSNR.InputWidth", "DLSSNR.OutputWidth", "DLSSNR.Width", "DLSSNR.ColorSubrectWidth", "DLSSNR.DepthSubrectWidth", "DLSSNR.MVecSubrectWidth", "DLSSNR.OutputSubrectWidth"}) u(k, s.w);
    for (auto k : {"Height", "OutHeight", "DLSSNR.InputHeight", "DLSSNR.OutputHeight", "DLSSNR.Height", "DLSSNR.ColorSubrectHeight", "DLSSNR.DepthSubrectHeight", "DLSSNR.MVecSubrectHeight", "DLSSNR.OutputSubrectHeight"}) u(k, s.h);
    u("CreationNodeMask", 1); u("VisibilityNodeMask", 1); u("DLSSNR.Enabled", 1); u("DLSSNR.Upscaling", 0); u("DLSSNR.DepthInverted", 1);
    u("DLSSNR.Hint.Render.Preset", f.preset); u("DLSSNR.Style", f.style); u("DLSSNR.UseAutoMask", f.autoMask); u("DLSSNR.UICorrection", f.uiCorrection);
    x("DLSSNR.Intensity", f.intensity); x("DLSSNR.LocalStructureStrength", f.localStructure); x("DLSSNR.LocalToneStrength", f.localTone);
    x("DLSSNR.SkinStructureStrength", f.skin); x("DLSSNR.GlobalToneStrength", f.globalTone); x("DLSSNR.MVecScaleX", 1); x("DLSSNR.MVecScaleY", 1);
    u("DLSSNR.Reset", reset); params->Set("DLSSNR.Color", s.color.r.Get()); params->Set("DLSSNR.Depth", s.depth.r.Get());
    params->Set("DLSSNR.MVec", s.motion.r.Get()); params->Set("DLSSNR.Output", s.neural.r.Get());
  }
  void DropInstance(uint64_t id) {
    for (;;) { auto it = std::find_if(sessions.begin(), sessions.end(), [&](auto& e) { return std::get<0>(e.first) == id; }); if (it == sessions.end()) return; Drop(it->first); }
  }
  bool MemoryTight() {
    DXGI_QUERY_VIDEO_MEMORY_INFO m{}; return adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m)) && m.CurrentUsage > m.Budget / 10 * 7;
  }
  void Drop(Key id) {
    auto it = sessions.find(id); if (it == sessions.end()) return;
    try { WaitGpu(); for (auto h : it->second->passes) ngxRelease(h); } catch (const Error&) { it->second.release(); }
    sessions.erase(it);
  }
  // Drops the session that has gone unused the longest, if that is at least minAge renders.
  bool DropOldest(const Session* keep, uint64_t minAge) {
    auto old = sessions.end();
    for (auto it = sessions.begin(); it != sessions.end(); ++it) if (it->second.get() != keep && (old == sessions.end() || it->second->used < old->second->used)) old = it;
    if (old == sessions.end() || tick - old->second->used < minAge) return false;
    Drop(Key(old->first)); return true;
  }
  // Creates or releases DLSS 5 instances until the session has one per pass.
  void SetPasses(const NrFrame& f, Session& s, size_t want) {
    if (s.passes.size() > want) WaitGpu();
    while (s.passes.size() > want) { ngxRelease(s.passes.back()); s.passes.pop_back(); }
    s.ran = (std::min)(s.ran, int(want));
    while (s.passes.size() < want) {
      while (MemoryTight() && DropOldest(&s, kIdle)) {}
      NVSDK_NGX_Handle* h; NVSDK_NGX_Result r;
      do { h = nullptr; SetParams(f, s, true); Open(0); r = ngxCreate(list[0].Get(), kDlssNr, params, &h); Run(0); WaitGpu(); }
      while ((NVSDK_NGX_FAILED(r) || !h) && MemoryTight() && DropOldest(&s, 0));  // out of memory: other clips have to make room after all
      if (NVSDK_NGX_FAILED(r) || !h) { char b[96]; snprintf(b, sizeof b, "could not create DLSS 5 pass %zu of %zu", s.passes.size() + 1, want); Fail(b, (long)r); }
      s.passes.push_back(h);
    }
  }
  Session& Prepare(const NrFrame& f) {
    const Key key{f.session, f.width, f.height, f.format}; auto it = sessions.find(key);
    if (it != sessions.end() && it->second->preset != f.preset) { Drop(key); it = sessions.end(); }
    while (MemoryTight() && DropOldest(it == sessions.end() ? nullptr : it->second.get(), kIdle)) {}
    if (it == sessions.end()) {
      while (sessions.size() >= kMaxSessions) DropOldest(nullptr, 0);
      auto s = std::make_unique<Session>(); s->w = f.width; s->h = f.height; s->format = f.format; s->preset = f.preset;
      const DXGI_FORMAT fmt = f.format == NR_RGBA8 ? DXGI_FORMAT_R8G8B8A8_UNORM : f.format == NR_RGBA16 ? DXGI_FORMAT_R16G16B16A16_UNORM : DXGI_FORMAT_R32G32B32A32_FLOAT;
      s->src = Tex(s->w, s->h, fmt); s->result = Tex(s->w, s->h, fmt); s->color = Tex(s->w, s->h, DXGI_FORMAT_R16G16B16A16_FLOAT); s->neural = Tex(s->w, s->h, DXGI_FORMAT_R16G16B16A16_FLOAT);
      s->depth = Tex(s->w, s->h, DXGI_FORMAT_R32_FLOAT); s->motion = Tex(s->w, s->h, DXGI_FORMAT_R16G16_FLOAT);
      s->pitch = (uint32_t(s->w) * (4u << f.format) + 255) & ~255u; s->upload = Buffer(uint64_t(s->pitch) * s->h, D3D12_HEAP_TYPE_UPLOAD); s->readback = Buffer(uint64_t(s->pitch) * s->h, D3D12_HEAP_TYPE_READBACK);
      Check(s->upload->Map(0, nullptr, (void**)&s->up), "map"); Check(s->readback->Map(0, nullptr, (void**)&s->back), "map");
      s->depthPitch = (uint32_t(s->w) * 4 + 255) & ~255u; s->depthUpload = Buffer(uint64_t(s->depthPitch) * s->h, D3D12_HEAP_TYPE_UPLOAD);
      it = sessions.emplace(key, std::move(s)).first;
    }
    Session& s = *it->second; const size_t had = s.passes.size(), want = std::clamp(f.passes, 1, kNrMaxPasses);
    if (had != want) {
      SetPasses(f, s, want);
      DXGI_QUERY_VIDEO_MEMORY_INFO m{}; if (adapter) adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m);
      NrLog("session %llu ready: %dx%d format %d, passes %zu, %zu open, GPU memory %llu of %llu MB", f.session, s.w, s.h, f.format, want, sessions.size(), m.CurrentUsage >> 20, m.Budget >> 20);
    }
    s.used = ++tick; return s;
  }

  // ---- one frame ------------------------------------------------------------------------
  void Render(const NrFrame& f, NrTimings& t) {
    Session& s = Prepare(f); const bool follows = s.haveFrame && f.frame > s.last && f.frame - s.last < 2.01 && !f.reset; s.haveFrame = false;
    double t0 = Now(); const size_t row = size_t(s.w) * (4u << s.format);
    if (!CopyRows(s.up, s.pitch, f.src, f.srcPitch, row, s.h)) Fail("could not read the source picture");
    double t1 = Now(); t.copyIn = float(t1 - t0);
    // The optical flow hardware rejects small shared pictures, as used by reduced-size previews.
    const bool wantFlow = f.motion > 0 && dev11 && !s.flowFailed && s.w >= 704 && s.h >= 400;
    if (!wantFlow || (s.flow && s.flow->quality != f.motion)) { if (s.flow) WaitGpu(); s.flow.reset(); s.prevValid = false; }
    if (wantFlow && !s.flow) {
      try { s.flow = MakeFlow(s.w, s.h, f.motion); } catch (const Error& e) { NrLog("motion estimation off: %s", e.what.c_str()); s.flowFailed = true; }
    }
    bool useMotion = s.flow && s.prevValid && follows; Constants c{}; c.w = s.w; c.h = s.h; c.linear = f.linearLight; c.detail = f.detail; c.color = f.color;
    c.hlStart = f.hlStart; c.hlEnd = (std::max)(f.hlStart, f.hlEnd); c.hlMix = f.hlMix; c.view = f.view; c.hasMotion = s.flow != nullptr;
    Open(0); Stamp(0, 0); CopyTex(0, s.src, s.upload.Get(), s.pitch, true);
    Dispatch(0, prep.Get(), 0, {&s.src}, {&s.color, s.flow ? &s.flow->in12 : nullptr}, c);
    if (s.flow) To(0, s.flow->in12, D3D12_RESOURCE_STATE_COMMON);
    Stamp(0, 1); Run(0);
    if (s.flow) {
      Check(queue->Signal(fence.Get(), ++value), "signal"); Check(ctx11->Wait(fence11.Get(), value), "flow wait"); ctx11->CopyResource(s.flow->in11[s.cur].Get(), s.flow->inShared.Get());
      if (!useMotion) { Check(ctx11->Signal(fence11.Get(), ++value), "flow signal"); ctx11->Flush(); Check(queue->Wait(fence.Get(), value), "queue wait"); }
    }
    if (useMotion) {
      Flow& o = *s.flow;
      NV_OF_EXECUTE_INPUT_PARAMS in{}; in.inputFrame = o.inH[s.cur]; in.referenceFrame = o.inH[1 - s.cur]; in.disableTemporalHints = NV_OF_FALSE; NV_OF_EXECUTE_OUTPUT_PARAMS out{}; out.outputBuffer = o.outH;
      const auto st = of.execute(o.handle, &in, &out);
      // Wait here for the motion to be finished. Without this, a busy GPU sometimes used it too early and the result varied.
      Check(ctx11->Signal(fence11.Get(), ++value), "flow signal"); ctx11->Flush(); WaitFence();
      if (!st) ctx11->CopyResource(o.outShared.Get(), o.out11.Get()); Check(ctx11->Signal(fence11.Get(), ++value), "flow signal"); ctx11->Flush(); Check(queue->Wait(fence.Get(), value), "queue wait");
      if (st) { NrLog("motion estimation off for %dx%d: status %d", s.w, s.h, int(st)); s.flowFailed = true; useMotion = false; } c.fw = o.fw; c.fh = o.fh; c.grid = float(o.grid);
    }
    c.hasMotion = useMotion; Open(1); Stamp(1, 2);
    if (s.depthDirty || f.depth) {
      uint8_t* d = nullptr; Check(s.depthUpload->Map(0, nullptr, (void**)&d), "map");
      for (int y = 0; y < s.h; ++y) if (f.depth) memcpy(d + size_t(y) * s.depthPitch, f.depth + size_t(y) * s.w, size_t(s.w) * 4); else memset(d + size_t(y) * s.depthPitch, 0, size_t(s.w) * 4);
      s.depthUpload->Unmap(0, nullptr); CopyTex(1, s.depth, s.depthUpload.Get(), s.depthPitch, true); s.depthDirty = f.depth != nullptr;
    }
    Dispatch(1, move.Get(), 1, {useMotion ? &s.flow->out12 : nullptr}, {&s.motion}, c); if (useMotion) To(1, s.flow->out12, D3D12_RESOURCE_STATE_COMMON);
    Stamp(1, 3); NVSDK_NGX_Result r = NVSDK_NGX_Result_Success; const int runs = f.view ? 1 : int(s.passes.size());  // the other views do not show the DLSS 5 result
    for (int k = 0; k < runs && !NVSDK_NGX_FAILED(r); ++k) {
      if (k) Dispatch(1, between.Get(), 3, {&s.neural, &s.src}, {&s.color}, c);
      for (Texture* x : {&s.color, &s.depth, &s.motion}) To(1, *x, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      To(1, s.neural, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      SetParams(f, s, !follows || k >= s.ran); r = ngxEval(list[1].Get(), s.passes[k], params, nullptr); To(1, s.neural, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    Stamp(1, 4);
    Dispatch(1, finish.Get(), 2, {&s.src, &s.neural, &s.motion}, {&s.result}, c); CopyTex(1, s.result, s.readback.Get(), s.pitch, false); Stamp(1, 5);
    list[1]->ResolveQueryData(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 6, stampBuf.Get(), 0); Run(1); double t2 = Now(); t.submit = float(t2 - t1);
    WaitGpu(); CheckNgx(r, "evaluate DLSS NR"); double t3 = Now(); t.wait = float(t3 - t2);
    if (!CopyRows(f.dst, f.dstPitch, s.back, s.pitch, row, s.h)) Fail("could not write the output picture");
    t.copyOut = float(Now() - t3); auto ms = [&](int a, int b) { return float(double(int64_t(stampPtr[b] - stampPtr[a])) * 1000.0 / double(freq)); };
    t.gpuPrep = ms(0, 1); t.gpuMotion = ms(1, 3); t.gpuNeural = ms(3, 4); t.gpuFinish = ms(4, 5); t.usedMotion = useMotion; t.reset = !follows;
    s.prevValid = s.flow != nullptr; if (s.flow) s.cur = 1 - s.cur; s.haveFrame = true; s.last = f.frame; s.ran = runs;
  }
};
// The NGX runtime cannot be started twice in one process, so the engine lives until exit.
std::mutex g_lock; Engine* g_engine = nullptr; int g_failures = 0;
std::tuple<int, int, int, int, int> g_failed;  // the settings of the last frame that failed
}  // namespace

bool NrRender(const NrFrame& f, const std::wstring& dir, NrTimings* out) {
  std::lock_guard<std::mutex> g(g_lock); NrTimings t{};
  const auto settings = std::make_tuple(f.width, f.height, f.format, f.preset, f.passes);
  if (g_failures >= 30) { if (!g_engine || settings == g_failed) return false; g_failures = 0; }  // stop trying until something changes
  try {
    if (!g_engine) { auto e = std::make_unique<Engine>(); try { e->Start(dir); } catch (...) { e.release(); g_failures = 30; throw; } g_engine = e.release(); }
    g_engine->Render(f, t); g_failures = 0; if (out) *out = t; return true;
  } catch (const Error& e) {
    ++g_failures; g_failed = settings; NrLog("ERROR frame %.2f: %s", f.frame, e.what.c_str()); if (g_engine) g_engine->DropInstance(f.session); return false;
  }
}
void NrReleaseSession(uint64_t id) { std::lock_guard<std::mutex> g(g_lock); if (g_engine) g_engine->DropInstance(id); }
void NrShutdown() { std::lock_guard<std::mutex> g(g_lock); if (g_engine) while (!g_engine->sessions.empty()) g_engine->Drop(Key(g_engine->sessions.begin()->first)); }

extern "C" __declspec(dllexport) int NrTestRender(const NrFrame* f, NrTimings* t) { return NrRender(*f, NrRuntimeDir(), t); }
extern "C" __declspec(dllexport) void NrTestShutdown() { NrShutdown(); }
