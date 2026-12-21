// The screenshot's file (screenshot.h).
#include "app/screenshot.h"

#include <SDL3/SDL.h>

#ifdef __ANDROID__
#include <jni.h>
#endif

#include <atomic>
#include <cstdlib>
#include <ctime>
#include <string>
#include <thread>
#include <utility>

#include "core/diag.h"
#include "core/log.h"

namespace screenshot {
namespace {

std::atomic<bool> g_asked{false};
std::atomic<uint32_t> g_saved{0}, g_failed{0};

std::string Name() {
    const std::time_t now = std::time(nullptr);
    std::tm tm = *std::localtime(&now);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &tm);
    return std::string("LiveAndRecompiled-") + stamp;
}

#ifdef __ANDROID__
// the PNG's bytes to GameActivity.saveScreenshot, which puts them in the gallery (MediaStore)
bool Write(SDL_Surface* picture) {
    SDL_IOStream* io = SDL_IOFromDynamicMem();
    if (!io) return false;
    bool ok = SDL_SavePNG_IO(picture, io, false);
    const Sint64 size = SDL_TellIO(io);
    void* data = SDL_GetPointerProperty(SDL_GetIOProperties(io), SDL_PROP_IOSTREAM_DYNAMIC_MEMORY_POINTER, nullptr);
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
    ok = ok && data && size > 0 && env && activity;
    if (ok) {
        jclass cls = env->GetObjectClass(activity);
        jmethodID save = env->GetMethodID(cls, "saveScreenshot", "(Ljava/lang/String;[B)Z");
        jbyteArray bytes = env->NewByteArray(jsize(size));
        jstring name = env->NewStringUTF((Name() + ".png").c_str());
        ok = save && bytes && name;
        if (ok) {
            env->SetByteArrayRegion(bytes, 0, jsize(size), static_cast<const jbyte*>(data));
            ok = env->CallBooleanMethod(activity, save, name, bytes);
        }
        if (env->ExceptionCheck()) env->ExceptionClear(), ok = false;
        if (name) env->DeleteLocalRef(name);
        if (bytes) env->DeleteLocalRef(bytes);
        env->DeleteLocalRef(cls);
    }
    if (activity && env) env->DeleteLocalRef(activity);
    SDL_CloseIO(io);
    return ok;
}
#else
bool Write(SDL_Surface* picture) {
    const char* pictures = SDL_GetUserFolder(SDL_FOLDER_PICTURES);
    const char* home = pictures ? nullptr : SDL_GetUserFolder(SDL_FOLDER_HOME);
    if (!pictures && !home) return false;
    std::string dir = pictures ? pictures : std::string(home) + "Pictures/";
    SDL_CreateDirectory(dir.c_str());
    const std::string base = dir + Name();
    std::string path = base + ".png";
    // two in one second: the second gets a number
    for (int n = 2; SDL_GetPathInfo(path.c_str(), nullptr); n++) path = base + "-" + std::to_string(n) + ".png";
    if (!SDL_SavePNG(picture, path.c_str())) return false;
    LOGR("screenshot: %s", path.c_str());
    return true;
}
#endif

}  // namespace

void Request() { g_asked.store(true); }
// XBE_SHOT_AT=N: the Nth look of the renderer at a picture asks for one, for frames before a key can be pressed (the boot
// logo); the log says where it went
static bool ShotDue() {
    static const long at = [] {
        const char* e = diag::Env("XBE_SHOT_AT");
        return e ? std::strtol(e, nullptr, 10) : 0l;
    }();
    static std::atomic<long> looks{0};
    return at > 0 && looks.fetch_add(1) + 1 == at;
}
bool Take() {
    if (ShotDue()) g_asked.store(true);
    return g_asked.load(std::memory_order_relaxed) && g_asked.exchange(false);
}
void Fail() {
    LOGR("screenshot: the picture could not be read back");
    g_failed.fetch_add(1);
}
uint32_t Saved() { return g_saved.load(std::memory_order_relaxed); }
uint32_t Failed() { return g_failed.load(std::memory_order_relaxed); }

void Save(std::vector<uint8_t> pixels, uint32_t width, uint32_t height, size_t pitch, bool bgra) {
    std::thread([pixels = std::move(pixels), width, height, pitch, bgra]() mutable {
        SDL_Surface* picture = SDL_CreateSurfaceFrom(int(width), int(height),
                                                     bgra ? SDL_PIXELFORMAT_XRGB8888 : SDL_PIXELFORMAT_XBGR8888,
                                                     pixels.data(), int(pitch));
        const bool ok = picture && Write(picture);
        if (!ok) LOGR("screenshot: not saved: %s", SDL_GetError());
        SDL_DestroySurface(picture);
        (ok ? g_saved : g_failed).fetch_add(1);
    }).detach();
}

}  // namespace screenshot
