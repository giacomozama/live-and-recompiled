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

#include <cstring>
#include <filesystem>
#include <string>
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
        return true;
    }

    void* Image(uint32_t i) override { return i < slots_.size() ? slots_[i].handle : nullptr; }

    bool Present(uint32_t i, bool vsync) override {
        if (i >= slots_.size() || lost_) return false;
        Slot& s = slots_[i];
        // the renderer's submission for this picture went to the GPU before this: the wait for it is the GPU's
        if (const HRESULT got = s.mutex->AcquireSync(kWeaveKey, 2000); got != S_OK) {
            LOGR("leiasr: picture %u never came (%08lX)", i, (unsigned long)got);
            lost_ = true;
            return false;
        }
        bool can = false;
        ComPtr<ID3D11Texture2D> back;
        ComPtr<ID3D11RenderTargetView> rtv;
        bool ok = Try("asking for the display", [&] { can = rt_->can_weave(weaver_); }) &&
                  SUCCEEDED(chain_->GetBuffer(0, IID_PPV_ARGS(&back))) &&
                  SUCCEEDED(device_->CreateRenderTargetView(back.Get(), nullptr, &rtv));
        if (ok && can) {
            ID3D11RenderTargetView* to = rtv.Get();
            d3d_->OMSetRenderTargets(1, &to, nullptr);
            const D3D11_VIEWPORT vp{0, 0, float(w_), float(h_), 0, 1};
            d3d_->RSSetViewports(1, &vp);
            ok = Try("weaving", [&] {
                rt_->set_input(weaver_, s.view.Get());
                rt_->weave(weaver_, w_, h_);
            });
        } else if (ok) {
            const D3D11_BOX left{0, 0, 0, w_, h_, 1};
            d3d_->CopySubresourceRegion(back.Get(), 0, 0, 0, 0, s.texture.Get(), 0, &left);
        }
        s.mutex->ReleaseSync(kRenderKey);
        if (!ok) {
            lost_ = true;
            return false;
        }
        const int state = can ? 1 : 2;
        if (stereo::g_sr_state.exchange(state) != state)
            LOGR("leiasr: %s", can ? "weaving for the 3D display" : "no 3D display answers the runtime, the picture is shown flat");
        const HRESULT r = chain_->Present(vsync ? 1 : 0, !vsync && tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
        if (FAILED(r)) {
            LOGR("leiasr: present failed (%08lX)", (unsigned long)r);
            lost_ = true;
        }
        return !lost_;
    }

private:
    static constexpr UINT kBuffers = 2;
    struct Slot {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        ComPtr<IDXGIKeyedMutex> mutex;
        HANDLE handle = nullptr;
    };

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
    bool tearing_ = false, lost_ = false;
    std::vector<Slot> slots_;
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
