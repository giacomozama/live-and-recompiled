// The renderer the settings name
#include "gpu/backend.h"
#include "core/diag.h"

#include "app/app.h"
#include "core/log.h"

#include <atomic>
#include <cstdlib>

namespace gpu {

std::vector<std::string>& Adapters() {
    static std::vector<std::string> list;
    return list;
}

static std::atomic<bool> g_hdr_available{false};
bool HdrAvailable() { return g_hdr_available.load(std::memory_order_relaxed); }
void SetHdrAvailable(bool on) { g_hdr_available.store(on, std::memory_order_relaxed); }

static std::string g_forced;
void ForceRenderer(const std::string& name) { g_forced = name; }

std::string RendererName() {
    if (!g_forced.empty()) return g_forced;
    const char* override_name = diag::Env("XBE_RENDERER");
#ifdef __APPLE__
    // macOS: Metal unless the settings pick OpenGL 4.1 or Vulkan through MoltenVK ("moltenvk"; the other platforms'
    // default "vulkan", an older settings file's, is Metal here); XBE_RENDERER names any
    if (override_name && *override_name) return override_name;
    if (app::Get().renderer == "moltenvk") return "vulkan";
    return app::Get().renderer == "opengl" ? "opengl" : "metal";
#else
    return override_name && *override_name ? override_name : app::Get().renderer;
#endif
}

// An unknown renderer name selects Vulkan. OpenGL everywhere but Android, Windows can also select D3D11.
std::unique_ptr<Backend> CreateBackend(uint32_t width, uint32_t height, bool& ok) {
    const std::string name = RendererName();
    // which renderer starts and what chose it: XBE_RENDERER over the settings', or a fallback (macOS: no MoltenVK)
    const char* env = diag::Env("XBE_RENDERER");
    LOGR("Renderer: %s (setting \"%s\"%s)", name.c_str(), app::Get().renderer.c_str(),
         env && *env ? ", XBE_RENDERER overrides it" : !g_forced.empty() ? ", fallback" : "");
#ifdef __APPLE__
    if (name == "metal") {
        auto backend = CreateMetalBackend();
        ok = backend->Init(width, height);
        if (!ok) LOGE("metal: cannot start the renderer");
        return backend;
    }
#endif
#ifndef __ANDROID__  // no desktop OpenGL on Android: Vulkan draws there
    if (name == "opengl") {
        auto backend = CreateOpenGLBackend();
        ok = backend->Init(width, height);
        if (!ok) LOGE("opengl: cannot start the renderer");
        return backend;
    }
#endif
#ifdef _WIN32
    if (name == "d3d11") {
        auto backend = CreateD3D11Backend();
        ok = backend->Init(width, height);
        if (!ok) LOGE("d3d11: cannot start the renderer");
        return backend;
    }
#endif
    if (name != "vulkan") LOGW("renderer \"%s\" unknown, drawing with Vulkan", name.c_str());
    auto backend = CreateVulkanBackend();
    ok = backend->Init(width, height);
#ifdef _WIN32
    if (!ok) {
        LOGW("vulkan: unavailable; trying D3D11");
        backend.reset();
        backend = CreateD3D11Backend();
        ok = backend->Init(width, height);
        if (!ok) LOGE("d3d11: cannot start the renderer");
        return backend;
    }
#endif
    if (!ok) LOGE("vulkan: can't start, nothing will be drawn");
    return backend;
}

std::unique_ptr<Backend> CreateBackend(uint32_t width, uint32_t height) {
    bool ok;
    return CreateBackend(width, height, ok);
}

void Backend::MemoryReport() { g_mem_report = true; }

}  // namespace gpu
