#include "engine.h"
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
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
constexpr size_t kMaxSessions = 32;
constexpr uint64_t kIdle = 32;  // a session none of the last 32 renders used is idle; stacked effects and overlapping clips take turns, so theirs are not
constexpr int kDlssNr = 18;  // NGX feature number of DLSS 5 Neural Rendering
// Reads or writes the host's memory; a bad pointer or stride must not take Vegas down.
bool CopyRows(void* dst, int64_t dstPitch, const void* src, int64_t srcPitch, size_t row, int rows) {
  __try { for (int y = 0; y < rows; ++y) memcpy((uint8_t*)dst + y * dstPitch, (const uint8_t*)src + y * srcPitch, row); return true; }
  __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
using Key = std::tuple<uint64_t, int, int, int>;  // effect instance, width, height, format

struct Constants {
  uint32_t w, h, linear, hasMotion; float detail, color, hlStart, hlEnd; float hlMix; uint32_t view, fw, fh; float grid; uint32_t fromW, fromH; float pad;
};
static_assert(sizeof(Constants) == 64, "must match cbuffer");

// The GPU memory of the DLSS 5 instances. They ask for it here, which makes two savings possible. The buffers hold the model and
// its working memory, which are the same for every instance of one model and size, and passes never run at the same time: one copy
// serves all. Only the textures, which remember earlier frames, are each pass's own. And when memory is short, whatever the running
// pass does not need is parked: Windows then keeps it in normal memory, unchanged, until it is needed again.
struct Memory {
  using Use = std::vector<ID3D12Resource*>; using Share = std::tuple<int, int, int, uint64_t, int>;  // model, width, height, bytes, heap
  struct Block { uint64_t bytes = 0, used = 0, gap = 0; bool gpu = true, buffer = false, parked = false; Share share{}; };
  ID3D12Device* dev = nullptr; IDXGIAdapter3* adapter = nullptr; std::map<ID3D12Resource*, Block> blocks; uint64_t clock = 0;
  bool known = false, creating = false, failed = false; Use* owner = nullptr; int preset = 0, w = 0, h = 0;
  static Memory*& Active() { static Memory* m = nullptr; return m; }

  static void NVSDK_CONV OnAlloc(D3D12_RESOURCE_DESC* d, int state, D3D12_HEAP_PROPERTIES* heap, ID3D12Resource** out) { *out = Active() ? Active()->Alloc(*d, state, *heap) : nullptr; }
  static void NVSDK_CONV OnRelease(IUnknown* r) {
    ID3D12Resource* key = static_cast<ID3D12Resource*>(r); Memory* m = Active();
    if (r && m && m->blocks.count(key) && !r->Release()) { m->blocks.erase(key); auto& l = m->loose; l.erase(std::remove(l.begin(), l.end(), key), l.end()); }  // after a GPU reset DLSS 5 may name memory that is already gone
  }
  static void Add(Use& v, ID3D12Resource* r) { if (std::find(v.begin(), v.end(), r) == v.end()) v.push_back(r); }
  // DLSS 5 frees the memory of a released pass only at the next picture. Until then a new pass can get it without asking here again, even
  // one of another size, because the model takes the same space at every size. Such textures show up in the commands it records (see
  // Watch), but the two big buffers do not. So a new pass that did not ask for both counts everything it could have got as its own.
  std::vector<ID3D12Resource*> loose; Use got; std::map<int, uint64_t> models; std::map<std::tuple<int, int, int>, uint64_t> works;  // sizes of the two, by model and by model and picture size
  void Loosen(const Use& v) { Each(v, [&](auto r, Block& b) { if (b.buffer) Add(loose, r); }); }
  void Begin(Use& v) { v.clear(); got.clear(); creating = true; failed = false; Each(loose, [&](auto r, Block&) { Add(v, r); }); }
  void End(Use& v) {
    creating = false; const uint64_t model = models[preset]; uint64_t& work = works[{preset, w, h}]; bool haveModel = false, haveWork = false;
    for (auto r : got) { const uint64_t n = std::get<3>(blocks[r].share); if (n == model) haveModel = true; else { haveWork = true; work = n; } }
    v.erase(std::remove_if(v.begin(), v.end(), [&](auto r) {
      auto b = blocks.find(r); if (b == blocks.end()) return true; if (!b->second.buffer || std::find(got.begin(), got.end(), r) != got.end()) return false;
      const uint64_t n = std::get<3>(b->second.share); return !((!haveModel && (!model || n == model)) || (!haveWork && n != model && (!work || n == work)));
    }), v.end());
  }
  ID3D12Resource* Alloc(const D3D12_RESOURCE_DESC& d, int state, const D3D12_HEAP_PROPERTIES& heap) {
    const Share share{preset, w, h, d.Width, int(heap.Type)}; const bool buffer = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER; ID3D12Resource* r = nullptr;
    if (creating && buffer && heap.Type == D3D12_HEAP_TYPE_UPLOAD) models[preset] = d.Width;  // the model is copied from a buffer of its own size
    if (known && creating && buffer) for (auto& b : blocks) if (b.second.share == share) { r = b.first; break; }
    if (r) { Use keep = owner ? *owner : Use{}; Add(keep, r); if (!Bring(keep)) { failed = true; return nullptr; } r->AddRef(); if (owner && blocks[r].gpu) { Add(*owner, r); Add(got, r); } return r; }
    Block b; b.gpu = heap.Type == D3D12_HEAP_TYPE_DEFAULT; b.bytes = dev->GetResourceAllocationInfo(0, 1, &d).SizeInBytes; if (creating && buffer) b.share = share; b.buffer = b.gpu && buffer;
    if (b.gpu && creating) Park(Victims(owner ? *owner : Use{}, b.bytes));
    // Some stretches of GPU memory are far slower for the large working buffer of a 4K pass: 0.55 s a pass instead of 0.05 s on the
    // RTX 5070 Laptop. The first free stretch often is one, so something else takes it until the buffer has its place.
    ComPtr<ID3D12Resource> first;
    if (b.gpu && creating && b.bytes > (256u << 20)) { D3D12_RESOURCE_DESC q = d; q.Width = 256u << 20; dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &q, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&first)); }
    auto make = [&] { return dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATES(state), nullptr, IID_PPV_ARGS(&r)); };
    HRESULT hr = make(); if (hr == E_OUTOFMEMORY && creating) { Park(Victims(owner ? *owner : Use{}, ~0ull)); hr = make(); }
    if (hr == E_OUTOFMEMORY && first) { first.Reset(); hr = make(); }
    if (FAILED(hr)) { failed = true; NrLog("no memory for %llu MB of DLSS 5 (0x%08lX)", b.bytes >> 20, hr); return nullptr; }
    b.used = clock; blocks[r] = b; if (owner && b.gpu) { Add(*owner, r); if (creating && buffer) Add(got, r); } return r;
  }
  // The blocks to park so that "need" more bytes fit. Leaves some room, because VEGAS needs GPU memory as well.
  Use Victims(const Use& keep, uint64_t need) {
    if (!known) return {};
    DXGI_QUERY_VIDEO_MEMORY_INFO m{}; if (!adapter || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m))) return {};
    const uint64_t limit = m.Budget / 100 * 85; if (need != ~0ull && m.CurrentUsage + need <= limit) return {};
    // First the ones that will not be needed for the longest time, going by how often each was used so far. One that is overdue may never be.
    std::vector<std::pair<uint64_t, ID3D12Resource*>> all; for (auto& [r, b] : blocks) if (b.gpu && !b.parked && std::find(keep.begin(), keep.end(), r) == keep.end()) all.push_back({b.used + b.gap <= clock ? ~0ull : b.used + b.gap, r});
    std::sort(all.begin(), all.end(), [](auto& a, auto& b) { return a.first > b.first; });
    Use out; uint64_t over = need == ~0ull ? need : m.CurrentUsage + need - limit;
    for (auto& v : all) { out.push_back(v.second); const uint64_t n = blocks[v.second].bytes; if (n >= over) break; over -= n; }
    return out;
  }
  void Park(const Use& v) { if (v.empty()) return; std::vector<ID3D12Pageable*> p(v.begin(), v.end()); if (SUCCEEDED(dev->Evict(UINT(p.size()), p.data()))) for (auto r : v) blocks[r].parked = true; }
  // DLSS 5 may give a block back while the pass that asked for it lives on, so a pass's list can name blocks that are gone.
  template <class F> void Each(const Use& v, F f) { for (auto r : v) if (auto it = blocks.find(r); it != blocks.end()) f(r, it->second); }
  uint64_t Missing(const Use& v) { uint64_t n = 0; Each(v, [&](auto, Block& b) { if (b.parked) n += b.bytes; }); return n; }
  bool Bring(const Use& v) {
    std::vector<ID3D12Pageable*> p; Each(v, [&](auto r, Block& b) { if (b.parked) p.push_back(r); });
    if (!p.empty() && FAILED(dev->MakeResident(UINT(p.size()), p.data()))) { Park(Victims(v, ~0ull)); if (FAILED(dev->MakeResident(UINT(p.size()), p.data()))) return false; }
    Each(v, [](auto, Block& b) { b.parked = false; }); return true;
  }
  // Shared blocks are used several times in a row and then not for a while. The longest recent gap is the one that says when they are needed again.
  void Touch(const Use& v) { ++clock; Each(v, [&](auto, Block& b) { b.gap = (std::max)((std::min)(clock - b.used, uint64_t(64)), b.gap - b.gap / 16); b.used = clock; }); }
  uint64_t OnGpu() { uint64_t n = 0; for (auto& b : blocks) if (b.second.gpu && !b.second.parked) n += b.second.bytes; return n; }
  uint64_t Parked() { uint64_t n = 0; for (auto& b : blocks) if (b.second.parked) n += b.second.bytes; return n; }
};

// Notes which resources the barriers in one of our own command lists name while DLSS 5 records into it. Only that list is affected, and
// only for that time: it gets a copy of its table of functions with one entry replaced. Windows gives a list another table when it is
// opened or closed, so this has to be done each time.
struct Watch {
  using Fn = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
  static constexpr int kBarrier = 26, kEntries = 96; static inline Fn real = nullptr; static inline int count = 0; static inline Memory* memory = nullptr; static inline Memory::Use* use = nullptr;
  static void STDMETHODCALLTYPE Barrier(ID3D12GraphicsCommandList* l, UINT n, const D3D12_RESOURCE_BARRIER* b) {
    if (use) for (UINT i = 0; i < n; ++i) {
      ID3D12Resource* two[2] = {b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? b[i].Transition.pResource : b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV ? b[i].UAV.pResource : b[i].Aliasing.pResourceBefore, b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING ? b[i].Aliasing.pResourceAfter : nullptr};
      for (auto r : two) if (auto it = memory->blocks.find(r); it != memory->blocks.end() && it->second.gpu) { ++count; Memory::Add(*use, r); }
    }
    real(l, n, b);
  }
  void*** at; void** before;
  Watch(Memory& m, Memory::Use& u, ID3D12GraphicsCommandList* l) : at(reinterpret_cast<void***>(l)), before(*at) {
    static void* table[kEntries + 1]; static void** copied = nullptr; memory = &m; use = m.owner = &u; count = 0;
    if (copied != before) { if (!CopyRows(table, 0, before - 1, 0, sizeof table, 1)) return; copied = before; real = reinterpret_cast<Fn>(table[1 + kBarrier]); table[1 + kBarrier] = reinterpret_cast<void*>(&Barrier); }
    *at = table + 1;
  }
  ~Watch() { *at = before; use = nullptr; memory->owner = nullptr; }
};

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

// One pass for every 1 of intensity or part of it. The small allowance keeps rounding from adding a pass that does nothing.
int Passes(const NrFrame& f) { return int(std::ceil(std::clamp(f.intensity - .001f, .5f, float(kNrMaxPasses)))); }

// The model changes a picture less the more pixels it has. Working at one size makes the result equally strong at all of them.
void WorkSize(const NrFrame& f, int& w, int& h) {
  w = f.width; h = f.height; if (!f.sameLook) return;
  double k = (std::min)(1920.0 / (std::max)(w, h), 1080.0 / (std::min)(w, h));
  k = (std::max)(k, (std::min)((std::max)(704.0 / w, 400.0 / h), 4096.0 / (std::max)(w, h)));  // very wide or tall: stay big enough for motion estimation
  if (std::abs(k - 1) < .02) return;
  w = (std::max)(64, int(std::lround(w * k))); h = (std::max)(64, int(std::lround(h * k)));
}

// Pictures that only matter while a frame is being made, so effects working at the same size share them.
struct Buffers {
  Texture before;      // the first pass's input, kept only when scaled
  Texture src, color, depth, motion, neural, result;
  ComPtr<ID3D12Resource> upload, readback, depthUpload; uint8_t *up = nullptr, *back = nullptr;
  uint32_t pitch = 0, depthPitch = 0; bool depthDirty = true;
};
struct Pass { NVSDK_NGX_Handle* handle = nullptr; Memory::Use memory; };

struct Session {
  int w = 0, h = 0, format = 0, preset = -1; uint64_t used = 0;
  int nw = 0, nh = 0;  // the size DLSS 5 works at
  bool scaled() const { return nw != w || nh != h; }
  std::shared_ptr<Buffers> buffers;
  std::vector<Pass> passes;               // one DLSS 5 instance per pass, because each keeps its own history
  int ran = 0;                            // how many of them saw the previous frame
  std::unique_ptr<Flow> flow; bool flowFailed = false; int cur = 0; bool prevValid = false;
  bool haveFrame = false; double last = 0;
};

class Engine {
 public:
  std::wstring runtime, data;
  ComPtr<ID3D12Device> dev; ComPtr<ID3D12CommandQueue> queue; LUID luid{};
  ComPtr<ID3D12CommandAllocator> alloc[2], more[kNrMaxPasses - 1]; ComPtr<ID3D12GraphicsCommandList> list[2];
  ComPtr<ID3D12Fence> fence; HANDLE event = nullptr; uint64_t value = 0;
  ComPtr<ID3D12RootSignature> root; ComPtr<ID3D12PipelineState> prep, between, move, finish;
  ComPtr<ID3D12DescriptorHeap> heap; UINT step = 0;
  ComPtr<ID3D12QueryHeap> stamps; ComPtr<ID3D12Resource> stampBuf; uint64_t* stampPtr = nullptr; uint64_t freq = 1;
  HMODULE core = nullptr; NVSDK_NGX_Parameter* params = nullptr;
  NVSDK_NGX_Result (*ngxCreate)(ID3D12GraphicsCommandList*, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**){};
  NVSDK_NGX_Result (*ngxEval)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*){};
  NVSDK_NGX_Result (*ngxRelease)(NVSDK_NGX_Handle*){}; NVSDK_NGX_Result (*ngxShutdown)(ID3D12Device*, void*){};  // the driver also reads a second argument, which the SDK header leaves out
  ComPtr<ID3D11Device5> dev11; ComPtr<ID3D11DeviceContext4> ctx11; ComPtr<ID3D11Fence> fence11;
  HMODULE ofLib = nullptr; NvofD3D11Api of{};
  ComPtr<IDXGIAdapter3> adapter; Memory memory; std::map<Key, std::unique_ptr<Session>> sessions; uint64_t tick = 0;
  std::vector<std::unique_ptr<Session>> stuck;  // could not be released because the GPU does not answer; kept until it is reset
  std::map<std::tuple<int, int, int, int, int>, std::weak_ptr<Buffers>> buffers; bool careful = false;  // careful: always park, after a GPU reset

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
    pick.As(&adapter); memory.dev = dev.Get(); memory.adapter = adapter.Get(); Pipelines(); memory.known = KnownRuntime(); if (!memory.known) NrLog("this NVIDIA file is not known: Save GPU Memory has no effect"); Ngx(pick.Get());
    try { StartFlow(pick.Get()); } catch (const Error& e) { NrLog("motion estimation unavailable: %s", e.what.c_str()); dev11.Reset(); }
  }
  void Pipelines() {
    D3D12_DESCRIPTOR_RANGE r[2]{};
    r[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0}; r[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 4};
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
    D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 24, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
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
  // Sharing relies on how this version of the NVIDIA file uses its memory. Any other version gets separate memory for every pass.
  bool KnownRuntime() {
    const std::wstring p = runtime + L"\\nvngx_dlssnr.dll"; DWORD none = 0; const DWORD n = GetFileVersionInfoSizeW(p.c_str(), &none); std::vector<uint8_t> b(n); VS_FIXEDFILEINFO* v = nullptr; UINT len = 0;
    if (!n || !GetFileVersionInfoW(p.c_str(), 0, n, b.data()) || !VerQueryValueW(b.data(), L"\\", (void**)&v, &len) || !v) return false;
    NrLog("nvngx_dlssnr.dll %u.%u.%u", HIWORD(v->dwFileVersionMS), LOWORD(v->dwFileVersionMS), HIWORD(v->dwFileVersionLS));
    return v->dwFileVersionMS == MAKELONG(9, 310) && HIWORD(v->dwFileVersionLS) == 16;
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
    Get(core, "NVSDK_NGX_D3D12_CreateFeature", ngxCreate); Get(core, "NVSDK_NGX_D3D12_EvaluateFeature", ngxEval); Get(core, "NVSDK_NGX_D3D12_ReleaseFeature", ngxRelease); Get(core, "NVSDK_NGX_D3D12_Shutdown1", ngxShutdown);
    Memory::Active() = &memory; params->Set("ResourceAllocCallback", (void*)&Memory::OnAlloc); params->Set("ResourceReleaseCallback", (void*)&Memory::OnRelease);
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
  void Open(int i) { list[i]->Close(); /* in case the last frame failed halfway */ Check(alloc[i]->Reset(), "allocator reset"); Check(list[i]->Reset(alloc[i].Get(), nullptr), "list reset"); }
  void Run(int i) { Check(list[i]->Close(), "close list"); ID3D12CommandList* l = list[i].Get(); queue->ExecuteCommandLists(1, &l); }
  // Hands over the work so far and carries on with a fresh list. Windows resets the GPU if one piece of work takes too long,
  // which several passes at 4K could. Render waits for the GPU at the end, so these allocators are free again by the next frame.
  void Split(int n) {
    Run(1); auto& a = more[n]; if (!a) Check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)), "allocator");
    Check(a->Reset(), "allocator reset"); Check(list[1]->Reset(a.Get(), nullptr), "list reset");
  }
  void WaitFence() {  // looks again after every wake-up, because an earlier wait that ran out of time may have left the event set
    const double end = Now() + kWaitMs;
    while (fence->GetCompletedValue() < value) {
      const double left = end - Now(); if (left <= 0) Fail("GPU did not finish in time");
      fence->SetEventOnCompletion(value, event); WaitForSingleObject(event, DWORD(left) + 1);
    }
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
    auto cpu = [&](int n) { auto h = heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(slot * 6 + n) * step; return h; };
    int n = 0;
    for (int k = 0; k < 4; ++k) {
      Texture* t = k < (int)srv.size() ? srv.begin()[k] : nullptr; D3D12_SHADER_RESOURCE_VIEW_DESC d{}; d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; d.Texture2D.MipLevels = 1; d.Format = t ? t->fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
      dev->CreateShaderResourceView(t ? t->r.Get() : nullptr, &d, cpu(n++)); if (t) To(i, *t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    for (int k = 0; k < 2; ++k) {
      Texture* t = k < (int)uav.size() ? uav.begin()[k] : nullptr; D3D12_UNORDERED_ACCESS_VIEW_DESC d{}; d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; d.Format = t ? t->fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
      dev->CreateUnorderedAccessView(t ? t->r.Get() : nullptr, nullptr, &d, cpu(n++)); if (t) To(i, *t, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    auto* l = list[i].Get(); ID3D12DescriptorHeap* hs[] = {heap.Get()}; l->SetDescriptorHeaps(1, hs); l->SetComputeRootSignature(root.Get()); l->SetPipelineState(pso);
    l->SetComputeRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0); auto g = heap->GetGPUDescriptorHandleForHeapStart(); g.ptr += UINT64(slot * 6) * step;
    l->SetComputeRootDescriptorTable(1, g); l->Dispatch((c.w + 7) / 8, (c.h + 7) / 8, 1);
  }
  void Stamp(int i, int n) { list[i]->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, n); }
  void CopyTex(int i, Texture& t, ID3D12Resource* buf, uint32_t pitch, bool toTexture) {
    const auto d = t.r->GetDesc(); D3D12_TEXTURE_COPY_LOCATION a{t.r.Get()}, b{buf}; a.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; b.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    b.PlacedFootprint.Footprint = {t.fmt, (UINT)d.Width, d.Height, 1, pitch}; To(i, t, toTexture ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (toTexture) list[i]->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr); else list[i]->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
  }

  // ---- DLSS NR --------------------------------------------------------------------------
  void SetParams(const NrFrame& f, Session& s, bool reset, int pass = 0) {
    auto u = [&](const char* k, unsigned v) { params->Set(k, v); }; auto x = [&](const char* k, float v) { params->Set(k, v); };
    for (auto k : {"Width", "OutWidth", "DLSSNR.InputWidth", "DLSSNR.OutputWidth", "DLSSNR.Width", "DLSSNR.ColorSubrectWidth", "DLSSNR.DepthSubrectWidth", "DLSSNR.MVecSubrectWidth", "DLSSNR.OutputSubrectWidth"}) u(k, s.nw);
    for (auto k : {"Height", "OutHeight", "DLSSNR.InputHeight", "DLSSNR.OutputHeight", "DLSSNR.Height", "DLSSNR.ColorSubrectHeight", "DLSSNR.DepthSubrectHeight", "DLSSNR.MVecSubrectHeight", "DLSSNR.OutputSubrectHeight"}) u(k, s.nh);
    u("CreationNodeMask", 1); u("VisibilityNodeMask", 1); u("DLSSNR.Enabled", 1); u("DLSSNR.Upscaling", 0); u("DLSSNR.DepthInverted", 1);
    u("DLSSNR.Hint.Render.Preset", f.preset); u("DLSSNR.Style", f.style); u("DLSSNR.UseAutoMask", f.autoMask); u("DLSSNR.UICorrection", f.uiCorrection);
    x("DLSSNR.Intensity", std::clamp(f.intensity - pass, 0.f, 1.f)); x("DLSSNR.LocalStructureStrength", f.localStructure); x("DLSSNR.LocalToneStrength", f.localTone);
    x("DLSSNR.SkinStructureStrength", f.skin); x("DLSSNR.GlobalToneStrength", f.globalTone); x("DLSSNR.MVecScaleX", 1); x("DLSSNR.MVecScaleY", 1);
    Buffers& b = *s.buffers; u("DLSSNR.Reset", reset); params->Set("DLSSNR.Color", b.color.r.Get()); params->Set("DLSSNR.Depth", b.depth.r.Get());
    params->Set("DLSSNR.MVec", b.motion.r.Get()); params->Set("DLSSNR.Output", b.neural.r.Get());
  }
  void DropInstance(uint64_t id) {
    for (;;) { auto it = std::find_if(sessions.begin(), sessions.end(), [&](auto& e) { return std::get<0>(e.first) == id; }); if (it == sessions.end()) return; Drop(it->first); }
  }
  bool MemoryTight() {
    DXGI_QUERY_VIDEO_MEMORY_INFO m{}; return adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m)) && m.CurrentUsage > m.Budget / 10 * 7;
  }
  // Parked passes do not show up as GPU memory, but idle clips must not fill the normal memory with them either.
  bool Crowded() { MEMORYSTATUSEX m{sizeof m}; return MemoryTight() || (GlobalMemoryStatusEx(&m) && (memory.Parked() > m.ullTotalPhys / 4 || m.ullAvailPageFile < (2ull << 30))); }
  void Drop(Key id) {
    auto it = sessions.find(id); if (it == sessions.end()) return;
    try { WaitGpu(); for (auto& p : it->second->passes) { memory.Loosen(p.memory); ngxRelease(p.handle); } } catch (const Error&) { stuck.push_back(std::move(it->second)); }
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
    while (s.passes.size() > want) { memory.Loosen(s.passes.back().memory); ngxRelease(s.passes.back().handle); s.passes.pop_back(); }
    s.ran = (std::min)(s.ran, int(want));
    while (s.passes.size() < want) {
      while (Crowded() && DropOldest(&s, kIdle)) {}
      Pass p; auto& h = p.handle; NVSDK_NGX_Result r; memory.preset = f.preset; memory.w = s.nw; memory.h = s.nh;
      do {
        h = nullptr; memory.Begin(p.memory);
        SetParams(f, s, true); Open(0); { Watch w(memory, p.memory, list[0].Get()); r = ngxCreate(list[0].Get(), kDlssNr, params, &h); } memory.End(p.memory);
        if (!memory.Bring(p.memory)) { memory.failed = true; if (h) { memory.Loosen(p.memory); ngxRelease(h); } h = nullptr; continue; }  // the commands are dropped, not run without their memory
        Run(0); WaitGpu();
      }
      while ((NVSDK_NGX_FAILED(r) || !h) && (memory.failed || MemoryTight()) && DropOldest(&s, 0));  // out of memory: other clips have to make room after all
      if (NVSDK_NGX_FAILED(r) || !h) { char b[96]; snprintf(b, sizeof b, "could not create DLSS 5 pass %zu of %zu", s.passes.size() + 1, want); Fail(b, (long)r); }
      s.passes.push_back(std::move(p));
    }
  }
  std::shared_ptr<Buffers> MakeBuffers(const Session& s) {
    auto b = std::make_shared<Buffers>(); const DXGI_FORMAT half = DXGI_FORMAT_R16G16B16A16_FLOAT;
    const DXGI_FORMAT fmt = s.format == NR_RGBA8 ? DXGI_FORMAT_R8G8B8A8_UNORM : s.format == NR_RGBA16 ? DXGI_FORMAT_R16G16B16A16_UNORM : DXGI_FORMAT_R32G32B32A32_FLOAT;
    b->src = Tex(s.w, s.h, fmt); b->result = Tex(s.w, s.h, fmt); b->color = Tex(s.nw, s.nh, half); b->neural = Tex(s.nw, s.nh, half); if (s.scaled()) b->before = Tex(s.nw, s.nh, half);
    b->depth = Tex(s.nw, s.nh, DXGI_FORMAT_R32_FLOAT); b->motion = Tex(s.nw, s.nh, DXGI_FORMAT_R16G16_FLOAT);
    b->pitch = (uint32_t(s.w) * (4u << s.format) + 255) & ~255u; b->upload = Buffer(uint64_t(b->pitch) * s.h, D3D12_HEAP_TYPE_UPLOAD); b->readback = Buffer(uint64_t(b->pitch) * s.h, D3D12_HEAP_TYPE_READBACK);
    Check(b->upload->Map(0, nullptr, (void**)&b->up), "map"); Check(b->readback->Map(0, nullptr, (void**)&b->back), "map");
    b->depthPitch = (uint32_t(s.nw) * 4 + 255) & ~255u; b->depthUpload = Buffer(uint64_t(b->depthPitch) * s.nh, D3D12_HEAP_TYPE_UPLOAD); return b;
  }
  // Gets the GPU ready for one pass, parking what it does not need if space is short or the user wants that. "running" means that
  // earlier passes of this frame may still be using their memory.
  void Room(const NrFrame& f, Pass& p, bool running) {
    auto out = memory.Victims(p.memory, f.saveMemory || careful ? ~0ull : memory.Missing(p.memory));
    if (running && (!out.empty() || memory.Missing(p.memory))) WaitGpu();
    memory.Park(out);
    if (!memory.Bring(p.memory)) Fail("not enough GPU memory for one DLSS 5 pass"); memory.Touch(p.memory);
  }
  Session& Prepare(const NrFrame& f) {
    const Key key{f.session, f.width, f.height, f.format}; auto it = sessions.find(key); int nw, nh; WorkSize(f, nw, nh);
    if (it != sessions.end() && (it->second->preset != f.preset || it->second->nw != nw || it->second->nh != nh)) { Drop(key); it = sessions.end(); }
    while (Crowded() && DropOldest(it == sessions.end() ? nullptr : it->second.get(), kIdle)) {}
    if (it == sessions.end()) {
      while (sessions.size() >= kMaxSessions) DropOldest(nullptr, 0);
      auto s = std::make_unique<Session>(); s->w = f.width; s->h = f.height; s->format = f.format; s->preset = f.preset; s->nw = nw; s->nh = nh;
      auto& shared = buffers[{f.width, f.height, f.format, nw, nh}]; s->buffers = shared.lock();
      if (!s->buffers) shared = s->buffers = MakeBuffers(*s);
      it = sessions.emplace(key, std::move(s)).first;
    }
    Session& s = *it->second; const size_t had = s.passes.size(), want = Passes(f);
    if (had != want) {
      SetPasses(f, s, want);
      DXGI_QUERY_VIDEO_MEMORY_INFO m{}; if (adapter) adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m);
      NrLog("session %llu ready: %dx%d, DLSS 5 at %dx%d, format %d, passes %zu, %zu open, GPU memory %llu of %llu MB, DLSS 5 %llu + %llu parked", f.session, s.w, s.h, s.nw, s.nh, f.format, want, sessions.size(), m.CurrentUsage >> 20, m.Budget >> 20, memory.OnGpu() >> 20, memory.Parked() >> 20);
    }
    s.used = ++tick; return s;
  }

  // ---- one frame ------------------------------------------------------------------------
  void Render(const NrFrame& f, NrTimings& t) {
    Session& s = Prepare(f); const bool follows = s.haveFrame && f.frame > s.last && f.frame - s.last < 2.01 && !f.reset; s.haveFrame = false; Buffers& b = *s.buffers;
    double t0 = Now(); const size_t row = size_t(s.w) * (4u << s.format);
    if (!CopyRows(b.up, b.pitch, f.src, f.srcPitch, row, s.h)) Fail("could not read the source picture");
    double t1 = Now(); t.copyIn = float(t1 - t0);
    // The optical flow hardware rejects small shared pictures, as used by reduced-size previews.
    const bool wantFlow = f.motion > 0 && dev11 && !s.flowFailed && s.nw >= 704 && s.nh >= 400;
    if (!wantFlow || (s.flow && s.flow->quality != f.motion)) { if (s.flow) WaitGpu(); s.flow.reset(); s.prevValid = false; }
    if (wantFlow && !s.flow) {
      try { s.flow = MakeFlow(s.nw, s.nh, f.motion); } catch (const Error& e) { NrLog("motion estimation off: %s", e.what.c_str()); s.flowFailed = true; }
    }
    bool useMotion = s.flow && s.prevValid && follows; Constants c{}; c.w = s.nw; c.h = s.nh; c.fromW = s.w; c.fromH = s.h; c.linear = f.linearLight; c.detail = f.detail; c.color = f.color;
    c.hlStart = f.hlStart; c.hlEnd = (std::max)(f.hlStart, f.hlEnd); c.hlMix = f.hlMix; c.view = f.view; c.hasMotion = s.flow != nullptr;
    Room(f, s.passes[0], false);  // before anything is recorded: other effects share these pictures and must not see a half-made frame
    Open(0); Stamp(0, 0); CopyTex(0, b.src, b.upload.Get(), b.pitch, true);
    Dispatch(0, prep.Get(), 0, {&b.src}, {&b.color, s.flow ? &s.flow->in12 : nullptr}, c);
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
      if (st) { NrLog("motion estimation off for %dx%d: status %d", s.nw, s.nh, int(st)); s.flowFailed = true; useMotion = false; } c.fw = o.fw; c.fh = o.fh; c.grid = float(o.grid);
    }
    c.hasMotion = useMotion; Open(1); Stamp(1, 2); const float* depth = s.scaled() ? nullptr : f.depth;
    if (b.depthDirty || depth) {
      uint8_t* d = nullptr; Check(b.depthUpload->Map(0, nullptr, (void**)&d), "map");
      for (int y = 0; y < s.nh; ++y) if (depth) memcpy(d + size_t(y) * b.depthPitch, depth + size_t(y) * s.nw, size_t(s.nw) * 4); else memset(d + size_t(y) * b.depthPitch, 0, size_t(s.nw) * 4);
      b.depthUpload->Unmap(0, nullptr); CopyTex(1, b.depth, b.depthUpload.Get(), b.depthPitch, true); b.depthDirty = depth != nullptr;
    }
    if (s.scaled()) { To(1, b.color, D3D12_RESOURCE_STATE_COPY_SOURCE); To(1, b.before, D3D12_RESOURCE_STATE_COPY_DEST); list[1]->CopyResource(b.before.r.Get(), b.color.r.Get()); }
    Dispatch(1, move.Get(), 1, {useMotion ? &s.flow->out12 : nullptr}, {&b.motion}, c); if (useMotion) To(1, s.flow->out12, D3D12_RESOURCE_STATE_COMMON);
    Stamp(1, 3); NVSDK_NGX_Result r = NVSDK_NGX_Result_Success; const int runs = f.view ? 1 : int(s.passes.size());  // the other views do not show the DLSS 5 result
    // When every pass remembers earlier frames the delay adds up, and old reflections linger for a second or more. With lessLag only one
    // does: the last pass, which also steadies the ones before it, unless that pass is too weak to do so.
    const int keeper = std::clamp(int(f.intensity + .5f) - 1, 0, runs - 1);
    for (int k = 0; k < runs && !NVSDK_NGX_FAILED(r); ++k) {
      if (k) { Split(k - 1); Room(f, s.passes[k], true); }
      D3D12_RESOURCE_BARRIER wait{}; wait.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; list[1]->ResourceBarrier(1, &wait);  // passes share their working memory
      if (k) Dispatch(1, between.Get(), 3, {&b.neural, s.scaled() ? &b.before : &b.src}, {&b.color}, c);
      for (Texture* x : {&b.color, &b.depth, &b.motion}) To(1, *x, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      To(1, b.neural, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      SetParams(f, s, !follows || k >= s.ran || (f.lessLag && k != keeper), k); { Watch w(memory, s.passes[k].memory, list[1].Get()); r = ngxEval(list[1].Get(), s.passes[k].handle, params, nullptr); }
      if (memory.known && !Watch::count) {  // every pass names its textures; if one does not, parking is not safe
        NrLog("cannot tell what DLSS 5 uses: Save GPU Memory has no effect"); memory.known = false; for (auto& b : memory.blocks) if (b.second.gpu) Memory::Add(s.passes[k].memory, b.first);
      }
      if (memory.Missing(s.passes[k].memory)) {  // it took over memory of a released pass, which may have been parked
        WaitGpu(); if (!memory.Bring(s.passes[k].memory)) { while (DropOldest(nullptr, 0)) {} Fail("not enough GPU memory for one DLSS 5 pass"); }  // the frame is half recorded, so nothing that shares its pictures can stay
      }
      To(1, b.neural, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    Stamp(1, 4);
    c.w = s.w; c.h = s.h; c.fromW = s.nw; c.fromH = s.nh;
    Dispatch(1, finish.Get(), 2, {&b.src, &b.neural, &b.motion, s.scaled() ? &b.before : nullptr}, {&b.result}, c); CopyTex(1, b.result, b.readback.Get(), b.pitch, false); Stamp(1, 5);
    list[1]->ResolveQueryData(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 6, stampBuf.Get(), 0); Run(1); double t2 = Now(); t.submit = float(t2 - t1);
    WaitGpu(); CheckNgx(r, "evaluate DLSS NR"); double t3 = Now(); t.wait = float(t3 - t2);
    if (!CopyRows(f.dst, f.dstPitch, b.back, b.pitch, row, s.h)) Fail("could not write the output picture");
    t.copyOut = float(Now() - t3); auto ms = [&](int from, int to) { return float(double(int64_t(stampPtr[to] - stampPtr[from])) * 1000.0 / double(freq)); };
    t.gpuPrep = ms(0, 1); t.gpuMotion = ms(1, 3); t.gpuNeural = ms(3, 4); t.gpuFinish = ms(4, 5); t.usedMotion = useMotion; t.reset = !follows;
    s.prevValid = s.flow != nullptr; if (s.flow) s.cur = 1 - s.cur; s.haveFrame = true; s.last = f.frame; s.ran = runs;
  }
};
// Starting DLSS 5 takes a few seconds, so the engine lives until exit, unless Windows resets the GPU.
std::mutex g_lock; Engine* g_engine = nullptr; int g_failures = 0, g_resets = 0;
int g_lost = 0; double g_lostAt[3]{}, g_retryAt = 0;  // losses since the last good frame, when the last three happened, and when to try again
std::tuple<int, int, int, int, int, int, int> g_failed;  // the settings of the last frame that failed
// After a reset nothing on the GPU can be used again. Lets go of all of it, so the next frame starts afresh without restarting VEGAS.
void CloseNgx(Engine* e) {
  static uint8_t extra[4096]{}; if (e->ngxShutdown) e->ngxShutdown(e->dev.Get(), extra);
}
void Close(Engine* e) {
  e->sessions.clear(); e->stuck.clear();
  // Windows only hands out a working device once nothing holds on to the lost one, and DLSS 5 leaves its memory behind.
  std::vector<ID3D12Resource*> left; for (auto& b : e->memory.blocks) left.push_back(b.first); for (auto r : left) while (r->Release()) {}
  Memory::Active() = nullptr; HANDLE event = e->event; delete e; if (event) CloseHandle(event);
}
bool Quietly(void (*f)(Engine*), Engine* e) { __try { f(e); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
void Discard(Engine* e) {
  const bool a = Quietly(CloseNgx, e), b = Quietly(Close, e); Memory::Active() = nullptr; if (!a || !b) NrLog("the old engine did not close properly (%d%d)", a, b);
}
bool Recover() {
  if (!g_engine || SUCCEEDED(g_engine->dev->GetDeviceRemovedReason())) return false;
  Discard(g_engine); g_engine = nullptr; ++g_resets; const double now = Now();
  // A frame that resets the GPU every time must not do so for long: Windows itself can crash if that happens too often.
  if (++g_lost >= 3 && now - g_lostAt[1] < 60000) g_retryAt = now + 60000;
  g_lostAt[0] = g_lostAt[1]; g_lostAt[1] = g_lostAt[2]; g_lostAt[2] = now;
  NrLog("Windows reset the GPU; starting DLSS 5 again (%d)%s", g_resets, now < g_retryAt ? " in a minute, because it happened three times" : ""); return true;
}
}  // namespace

bool NrRender(const NrFrame& f, const std::wstring& dir, NrTimings* out) {
  std::lock_guard<std::mutex> g(g_lock); NrTimings t{};
  const auto settings = std::make_tuple(f.width, f.height, f.format, f.preset, Passes(f), int(f.sameLook), int(f.saveMemory));
  if (g_failures >= 30) { if ((!g_engine && !g_resets) || settings == g_failed) return false; g_failures = 0; }  // stop trying until something changes
  if (!g_engine && g_resets) { if (settings != g_failed) g_lost = 0; if (Now() < g_retryAt || g_lost >= 6) return false; }
  for (int attempt = 0;; ++attempt) try {
    if (!g_engine) {
      auto* e = new Engine; e->careful = g_resets > 0;
      try { e->Start(dir); } catch (...) { if (g_resets) { Discard(e); g_retryAt = Now() + 2000; } else g_failures = 30; throw; }  // the first start fails for good, a restart may only be too early
      g_engine = e;
    }
    g_engine->Render(f, t); g_failures = g_lost = 0; if (out) *out = t; return true;
  } catch (const Error& e) {
    NrLog("ERROR frame %.2f: %s", f.frame, e.what.c_str()); if (Recover() && attempt == 0 && Now() >= g_retryAt) continue;  // try the same frame once more, so a render does not end up with a gap
    ++g_failures; g_failed = settings; if (g_engine) g_engine->DropInstance(f.session); return false;
  }
}
void NrReleaseSession(uint64_t id) { std::lock_guard<std::mutex> g(g_lock); if (g_engine) g_engine->DropInstance(id); }
void NrShutdown() { std::lock_guard<std::mutex> g(g_lock); if (g_engine) while (!g_engine->sessions.empty()) g_engine->Drop(Key(g_engine->sessions.begin()->first)); }

extern "C" __declspec(dllexport) int NrTestRender(const NrFrame* f, NrTimings* t) { return NrRender(*f, NrRuntimeDir(), t); }
extern "C" __declspec(dllexport) void NrTestShutdown() { NrShutdown(); }
// Test hooks: lose the GPU as a reset by Windows would, and report memory in MB.
extern "C" __declspec(dllexport) void NrTestLose() { ID3D12Device5* d = nullptr; if (g_engine && SUCCEEDED(g_engine->dev->QueryInterface(__uuidof(ID3D12Device5), (void**)&d))) { d->RemoveDevice(); d->Release(); } }
extern "C" __declspec(dllexport) void NrTestMemory(uint64_t* m) {
  DXGI_QUERY_VIDEO_MEMORY_INFO i{}; if (!g_engine) return; g_engine->adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &i);
  m[0] = i.CurrentUsage >> 20; m[1] = i.Budget >> 20; m[2] = g_engine->memory.OnGpu() >> 20; m[3] = g_engine->memory.Parked() >> 20;
}
