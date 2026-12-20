#if defined(__linux__) && !defined(__ANDROID__)
#include "gpu/sr_present.h"

#include "core/log.h"

#if XBE_LEIASR
#include <sr/sr.h>
#include <sr/sr_vk.h>

#include <chrono>
#include <thread>

namespace gpu {

namespace {

const char* Why(SrResult r) {
    const char* s = srResultToString(r);
    return s ? s : "?";
}

class Weaver final : public LeiaWeaver {
public:
    ~Weaver() override {
        if (weaver_) srDestroyWeaver(weaver_);
        if (display_) srDestroyDisplay(display_);
        if (instance_) srDestroyInstance(instance_);
    }

    bool Start(void* device, void* phys, void* queue, void* pool, uint64_t window, bool wayland) {
        SrInstanceCreateInfo ici{};
        ici.applicationName = "Conker: Live & Recompiled";
        if (const SrResult r = srCreateInstance(&ici, &instance_); SR_FAILED(r)) {
            const char* loader = srGetLastLoaderError();
            LOGR("leiasr: the runtime isn't there (%s%s%s): install Leia's leiasr-runtime package, or point SR_RUNTIME_PATH "
                 "at it",
                 Why(r), loader && *loader ? ", " : "", loader ? loader : "");
            instance_ = nullptr;
            return false;
        }
        char version[64] = {};
        if (SR_SUCCEEDED(srGetRuntimeVersion(instance_, version, sizeof(version)))) LOGR("leiasr: runtime %s", version);
        // the display the window is on, else the first: its readiness is what says whether to weave
        SrDisplayCreateInfo dci{};
        dci.window = wayland ? 0 : SrNativeWindowHandle(window);
        if (SR_FAILED(srCreateDisplay(instance_, &dci, &display_))) display_ = nullptr;
        SrWeaverCreateInfoVulkan wci;
        wci.device = device;
        wci.physicalDevice = phys;
        wci.graphicsQueue = queue;
        wci.commandPool = pool;
        // X11: the window, whose place on the panel the runtime reads itself. Wayland tells no one where a window is:
        // the surface is a key alone, and the place is given as the panel's corner, right for full screen only
        wci.window = SrNativeWindowHandle(window);
        // waits for the queue to go idle: made while the device is (VulkanBackend::CreateSwapChain)
        if (const SrResult r = srCreateWeaverVulkan(instance_, &wci, &weaver_); SR_FAILED(r)) {
            LOGR("leiasr: no Vulkan weaver (%s)", Why(r));
            weaver_ = nullptr;
            return false;
        }
        if (const SrResult r = srInitialize(instance_); SR_FAILED(r)) {
            LOGR("leiasr: the runtime didn't start (%s)", Why(r));
            return false;
        }
        // where the eyes will be when a picture is seen: as on Windows, the one on its way and the one on screen
        srWeaverSetLatencyInFrames(weaver_, 2);
        if (wayland) {
            if (SR_FAILED(srWeaverSetPresentOrigin(weaver_, 0, 0)))
                LOGR("leiasr: this runtime can't be told where the window is: the weave may be off in a window");
            LOGR("leiasr: Wayland: the window's place on the panel isn't known, the weave is right in full screen");
        }
        // the service may still be finding the panel just after it starts
        for (int i = 0; i < 20 && !Ready(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        checked_ = std::chrono::steady_clock::now();
        ready_ = Ready();
        LOGR("leiasr: started (Vulkan weaver)%s", ready_ ? "" : ", no 3D display answers yet");
        return true;
    }

    bool Display() override {
        // asked again every two seconds: a display turned on, or unplugged, while the game runs
        const auto now = std::chrono::steady_clock::now();
        if (now - checked_ >= std::chrono::seconds(2)) {
            checked_ = now;
            ready_ = Ready();
        }
        return ready_;
    }

    bool Weave(void* cmd, uint64_t input, int32_t w, int32_t h, int32_t format, uint64_t framebuffer, int32_t out_w,
               int32_t out_h, int32_t out_format) override {
        bool ok = SR_SUCCEEDED(srWeaverSetInputTextureVulkan(weaver_, input, w, h, format));
        ok = ok && SR_SUCCEEDED(srWeaverSetOutputFrameBufferVulkan(weaver_, framebuffer, out_w, out_h, out_format));
        ok = ok && SR_SUCCEEDED(srWeaverSetViewportVulkan(weaver_, 0, 0, out_w, out_h));
        ok = ok && SR_SUCCEEDED(srWeaverSetScissorRectVulkan(weaver_, 0, 0, out_w, out_h));
        ok = ok && SR_SUCCEEDED(srWeaverSetCommandBufferVulkan(weaver_, cmd));
        if (!ok) {
            LOG_FIRST(4, "leiasr: the weaver refused this picture's images");
            return false;
        }
        if (const SrResult r = srWeaverWeave(weaver_); SR_FAILED(r)) {
            LOG_FIRST(4, "leiasr: weaving failed (%s)", Why(r));
            return false;
        }
        return true;
    }

private:
    bool Ready() const {
        if (!display_) return false;
        SrBool32 valid = SR_FALSE;
        return SR_SUCCEEDED(srDisplayIsValid(display_, &valid)) && valid == SR_TRUE;
    }

    SrInstance instance_ = nullptr;
    SrDisplay display_ = nullptr;
    SrWeaver weaver_ = nullptr;
    std::chrono::steady_clock::time_point checked_{};
    bool ready_ = false;
};

}  // namespace

std::unique_ptr<LeiaWeaver> LeiaWeaver::Make(void* device, void* phys, void* queue, void* pool, uint64_t window,
                                         bool wayland) {
    if (!window) {
        LOGR("leiasr: the window has no X11 or Wayland handle to weave for");
        return nullptr;
    }
    auto w = std::make_unique<Weaver>();
    if (!w->Start(device, phys, queue, pool, window, wayland)) return nullptr;
    return w;
}

}  // namespace gpu

#else  // built without Leia's SDK (-DXBE_LEIASR=OFF)

namespace gpu {

std::unique_ptr<LeiaWeaver> LeiaWeaver::Make(void*, void*, void*, void*, uint64_t, bool) {
    LOGR("leiasr: this build has no LeiaSR support (configured with XBE_LEIASR off)");
    return nullptr;
}

}  // namespace gpu

#endif
#endif
