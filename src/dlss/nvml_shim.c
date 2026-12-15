// Stands in for libnvidia-ml.so.1 inside the game's process (Linux), loaded by the DLSS module before NGX starts so that
// NGX's own dlopen of that name finds it. NVIDIA's runtimes ask NVML for the GPU's architecture and turn Ampere away
// from frame generation; this answers the architecture XBE_NVML_ARCH names for the callers that ask for that
// (NGX's core and the frame generation runtime, not the upscaler's: its kernels are built for the real GPU) and passes
// every call on to the real library. Only the seven functions NGX asks for are here. The method is dlssg-open's (MIT,
// JR Lanteigne).
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT __attribute__((visibility("default")))

typedef int nvmlReturn_t;
typedef struct nvmlDevice_st* nvmlDevice_t;
#define NVML_ERROR_FUNCTION_NOT_FOUND 13
#define NVML_ERROR_UNINITIALIZED 1

static void* real_library(void) {
    static void* handle;
    static int tried;
    if (tried) return handle;
    tried = 1;
    static const char* const dirs[] = {"/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib", "/lib/x86_64-linux-gnu", "/lib64",
                                       "/usr/lib/nvidia", "/usr/lib64/nvidia", "/run/opengl-driver/lib", "/usr/lib/wsl/lib"};
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs && !handle; i++) {
        char path[256];
        snprintf(path, sizeof path, "%s/libnvidia-ml.so.1", dirs[i]);
        handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    }
    return handle;
}

static void* real_symbol(const char* name) {
    void* h = real_library();
    return h ? dlsym(h, name) : NULL;
}

// the calls NGX makes besides the architecture's, handed on as they come: up to six integer or pointer arguments are
// what the registers carry, whatever the real signature is
#define FORWARD(name)                                                                                        \
    EXPORT long name(long a, long b, long c, long d, long e, long f) {                                       \
        static long (*real)(long, long, long, long, long, long);                                             \
        if (!real) *(void**)&real = real_symbol(#name);                                                      \
        return real ? real(a, b, c, d, e, f) : NVML_ERROR_FUNCTION_NOT_FOUND;                                \
    }

FORWARD(nvmlInit)
FORWARD(nvmlInit_v2)
FORWARD(nvmlInitWithFlags)
FORWARD(nvmlInternalGetExportTable)
FORWARD(nvmlShutdown)
FORWARD(nvmlDeviceGetCount)
FORWARD(nvmlDeviceGetCount_v2)
FORWARD(nvmlDeviceGetHandleByIndex)
FORWARD(nvmlDeviceGetHandleByIndex_v2)
FORWARD(nvmlDeviceGetUUID)
FORWARD(nvmlSystemGetDriverVersion)
FORWARD(nvmlDeviceGetName)
FORWARD(nvmlDeviceGetPciInfo_v3)
FORWARD(nvmlDeviceGetCudaComputeCapability)
FORWARD(nvmlErrorString)

// the file name of the mapped object that holds addr: NGX loads its runtimes through /proc/self/fd paths, so dladdr's
// name is not the file's
static int caller_is_ngx(void* addr) {
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[4352];
    int yes = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        int off = 0;
        if (sscanf(line, "%lx-%lx %*s %*s %*s %*s %n", &lo, &hi, &off) < 2 || !off) continue;
        if ((unsigned long)addr < lo || (unsigned long)addr >= hi) continue;
        char* path = line + off;
        path[strcspn(path, "\n")] = 0;
        const char* base = strrchr(path, '/');
        base = base ? base + 1 : path;
        yes = !strncmp(base, "libnvidia-ngx.so", 16) || !strncmp(base, "libnvidia-ngx-dlssg.so", 22);
        break;
    }
    fclose(f);
    return yes;
}

EXPORT nvmlReturn_t nvmlDeviceGetArchitecture(nvmlDevice_t device, unsigned int* arch) {
    static nvmlReturn_t (*real)(nvmlDevice_t, unsigned int*);
    if (!real) *(void**)&real = real_symbol("nvmlDeviceGetArchitecture");
    if (!real) return NVML_ERROR_FUNCTION_NOT_FOUND;
    nvmlReturn_t r = real(device, arch);
    const char* want = getenv("XBE_NVML_ARCH");
    if (r == 0 && arch && want && *want && *arch < (unsigned)atoi(want) && caller_is_ngx(__builtin_return_address(0)))
        *arch = (unsigned)atoi(want);
    return r;
}
