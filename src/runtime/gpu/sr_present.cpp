#ifdef _WIN32
#include "gpu/sr_present.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "core/log.h"
#include "gpu/stereo.h"

namespace gpu {

namespace {

using Microsoft::WRL::ComPtr;

// The runtime's functions used here, by the names its modules export (x64, MSVC). The weaver is its PredictingDX11Weaver,
// which the runtimes so far export as plain (non virtual) member functions, the object their first argument. Its size
// isn't known here: it holds a pointer to what it really is, and gets far more room than that, zeroed
struct Runtime {
    HMODULE core = nullptr, directx = nullptr;
    void* (*context_new)() = nullptr;
    void (*context_init)(void*) = nullptr;
    void (*context_delete)(void*) = nullptr;
    void* (*weaver_ctor)(void* self, void* context, ID3D11Device*, ID3D11DeviceContext*, UINT w, UINT h, HWND) = nullptr;
    void (*weaver_dtor)(void* self) = nullptr;
    void (*set_input)(void* self, ID3D11ShaderResourceView*) = nullptr;
    void (*set_latency)(void* self, uint64_t frames) = nullptr;
    bool (*can_weave)(void* self) = nullptr;
    void (*weave)(void* self, UINT w, UINT h) = nullptr;
};
constexpr size_t kWeaverRoom = 4096;

// Runs f; false when it threw. The runtime throws C++ exceptions of its own compiler's, which this one's catch doesn't
// take: they are structured exceptions underneath, as a crash in it is
template <typename F>
bool Guarded(F& f, unsigned long& code) {
    __try {
        f();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        code = GetExceptionCode();
        return false;
    }
}
template <typename F>
bool Try(const char* what, F f) {
    unsigned long code = 0;
    if (Guarded(f, code)) return true;
    LOGR("leiasr: %s failed (%08lX%s)", what, code, code == 0xE06D7363 ? ", the runtime refused" : "");
    return false;
}

// where the runtime is: its installer writes the folder here, whichever brand's software brought it
std::filesystem::path RuntimeDir() {
    std::error_code ec;
    for (const wchar_t* key : {L"SOFTWARE\\Dimenco\\Simulated Reality", L"SOFTWARE\\LeiaSR\\Platform", L"SOFTWARE\\LeiaSR"}) {
        wchar_t dir[1024];
        DWORD n = sizeof(dir);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, nullptr, RRF_RT_REG_SZ, nullptr, dir, &n) != ERROR_SUCCESS || !dir[0]) continue;
        for (const wchar_t* sub : {L"bin", L""}) {
            const std::filesystem::path p = std::filesystem::path(dir) / sub;
            if (std::filesystem::exists(p / L"SimulatedRealityCore.dll", ec)) return p;
        }
    }
    wchar_t files[MAX_PATH];
    if (!GetEnvironmentVariableW(L"ProgramFiles", files, MAX_PATH)) return {};
    for (const wchar_t* at : {L"Acer\\SpatialLabs\\Platform\\bin", L"LeiaSR\\Platform\\bin", L"Simulated Reality\\bin"}) {
        const std::filesystem::path p = std::filesystem::path(files) / at;
        if (std::filesystem::exists(p / L"SimulatedRealityCore.dll", ec)) return p;
    }
    return {};
}

// loaded once, and kept: the runtime's threads outlive a context
const Runtime* Load() {
    static const Runtime* const loaded = []() -> const Runtime* {
        static Runtime r;
        const std::filesystem::path dir = RuntimeDir();
        if (dir.empty()) {
            LOGR("leiasr: the runtime isn't installed (it comes with the display's software, Acer SpatialLabs or Samsung's)");
            return nullptr;
        }
        auto load = [&](const wchar_t* name) {
            return LoadLibraryExW((dir / name).c_str(), nullptr,
                                  LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        };
        r.core = load(L"SimulatedRealityCore.dll");
        r.directx = load(L"SimulatedRealityDirectX.dll");
        if (!r.core || !r.directx) {
            LOGR("leiasr: the runtime in %s didn't load (%lu)", dir.string().c_str(), GetLastError());
            return nullptr;
        }
        bool all = true;
        auto get = [&](HMODULE m, auto& to, const char* name) {
            to = reinterpret_cast<std::remove_reference_t<decltype(to)>>(reinterpret_cast<void*>(GetProcAddress(m, name)));
            if (!to) LOGR("leiasr: the runtime has no %s", name);
            all = all && to;
        };
        get(r.core, r.context_new, "newSRContext");
        get(r.core, r.context_init, "initializeSRContext");
        get(r.core, r.context_delete, "deleteSRContext");
        get(r.directx, r.weaver_ctor,
            "??0PredictingDX11Weaver@SR@@QEAA@AEAVSRContext@1@PEAUID3D11Device@@PEAUID3D11DeviceContext@@IIPEAUHWND__@@@Z");
        get(r.directx, r.weaver_dtor, "??1PredictingDX11Weaver@SR@@QEAA@XZ");
        get(r.directx, r.set_input, "?setInputFrameBuffer@DX11WeaverBase@SR@@QEAAXPEAUID3D11ShaderResourceView@@@Z");
        get(r.directx, r.set_latency, "?setLatencyInFrames@PredictingDX11Weaver@SR@@QEAAX_K@Z");
        get(r.directx, r.can_weave, "?canWeave@DX11WeaverBase@SR@@QEAA_NXZ");
        get(r.directx, r.weave, "?weave@DX11WeaverBase@SR@@QEAAXII@Z");
        if (!all) return nullptr;
        LOGR("leiasr: the runtime in %s", dir.string().c_str());
        return &r;
    }();
    return loaded;
}

class Presenter final : public SrPresenter {
public:
    ~Presenter() override {
        // the pictures still waiting are let go: the swap chain they were for is going
        if (thread_.joinable()) {
            {
                std::lock_guard<std::mutex> lock(m_);
                stop_ = true;
            }
            wake_.notify_all();
            thread_.join();
        }
        if (d3d_) {
            d3d_->ClearState();
            d3d_->Flush();
        }
        if (made_) Try("letting the weaver go", [&] { rt_->weaver_dtor(weaver_); });
        if (sr_) Try("letting the context go", [&] { rt_->context_delete(sr_); });
        for (Slot& s : slots_)
            if (s.handle) CloseHandle(s.handle);
    }

    bool Start(HWND hwnd, const uint8_t* luid, uint32_t w, uint32_t h, uint32_t images) {
        w_ = w;
        h_ = h;
        rt_ = Load();
        if (!rt_) return false;
        // newSRContext gives null where the runtime's service isn't there
        if (!Try("making a context", [&] { sr_ = rt_->context_new(); }) || !sr_) {
            LOGR("leiasr: no context: the runtime's service isn't running");
            return false;
        }
        if (!Device(hwnd, luid) || !Images(images)) return false;
        // the weaver asks the context for its eye tracking, so it is made before the context starts
        if (!Try("making the weaver", [&] { rt_->weaver_ctor(weaver_, sr_, device_.Get(), d3d_.Get(), 2 * w, h, hwnd); }))
            return false;
        made_ = true;
        if (!Try("starting the context", [&] { rt_->context_init(sr_); })) return false;
        // where the eyes will be when a picture is seen: the one on its way and the one on screen
        Try("setting the latency", [&] { rt_->set_latency(weaver_, kBuffers); });
        LOGR("leiasr: started, eyes of %ux%u", w, h);
        // from here on the Direct3D device and the weaver are this thread's alone
        thread_ = std::thread([this] { Run(); });
        return true;
    }

    void* Image(uint32_t i) override { return i < slots_.size() ? slots_[i].handle : nullptr; }

    // Weaving and the swap chain's Present are a thread's of their own. Present waits for the GPU to finish the
    // picture (the texture's keyed mutex) and, with V-Sync, for a refresh: on the render thread each of a frame's
    // pictures held it for a refresh (three a frame at 165 Hz: 18 ms of every frame, the game at half its rate with
    // both the GPU and the render thread idle most of it). Here the render thread only queues the picture
    bool Present(uint32_t i, bool vsync) override {
        if (i >= slots_.size() || lost_.load(std::memory_order_relaxed)) return false;
        std::unique_lock<std::mutex> lock(m_);
        // no more waiting than a frame's worth: past that the display is what holds the pictures up, and the render
        // thread waits here as it would on a swap chain with no image free, the pictures no later for it
        room_.wait(lock, [&] { return queue_.size() < kMostQueued || lost_.load(std::memory_order_relaxed); });
        if (lost_.load(std::memory_order_relaxed)) return false;
        queue_.push_back({i, vsync});
        slots_[i].queued++;
        lock.unlock();
        wake_.notify_one();
        return true;
    }

    void WaitFree(uint32_t i) override {
        if (i >= slots_.size()) return;
        std::unique_lock<std::mutex> lock(m_);
        room_.wait(lock, [&] { return !slots_[i].queued || lost_.load(std::memory_order_relaxed); });
    }

private:
    static constexpr UINT kBuffers = 2;
    static constexpr size_t kMostQueued = 4;
    struct Slot {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        ComPtr<IDXGIKeyedMutex> mutex;
        HANDLE handle = nullptr;
        uint32_t queued = 0;  // times in queue_ or being woven (m_)
    };
    struct Job {
        uint32_t i;
        bool vsync;
    };

    void Run() {
        // named for debuggers and the sampler, where the system can (Windows 10 1607)
        using Fn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        if (auto set = reinterpret_cast<Fn>(reinterpret_cast<void*>(
                GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))))
            set(GetCurrentThread(), L"leiasr present");
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(m_);
                wake_.wait(lock, [&] { return stop_ || !queue_.empty(); });
                if (stop_) return;
                job = queue_.front();
            }
            if (!lost_.load(std::memory_order_relaxed) && !Weave(job.i, job.vsync)) lost_.store(true);
            {
                std::lock_guard<std::mutex> lock(m_);
                queue_.pop_front();
                slots_[job.i].queued--;
            }
            room_.notify_all();
        }
    }

    // on the presenting thread: image i woven onto the swap chain's back buffer and shown
    bool Weave(uint32_t i, bool vsync) {
        Slot& s = slots_[i];
        // the renderer's submission for this picture went to the GPU before this: the wait for it is the GPU's
        if (const HRESULT got = s.mutex->AcquireSync(kWeaveKey, 2000); got != S_OK) {
            LOGR("leiasr: picture %u never came (%08lX)", i, (unsigned long)got);
            return false;
        }
        bool can = false;
        // the swap chain's one back buffer (flip model: buffer 0 is always the one to draw), its view kept
        bool ok = Try("asking for the display", [&] { can = rt_->can_weave(weaver_); });
        if (ok && !back_view_) {
            ok = SUCCEEDED(chain_->GetBuffer(0, IID_PPV_ARGS(&back_))) &&
                 SUCCEEDED(device_->CreateRenderTargetView(back_.Get(), nullptr, &back_view_));
        }
        if (ok && can) {
            ID3D11RenderTargetView* to = back_view_.Get();
            d3d_->OMSetRenderTargets(1, &to, nullptr);
            const D3D11_VIEWPORT vp{0, 0, float(w_), float(h_), 0, 1};
            d3d_->RSSetViewports(1, &vp);
            ok = Try("weaving", [&] {
                rt_->set_input(weaver_, s.view.Get());
                rt_->weave(weaver_, w_, h_);
            });
        } else if (ok) {
            const D3D11_BOX left{0, 0, 0, w_, h_, 1};
            d3d_->CopySubresourceRegion(back_.Get(), 0, 0, 0, 0, s.texture.Get(), 0, &left);
        }
        s.mutex->ReleaseSync(kRenderKey);
        if (!ok) return false;
        const int state = can ? 1 : 2;
        if (stereo::g_sr_state.exchange(state) != state)
            LOGR("leiasr: %s", can ? "weaving for the 3D display" : "no 3D display answers the runtime, the picture is shown flat");
        const HRESULT r = chain_->Present(vsync ? 1 : 0, !vsync && tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
        if (FAILED(r)) {
            LOGR("leiasr: present failed (%08lX)", (unsigned long)r);
            return false;
        }
        return true;
    }

    bool Device(HWND hwnd, const uint8_t* luid) {
        ComPtr<IDXGIFactory5> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            LOGR("leiasr: no DXGI factory");
            return false;
        }
        ComPtr<IDXGIAdapter1> adapter, at;
        for (UINT i = 0; factory->EnumAdapters1(i, at.ReleaseAndGetAddressOf()) == S_OK; i++) {
            DXGI_ADAPTER_DESC1 d{};
            if (SUCCEEDED(at->GetDesc1(&d)) && !std::memcmp(&d.AdapterLuid, luid, sizeof(LUID))) adapter = at;
        }
        if (!adapter) {
            LOGR("leiasr: the renderer's GPU isn't one Direct3D lists");
            return false;
        }
        const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        HRESULT r = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &level, 1,
                                      D3D11_SDK_VERSION, &device_, nullptr, &d3d_);
        if (FAILED(r)) {
            LOGR("leiasr: no Direct3D 11 device (%08lX)", (unsigned long)r);
            return false;
        }
        BOOL tearing = FALSE;
        tearing_ = SUCCEEDED(factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))) && tearing;
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = w_;
        sd.Height = h_;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = kBuffers;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Scaling = DXGI_SCALING_NONE;  // the pattern fits the display's pixels: never stretched
        sd.Flags = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
        r = factory->CreateSwapChainForHwnd(device_.Get(), hwnd, &sd, nullptr, nullptr, &chain_);
        if (FAILED(r)) {
            LOGR("leiasr: no swap chain (%08lX)", (unsigned long)r);
            return false;
        }
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        // a picture waits behind one other at most: the eyes' place is foretold for when it is seen
        ComPtr<IDXGIDevice1> dxgi;
        if (SUCCEEDED(device_.As(&dxgi))) dxgi->SetMaximumFrameLatency(1);
        return true;
    }

    bool Images(uint32_t n) {
        slots_.resize(n);
        for (Slot& s : slots_) {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = 2 * w_;
            d.Height = h_;
            d.MipLevels = d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
            ComPtr<IDXGIResource1> shared;
            HRESULT r = device_->CreateTexture2D(&d, nullptr, &s.texture);
            if (SUCCEEDED(r)) r = device_->CreateShaderResourceView(s.texture.Get(), nullptr, &s.view);
            if (SUCCEEDED(r)) r = s.texture.As(&s.mutex);
            if (SUCCEEDED(r)) r = s.texture.As(&shared);
            if (SUCCEEDED(r))
                r = shared->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &s.handle);
            if (FAILED(r)) {
                LOGR("leiasr: no shared texture of %ux%u (%08lX)", 2 * w_, h_, (unsigned long)r);
                return false;
            }
        }
        return true;
    }

    const Runtime* rt_ = nullptr;
    uint32_t w_ = 0, h_ = 0;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> d3d_;
    ComPtr<IDXGISwapChain1> chain_;
    ComPtr<ID3D11Texture2D> back_;
    ComPtr<ID3D11RenderTargetView> back_view_;
    bool tearing_ = false;
    std::atomic<bool> lost_{false};
    std::vector<Slot> slots_;
    // the pictures to weave, in order, and the thread that does (m_ guards queue_, Slot::queued and stop_)
    std::mutex m_;
    std::condition_variable wake_, room_;
    std::deque<Job> queue_;
    bool stop_ = false;
    std::thread thread_;
    void* sr_ = nullptr;
    bool made_ = false;
    alignas(16) uint8_t weaver_[kWeaverRoom] = {};
};

}  // namespace

std::unique_ptr<SrPresenter> SrPresenter::Make(void* hwnd, const uint8_t* luid, uint32_t w, uint32_t h, uint32_t images) {
    auto p = std::make_unique<Presenter>();
    if (!hwnd || !p->Start(static_cast<HWND>(hwnd), luid, w, h, images)) {
        stereo::g_sr_state = 3;
        return nullptr;
    }
    return p;
}

}  // namespace gpu
#endif
