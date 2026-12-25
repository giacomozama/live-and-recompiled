// Metal backend: the OpenGL backend's structure (opengl.cpp) on Metal, for the Mac's own GPU API. The same GLSL as the
// other renderers, made SPIR-V by glslang and Metal Shading Language by SPIRV-Cross (metal_msl.h). Metal's conventions
// are the title's: rows run from the top, depth is 0 to 1, a pixel shader's position is SV_Position's, so the shared
// shaders and rectangles carry over unchanged and no target is flipped.
//
// What it leaves out, as OpenGL does: the temporal upscalers and frame generation of the Vulkan renderer and HDR. Its
// own upscaler is MetalFX's spatial scaler (DrawMetalFx), which needs no motion vectors, over the render size.
// Multisampling is the settings' (Targets): a frame-sized target also has a multisampled twin that draws go to, resolved
// by a pass when the single one is read. Points are the API's own, sized by the vertex shader (Metal has no geometry shaders, as MoltenVK's
// Vulkan has none). Tessellated draws (the water's ripples) have no tessellator: the vertex stage writes its outputs to a
// buffer, and a second vertex stage draws each triangle as a grid of pieces from them (SetUpTess, shaders.h).
//
// Drawing is encoded as Metal wants it: a render pass per pair of targets, begun when something is drawn to them and
// ended when the next draw wants others (a clear is the pass's own load action), a blit pass for copies. One command
// buffer holds what is drawn until a picture is shown (or something has to be read back). Streamed data (vertices,
// indices, constants) is written a piece at a time into shared buffers behind the GPU, a buffer used again once the
// command buffer that read it has completed. A texture that changes is made again rather than written over, as the
// draws before it in the same command buffer still read the old one when the GPU runs them.
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/CAMetalLayer.h>

#include <SDL3/SDL.h>
#include <objc/runtime.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <ctime>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <imgui.h>
#include <backends/imgui_impl_metal.h>

#include "app/app.h"
#include "app/screenshot.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/draw.h"
#include "gpu/draw_steps.h"
#include "gpu/dxgi_formats.h"
#include "gpu/frame_pictures.h"
#include "gpu/fsr_glsl.h"
#include "gpu/hud_split.h"
#include "gpu/interp.h"
#include "gpu/metal_msl.h"
#include "gpu/post_effects.h"
#include "gpu/lightmap_stage.h"
#include "gpu/post_glsl.h"
#include "gpu/fullscreen_glsl.h"
#include "gpu/shader_gen.h"
#include "gpu/shader_record.h"
#include "gpu/smaa_tex.h"
#include "gpu/targets.h"
#include "gpu/texture_pack.h"
#include "kernel/memory.h"

// the thread's autorelease pool: the render thread has no run loop to drain what Metal's calls hand back
extern "C" void* objc_autoreleasePoolPush(void);
extern "C" void objc_autoreleasePoolPop(void*);

// XBE_PERF: what MetalFX's scaler and frame interpolator encode, seen through a stand-in for the command buffer handed
// to them (MfxProbe): each encoder they make, its GPU time (timestamps at its start and end, in a sample buffer of its
// own), the gap before it, its dispatches (pipeline, grid, threads) and draws, the sizes of the textures it binds, and
// the command buffer's other calls (event waits and the like). The interpolator's compute encoder is cut into one
// encoder a dispatch (what was bound set again on each, fences keeping them in order), so each dispatch has its time,
// named by MetalFX's debug groups. A few frames, once; XBE_MFX_PROBE=0: none
namespace mfxprobe {
struct Pass {
    std::string kind, group;
    NSUInteger sample = NSUIntegerMax;
    uint32_t dispatches = 0, draws = 0;
    double threads = 0;
    std::vector<std::pair<std::string, uint32_t>> grids;  // "P<n> grid tg" and how many times
    std::vector<std::string> textures;
    std::vector<std::pair<std::string, uint32_t>> other;
};
struct Log {
    std::string name;
    unsigned long long frame = 0;
    std::vector<Pass> passes;
    std::vector<std::pair<std::string, uint32_t>> calls;
    std::vector<const void*> pipes;
    id<MTLCounterSampleBuffer> samples = nil;
    NSUInteger next = 0, capacity = 0;
    NSMutableArray* keep = [NSMutableArray array];
    static void Count(std::vector<std::pair<std::string, uint32_t>>& v, const std::string& key) {
        for (auto& [k, n] : v)
            if (k == key) {
                n++;
                return;
            }
        if (v.size() < 24) v.emplace_back(key, 1);
    }
    NSUInteger Take() {
        if (!samples || next + 2 > capacity) return NSUIntegerMax;
        const NSUInteger i = next;
        next += 2;
        return i;
    }
    std::string Pipe(id p) {
        const void* key = (__bridge const void*)p;
        size_t i = 0;
        while (i < pipes.size() && pipes[i] != key) i++;
        if (i == pipes.size()) pipes.push_back(key);
        NSString* label = [p respondsToSelector:@selector(label)] ? [p label] : nil;
        return "P" + std::to_string(i) + (label.length ? std::string("(") + label.UTF8String + ")" : std::string());
    }
};
}  // namespace mfxprobe

@interface XbeMfxEncProbe : NSProxy {
@public
    id target_;
    std::shared_ptr<mfxprobe::Log> log_;
    size_t pass_;
    std::string pipe_;
    // cutting a compute encoder at each dispatch: the command buffer, the dispatch type, what was bound (calls kept to
    // set again; setBytes' bytes copied), the fence between the pieces, the debug groups open
    bool split_;
    id<MTLCommandBuffer> cmd_;
    MTLDispatchType type_;
    NSMutableArray* state_;
    std::vector<std::pair<NSData*, NSUInteger>> bytes_;  // setBytes: index -> bytes (latest wins)
    id<MTLFence> fence_;
    std::vector<std::string> groups_;
    uint32_t dispatch_;
}
@end
@implementation XbeMfxEncProbe
- (NSMethodSignature*)methodSignatureForSelector:(SEL)s {
    return [target_ methodSignatureForSelector:s];
}
- (BOOL)respondsToSelector:(SEL)s {
    return [target_ respondsToSelector:s];
}
- (BOOL)conformsToProtocol:(Protocol*)p {
    return [target_ conformsToProtocol:p];
}
- (std::string)groupName {
    std::string g;
    for (const auto& n : groups_) g += (g.empty() ? "" : "/") + n;
    return g;
}
// the next piece: the one before ended after it updates the fence, a new encoder (its own timestamps) waits for it,
// with all bound before set again and the debug groups opened again
- (void)cut {
    for (size_t i = 0; i < groups_.size(); i++) [target_ popDebugGroup];
    [target_ updateFence:fence_];
    [target_ endEncoding];
    MTLComputePassDescriptor* d = [MTLComputePassDescriptor computePassDescriptor];
    d.dispatchType = type_;
    const NSUInteger i = log_->Take();
    if (i != NSUIntegerMax) {
        d.sampleBufferAttachments[0].sampleBuffer = log_->samples;
        d.sampleBufferAttachments[0].startOfEncoderSampleIndex = i;
        d.sampleBufferAttachments[0].endOfEncoderSampleIndex = i + 1;
    }
    target_ = [cmd_ computeCommandEncoderWithDescriptor:d];
    [target_ waitForFence:fence_];
    for (NSInvocation* inv in state_) [inv invokeWithTarget:target_];
    for (const auto& [data, index] : bytes_) [target_ setBytes:data.bytes length:data.length atIndex:index];
    for (const auto& n : groups_) [target_ pushDebugGroup:@(n.c_str())];
    mfxprobe::Pass pass;
    pass.kind = "dispatch";
    pass.sample = i;
    log_->passes.push_back(pass);
    pass_ = log_->passes.size() - 1;
}
- (void)forwardInvocation:(NSInvocation*)inv {
    const SEL s = inv.selector;
    const char* name = sel_getName(s);
    const bool dispatch = s == @selector(dispatchThreadgroups:threadsPerThreadgroup:) ||
                          s == @selector(dispatchThreads:threadsPerThreadgroup:);
    if (split_ && dispatch && dispatch_++ > 0) [self cut];
    mfxprobe::Pass& p = log_->passes[pass_];
    if (dispatch) p.group = [self groupName];
    if (s == @selector(pushDebugGroup:)) {
        __unsafe_unretained NSString* g = nil;
        [inv getArgument:&g atIndex:2];
        groups_.emplace_back(g.UTF8String ? g.UTF8String : "?");
        mfxprobe::Log::Count(p.other, "group " + groups_.back());
    } else if (s == @selector(popDebugGroup)) {
        if (!groups_.empty()) groups_.pop_back();
    } else if (s == @selector(setComputePipelineState:)) {
        __unsafe_unretained id pso = nil;
        [inv getArgument:&pso atIndex:2];
        pipe_ = log_->Pipe(pso);
    } else if (dispatch) {
        MTLSize a{}, b{};
        [inv getArgument:&a atIndex:2];
        [inv getArgument:&b atIndex:3];
        const bool groups = s == @selector(dispatchThreadgroups:threadsPerThreadgroup:);
        p.dispatches++;
        p.threads += groups ? double(a.width * a.height * a.depth) * double(b.width * b.height * b.depth)
                            : double(a.width * a.height * a.depth);
        char key[160];
        std::snprintf(key, sizeof(key), "%s %s %lux%lux%lu tg %lux%lux%lu", pipe_.c_str(), groups ? "groups" : "threads",
                      (unsigned long)a.width, (unsigned long)a.height, (unsigned long)a.depth, (unsigned long)b.width,
                      (unsigned long)b.height, (unsigned long)b.depth);
        mfxprobe::Log::Count(p.grids, key);
    } else if (!std::strncmp(name, "draw", 4)) {
        p.draws++;
        mfxprobe::Log::Count(p.other, name);
    } else if (s == @selector(setTexture:atIndex:)) {
        __unsafe_unretained id<MTLTexture> t = nil;
        [inv getArgument:&t atIndex:2];
        if (t) {
            char key[64];
            std::snprintf(key, sizeof(key), "%lux%lu f%lu", (unsigned long)t.width, (unsigned long)t.height,
                          (unsigned long)t.pixelFormat);
            if (std::find(p.textures.begin(), p.textures.end(), key) == p.textures.end() && p.textures.size() < 16)
                p.textures.emplace_back(key);
        }
    } else if (s != @selector(endEncoding) && std::strncmp(name, "set", 3)) {
        mfxprobe::Log::Count(p.other, name);
    }
    // what stays bound, kept to be set again on the next piece
    if (split_) {
        if (s == @selector(setBytes:length:atIndex:)) {
            const void* data = nullptr;
            NSUInteger length = 0, index = 0;
            [inv getArgument:&data atIndex:2];
            [inv getArgument:&length atIndex:3];
            [inv getArgument:&index atIndex:4];
            NSData* copy = [NSData dataWithBytes:data length:length];
            bool found = false;
            for (auto& [d, i] : bytes_)
                if (i == index) {
                    d = copy;
                    found = true;
                }
            if (!found) bytes_.emplace_back(copy, index);
        } else if (!std::strncmp(name, "set", 3) || !std::strncmp(name, "useResource", 11) ||
                   !std::strncmp(name, "useHeap", 7)) {
            [inv retainArguments];
            [state_ addObject:inv];
        }
    }
    [inv invokeWithTarget:target_];
}
@end

@interface XbeMfxCmdProbe : NSProxy {
@public
    id<MTLCommandBuffer> target_;
    std::shared_ptr<mfxprobe::Log> log_;
}
@end
@implementation XbeMfxCmdProbe
- (NSMethodSignature*)methodSignatureForSelector:(SEL)s {
    return [(id)target_ methodSignatureForSelector:s];
}
- (BOOL)respondsToSelector:(SEL)s {
    return [(id)target_ respondsToSelector:s];
}
- (BOOL)conformsToProtocol:(Protocol*)p {
    return [(id)target_ conformsToProtocol:p];
}
- (id)wrap:(id)enc kind:(const char*)kind sample:(NSUInteger)sample split:(bool)split type:(MTLDispatchType)type {
    if (!enc) return nil;
    mfxprobe::Pass pass;
    pass.kind = kind;
    pass.sample = sample;
    log_->passes.push_back(pass);
    XbeMfxEncProbe* e = [XbeMfxEncProbe alloc];
    e->target_ = enc;
    e->log_ = log_;
    e->pass_ = log_->passes.size() - 1;
    e->split_ = split;
    e->cmd_ = target_;
    e->type_ = type;
    e->state_ = [NSMutableArray array];
    e->fence_ = split ? [target_.device newFence] : nil;
    e->split_ = split && e->fence_;
    e->dispatch_ = 0;
    [log_->keep addObject:e];
    return e;
}
- (void)forwardInvocation:(NSInvocation*)inv {
    const SEL s = inv.selector;
    id made = nil;
    if (s == @selector(computeCommandEncoder) || s == @selector(computeCommandEncoderWithDispatchType:) ||
        s == @selector(computeCommandEncoderWithDescriptor:)) {
        MTLComputePassDescriptor* d = nil;
        if (s == @selector(computeCommandEncoderWithDescriptor:)) {
            __unsafe_unretained MTLComputePassDescriptor* given = nil;
            [inv getArgument:&given atIndex:2];
            d = [given copy];
        } else {
            d = [MTLComputePassDescriptor computePassDescriptor];
            MTLDispatchType type = MTLDispatchTypeSerial;
            if (s == @selector(computeCommandEncoderWithDispatchType:)) [inv getArgument:&type atIndex:2];
            d.dispatchType = type;
        }
        const NSUInteger i = log_->Take();
        if (i != NSUIntegerMax) {
            d.sampleBufferAttachments[0].sampleBuffer = log_->samples;
            d.sampleBufferAttachments[0].startOfEncoderSampleIndex = i;
            d.sampleBufferAttachments[0].endOfEncoderSampleIndex = i + 1;
        }
        made = [self wrap:[target_ computeCommandEncoderWithDescriptor:d]
                     kind:d.dispatchType == MTLDispatchTypeConcurrent ? "compute (concurrent)" : "compute"
                   sample:i
                    split:log_->name == "interpolator" && i != NSUIntegerMax
                     type:d.dispatchType];
    } else if (s == @selector(renderCommandEncoderWithDescriptor:)) {
        __unsafe_unretained MTLRenderPassDescriptor* given = nil;
        [inv getArgument:&given atIndex:2];
        MTLRenderPassDescriptor* d = [given copy];
        const NSUInteger i = log_->Take();
        if (i != NSUIntegerMax) {
            d.sampleBufferAttachments[0].sampleBuffer = log_->samples;
            d.sampleBufferAttachments[0].startOfVertexSampleIndex = i;
            d.sampleBufferAttachments[0].endOfFragmentSampleIndex = i + 1;
        }
        made = [self wrap:[target_ renderCommandEncoderWithDescriptor:d] kind:"render" sample:i split:false
                     type:MTLDispatchTypeSerial];
    } else if (s == @selector(blitCommandEncoder) || s == @selector(blitCommandEncoderWithDescriptor:)) {
        MTLBlitPassDescriptor* d = nil;
        if (s == @selector(blitCommandEncoderWithDescriptor:)) {
            __unsafe_unretained MTLBlitPassDescriptor* given = nil;
            [inv getArgument:&given atIndex:2];
            d = [given copy];
        } else {
            d = [MTLBlitPassDescriptor blitPassDescriptor];
        }
        const NSUInteger i = log_->Take();
        if (i != NSUIntegerMax) {
            d.sampleBufferAttachments[0].sampleBuffer = log_->samples;
            d.sampleBufferAttachments[0].startOfEncoderSampleIndex = i;
            d.sampleBufferAttachments[0].endOfEncoderSampleIndex = i + 1;
        }
        made = [self wrap:[target_ blitCommandEncoderWithDescriptor:d] kind:"blit" sample:i split:false
                     type:MTLDispatchTypeSerial];
    } else {
        mfxprobe::Log::Count(log_->calls, sel_getName(s));
        [inv invokeWithTarget:(id)target_];
        return;
    }
    __unsafe_unretained id ret = made;
    [inv setReturnValue:&ret];
}
@end

namespace gpu {
namespace {

// the first n times a call site is reached, in the release log (LOG_FIRST's level is dropped there)
#define MLOG(n, ...)                                                                \
    do {                                                                            \
        static std::atomic<int> _c{0};                                              \
        if (_c.fetch_add(1, std::memory_order_relaxed) < (n)) LOGR(__VA_ARGS__);    \
    } while (0)

struct Pool {
    void* pool = objc_autoreleasePoolPush();
    Pool() = default;
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;
    ~Pool() { objc_autoreleasePoolPop(pool); }
};

struct Rect {
    int32_t left = 0, top = 0, right = 0, bottom = 0;
};
struct Viewport {
    float x = 0, y = 0, w = 0, h = 0;
};
bool Empty(const Rect& r) { return r.right <= r.left || r.bottom <= r.top; }

// what a texture is to the shader that reads it: a colour texture, a depth one (read as a float, or sampled with a
// comparison), a volume, a cube, a stencil view
enum ViewKind : uint8_t { kViewNone, kView2D, kView3D, kViewCube, kViewDepth, kViewStencil };

// a texture as a shader stage reads it
struct View {
    id<MTLTexture> tex = nil;
    uint8_t kind = kViewNone;
};

struct Image {
    enum class Newest { Both, Single, Multisampled };
    id<MTLTexture> tex = nil;
    // a depth image's stencil as a texture reads it (StencilView): a view of tex
    id<MTLTexture> stencil = nil;
    uint8_t kind = kView2D;
    uint32_t w = 0, h = 0, data = 0;
    uint32_t samples = 1;
    std::unique_ptr<Image> ms;
    // a target's multisampled copy (ms): the target's own texture, which each of its colour passes resolves into as
    // it ends (MetalBackend::EndEncoderNow)
    id<MTLTexture> resolve = nil;
    Newest newest = Newest::Both;
    GuestExtent guest{};  // Xbox dimensions, independent of the allocated texture
    uint64_t epoch = 0, signature = 0, frame = 0, palette_hash = 0;
    uint64_t fur_frame = UINT64_MAX;
    float boost = 1.0f;  // times the render scale it is made at (a shadow silhouette's, SizeBoost)
    bool depth = false, drawn = false;
    Surface surface{};
    TextureDesc layout;  // a color surface as it was when the target was made (Targets::SyncDrawn)
    View view() const { return {tex, depth ? uint8_t(kViewDepth) : kind}; }
};

Rect RenderRect(const Image& im, GuestRect rect) {
    auto edge = [](int32_t x, uint32_t guest, uint32_t render) {
        const uint32_t bounded = uint32_t(std::clamp(x, 0, int32_t(guest)));
        return int32_t((uint64_t(bounded) * render + guest / 2) / guest);
    };
    return {edge(rect.left, im.guest.w, im.w), edge(rect.top, im.guest.h, im.h), edge(rect.right, im.guest.w, im.w),
            edge(rect.bottom, im.guest.h, im.h)};
}
Rect WholeImage(const Image& im) { return {0, 0, int32_t(im.w), int32_t(im.h)}; }

// the texture and sampler slots a stage reads (tN, sN), and the constant buffers (bN)
constexpr int kSlots = 16;
constexpr int kBuffers = 4;
constexpr uint32_t kUniformAlign = 256;  // a constant buffer's offset
constexpr size_t kPassConstantFloats = 32;  // a full-screen pass's constant buffer: 8 float4, kMotionBlurGlsl's

// a stage of a program: its MSL compiled, and what it reads
struct Stage {
    uint64_t hash = 0;
    id<MTLFunction> function = nil;
    MslStage msl;  // without the source once compiled
    std::string source;  // the GLSL, a vertex stage's alone (for a failed compile's log)
};
struct Program {
    const Stage* vs = nullptr;
    const Stage* ps = nullptr;
};

const char* kBlit = R"(#version 450
layout(TEXB(0)) uniform texture2D picture;
layout(SMPB(0)) uniform sampler samp;
layout(CBUF(0)) uniform Fade { float fade; float gamma; float brightness; float spare; };
)" GPU_FS_BEGIN R"(
void main() {
    vec3 c = SAMPLE(picture, samp, uv).rgb;
    frag = vec4(saturate(pow(saturate(c), vec3(gamma)) * fade + brightness), 1.0);
}
)" GPU_FS_END R"(
)";
// the picture (t0, the window's size, 8 bit, as SDR shows it) under the overlay (t2, premultiplied over transparent,
// when q.y) as the extended range layer takes it: linear Rec.709 in which 1 is the system's SDR white and the display's
// headroom above it, p.z its share of white. Highlights (q.x): the brightest channel above the knee p.w bent up to p.z at white, where the
// mask (t1, the 3D picture's size, vp the picture's place in the window) says the picture is still the 3D as it was;
// as kHdrGlsl does it. p.x the gamma the picture is decoded with, q.z a seed for the dither
const char* kEdrGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 p; vec4 vp; vec4 q; };
layout(TEXB(0)) uniform texture2D img;
layout(TEXB(1)) uniform texture2D aux;
layout(TEXB(2)) uniform texture2D ui;
layout(SMPB(0)) uniform sampler ls;
)" GPU_FS_BEGIN R"(
float Hash(vec2 v) { return fract(sin(dot(v, vec2(12.9898, 78.233))) * 43758.5453); }
vec3 Expand(vec3 c) {
    float x = max(c.r, max(c.g, c.b));
    if (x <= p.w) return c;
    float t = (x - p.w) / (1.0 - p.w);
    return c * ((x + (p.z - 1.0) * t * t) / x);
}
void main() {
    ivec2 px = ivec2(gl_FragCoord.xy);
    vec3 g = texelFetch(img, px, 0).rgb;
    vec4 u = q.y > 0.0 ? texelFetch(ui, px, 0) : vec4(0.0);
    vec3 lin = pow(saturate(u.rgb + g * (1.0 - u.a)), vec3(p.x));
    if (q.x > 0.0 && u.a < 1.0) {
        // k the share of the 3D left; highlights taken from the 3D as it was and darkened after, so that a faint shadow
        // over a light doesn't cut them off
        float k = SAMPLE_LOD(aux, ls, (gl_FragCoord.xy - vp.xy) * vp.zw, 0.0).g;
        float m = saturate(k * 2.0);
        if (m > 0.0) {
            float s = pow(clamp(k, 0.5, 1.0), p.x);
            float d = (Hash(gl_FragCoord.xy + q.z) + Hash(gl_FragCoord.xy + q.z + 17.0) - 1.0) / 255.0;
            vec3 gl = pow(saturate(g + d), vec3(p.x));
            lin += (Expand(min(gl / s, vec3(1.0))) * s - pow(saturate(g), vec3(p.x))) * ((1.0 - u.a) * m);
        }
    }
    frag = vec4(lin, 1.0);
}
)" GPU_FS_END R"(
)";
// the display calibration's test patterns (g_calibrate) in the picture's place, as a signal put through the brightness
// and gamma settings as the picture is. p: the window's size, the pattern, the power; q.x the black level.
// 1 black level: squares a little above black; 2 gamma: a square at the grey that has half of white's light against
// lines of black and white, alike at gamma 2.2
const char* kCalibGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 p; vec4 q; };
)" GPU_FS_BEGIN R"(
float Level(float c, float b) { return b >= 0.0 ? b + c * (1.0 - b) : saturate((c + b) / (1.0 + b)); }
bool Box(vec2 v, vec2 at, vec2 half_size) { return all(lessThanEqual(abs(v - at), half_size)); }
float Pattern(vec2 px) {
    vec2 v = vec2((px.x - p.x * 0.5) / p.y, px.y / p.y);
    const float y = 0.36;
    int mode = int(p.z);
    if (mode == 1) {
        const float steps[4] = float[4](0.02, 0.04, 0.07, 0.12);
        for (int k = 0; k < 4; k++)
            if (Box(v, vec2((float(k) - 1.5) * 0.2, y), vec2(0.06))) return steps[k];
        return 0.0;
    }
    if (mode == 2) {
        if (Box(v, vec2(0.0, y), vec2(0.08))) return pow(0.5, 1.0 / 2.2);
        if (Box(v, vec2(0.0, y), vec2(0.42, 0.18))) return (int(px.y) & 1) != 0 ? 1.0 : 0.0;
        return 0.0;
    }
    return 0.0;
}
void main() {
    float c = Pattern(gl_FragCoord.xy);
    if (q.x != 0.0) c = Level(c, q.x);
    c = pow(saturate(c), p.w);
    frag = vec4(c, c, c, 1.0);
}
)" GPU_FS_END R"(
)";
// the lightmap smoother (vulkan.cpp's kLightmapSmoothGlsl as a pixel pass): the larger picture from PrepareLightmap's
// field (lightmap.cpp), a pixel per texel of it. t0 the lightmap's texels (B, G, R, A) and t1 their structure tensor
// (xx, xy, yy), both read with clamped texels and sampled bilinearly here; the direction followed along the edge both
// ways. p: w, h, scale, steps; q.x along, q.y step. The lightmap's B, G, R, A go out as the target's R, G, B, A
const char* kLightmapSmoothGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 p; vec4 q; };
layout(TEXB(0)) uniform texture2D img;
layout(TEXB(1)) uniform texture2D ten;
)" GPU_FS_BEGIN R"(
vec4 AtImg(int x, int y) { return texelFetch(img, ivec2(clamp(x, 0, int(p.x) - 1), clamp(y, 0, int(p.y) - 1)), 0); }
vec4 AtTen(int x, int y) { return texelFetch(ten, ivec2(clamp(x, 0, int(p.x) - 1), clamp(y, 0, int(p.y) - 1)), 0); }
vec4 SampleImg(float x, float y) {
    float fx = floor(x), fy = floor(y), ax = x - fx, ay = y - fy;
    int ix = int(fx), iy = int(fy);
    return (AtImg(ix, iy) * (1.0 - ax) + AtImg(ix + 1, iy) * ax) * (1.0 - ay) +
           (AtImg(ix, iy + 1) * (1.0 - ax) + AtImg(ix + 1, iy + 1) * ax) * ay;
}
vec4 SampleTen(float x, float y) {
    float fx = floor(x), fy = floor(y), ax = x - fx, ay = y - fy;
    int ix = int(fx), iy = int(fy);
    return (AtTen(ix, iy) * (1.0 - ax) + AtTen(ix + 1, iy) * ax) * (1.0 - ay) +
           (AtTen(ix, iy + 1) * (1.0 - ax) + AtTen(ix + 1, iy + 1) * ax) * ay;
}
void Tangent(float x, float y, out float tx, out float ty, out float coh) {
    vec4 j = SampleTen(x, y);
    float a = j.x, b = j.y, c = j.z;
    float d = sqrt((a - c) * (a - c) + 4.0 * b * b);
    float l1 = (a + c + d) * 0.5, l2 = (a + c - d) * 0.5;
    float gx = b, gy = l1 - a;
    if (abs(gx) + abs(gy) < 1e-12) { gx = a >= c ? 1.0 : 0.0; gy = a >= c ? 0.0 : 1.0; }
    float len = sqrt(gx * gx + gy * gy);
    tx = -gy / len;
    ty = gx / len;
    float s = l1 + l2;
    coh = s > 0.0 ? ((l1 - l2) / s) * (s / (s + 4e-5)) : 0.0;
}
void main() {
    vec2 id = floor(gl_FragCoord.xy);
    float x = (id.x + 0.5) / p.z - 0.5, y = (id.y + 0.5) / p.z - 0.5;
    vec4 base = SampleImg(x, y);
    float tx, ty, coh;
    Tangent(x, y, tx, ty, coh);
    vec4 acc = base;
    float wsum = 1.0;
    for (int side = -1; side <= 1; side += 2) {
        float px = x, py = y, dx = tx * float(side), dy = ty * float(side);
        for (int k = 1; k <= int(p.w); k++) {
            px += dx * q.y;
            py += dy * q.y;
            if (px < -0.5 || py < -0.5 || px > p.x - 0.5 || py > p.y - 0.5) break;
            float dd = float(k) * q.y;
            float wk = exp(-0.5 * dd * dd / (q.x * q.x));
            acc += SampleImg(px, py) * wk;
            wsum += wk;
            float nx, ny, nc;
            Tangent(px, py, nx, ny, nc);
            if (nx * dx + ny * dy < 0.0) { nx = -nx; ny = -ny; }
            dx = nx;
            dy = ny;
        }
    }
    vec4 v = saturate(base + (acc / wsum - base) * coh);
    frag = v.zyxw;
}
)" GPU_FS_END R"(
)";
const char* kCopyColor = R"(#version 450
layout(TEXB(0)) uniform texture2D source;
layout(SMPB(0)) uniform sampler filter_;
layout(CBUF(0)) uniform Copy { vec4 window; };
)" GPU_FS_BEGIN R"(
void main() { frag = SAMPLE_LOD(source, filter_, window.xy + window.zw * uv, 0.0); }
)" GPU_FS_END R"(
)";
// a single sampled depth and stencil into a target of another size: the depth written, the stencil a bit a pass (no
// stencil export), its stencil view's value in red
const char* kCopyDepthStencil = R"(#version 450
layout(TEXB(0)) uniform texture2D depth;
layout(TEXB(1)) uniform utexture2D stencil;
layout(CBUF(0)) uniform Copy { uint bit; };
)" GPU_FS_BEGIN R"(
ivec2 SourcePixel(vec2 uv) {
    ivec2 size = textureSize(depth, 0);
    return min(ivec2(saturate(uv) * vec2(size)), size - 1);
}
#if defined(XBE_ENTRY_copy_depth)
void main() { gl_FragDepth = texelFetch(depth, SourcePixel(uv), 0).x; }
#elif defined(XBE_ENTRY_copy_stencil)
void main() { if ((texelFetch(stencil, SourcePixel(uv), 0).x & bit) == 0u) discard; }
#endif
)" GPU_FS_END R"(
)";
// a full-screen triangle at the depth in b0's second vector, in the colour of its first: a clear of the draws' own
// state (a scissored clear, as a pass's load action clears the whole target)
const char* kClear = R"(#version 450
layout(CBUF(0)) uniform Clear { vec4 color; vec4 depth; };
#ifdef XBE_STAGE_VS
void main() {
    vec2 uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(uv * vec2(2.0, -2.0) + vec2(-1.0, 1.0), depth.x, 1.0);
}
#else
layout(location = 0) out vec4 frag;
void main() { frag = color; }
#endif
)";

MTLPixelFormat MetalFormat(Host h) {
    switch (h) {
        case Host::BGRA8: return MTLPixelFormatBGRA8Unorm;
        case Host::BC1: return MTLPixelFormatBC1_RGBA;
        case Host::BC2: return MTLPixelFormatBC2_RGBA;
        case Host::BC3: return MTLPixelFormatBC3_RGBA;
        case Host::R32F: return MTLPixelFormatR32Float;
        case Host::R16Unorm: return MTLPixelFormatR16Unorm;
        default: return MTLPixelFormatInvalid;
    }
}
constexpr MTLPixelFormat kColorFormat = MTLPixelFormatBGRA8Unorm;
constexpr MTLPixelFormat kDepthFormat = MTLPixelFormatDepth32Float_Stencil8;
// a vertex element's DXGI format as a vertex descriptor takes it
struct AttribFormat {
    MTLVertexFormat format = MTLVertexFormatInvalid;
    uint32_t bytes = 0;
};
AttribFormat Attrib(uint32_t format) {
    switch (DXGI_FORMAT(format)) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return {MTLVertexFormatFloat4, 16};
        case DXGI_FORMAT_R32G32B32_FLOAT: return {MTLVertexFormatFloat3, 12};
        case DXGI_FORMAT_R32G32_FLOAT: return {MTLVertexFormatFloat2, 8};
        case DXGI_FORMAT_R32_FLOAT: return {MTLVertexFormatFloat, 4};
        case DXGI_FORMAT_R32_UINT: return {MTLVertexFormatUInt, 4};
        case DXGI_FORMAT_R16G16_FLOAT: return {MTLVertexFormatHalf2, 4};
        case DXGI_FORMAT_R16G16B16A16_SNORM: return {MTLVertexFormatShort4Normalized, 8};
        case DXGI_FORMAT_R16G16B16A16_SINT: return {MTLVertexFormatShort4, 8};
        case DXGI_FORMAT_R16G16_SNORM: return {MTLVertexFormatShort2Normalized, 4};
        case DXGI_FORMAT_R16G16_SINT: return {MTLVertexFormatShort2, 4};
        case DXGI_FORMAT_R16_SNORM: return {MTLVertexFormatShortNormalized, 2};
        case DXGI_FORMAT_R16_SINT: return {MTLVertexFormatShort, 2};
        case DXGI_FORMAT_R8G8B8A8_UNORM: return {MTLVertexFormatUChar4Normalized, 4};
        case DXGI_FORMAT_B8G8R8A8_UNORM: return {MTLVertexFormatUChar4Normalized_BGRA, 4};
        case DXGI_FORMAT_R8G8_UNORM: return {MTLVertexFormatUChar2Normalized, 2};
        case DXGI_FORMAT_R8_UNORM: return {MTLVertexFormatUCharNormalized, 1};
        default: return {};
    }
}
// the title's blend, stencil and compare values are GL's own (the NV2A's methods)
MTLBlendFactor BlendFactor(uint32_t v) {
    switch (v) {
        case 0: return MTLBlendFactorZero;
        case 1: return MTLBlendFactorOne;
        case 0x300: return MTLBlendFactorSourceColor;
        case 0x301: return MTLBlendFactorOneMinusSourceColor;
        case 0x302: return MTLBlendFactorSourceAlpha;
        case 0x303: return MTLBlendFactorOneMinusSourceAlpha;
        case 0x304: return MTLBlendFactorDestinationAlpha;
        case 0x305: return MTLBlendFactorOneMinusDestinationAlpha;
        case 0x306: return MTLBlendFactorDestinationColor;
        case 0x307: return MTLBlendFactorOneMinusDestinationColor;
        case 0x308: return MTLBlendFactorSourceAlphaSaturated;
        case 0x8001: return MTLBlendFactorBlendColor;
        case 0x8002: return MTLBlendFactorOneMinusBlendColor;
        case 0x8003: return MTLBlendFactorBlendAlpha;
        case 0x8004: return MTLBlendFactorOneMinusBlendAlpha;
        default: return MTLBlendFactorOne;
    }
}
MTLBlendOperation BlendEquation(uint32_t v) {
    switch (v) {
        case 0x800A: return MTLBlendOperationSubtract;
        case 0x800B: return MTLBlendOperationReverseSubtract;
        case 0x8007: return MTLBlendOperationMin;
        case 0x8008: return MTLBlendOperationMax;
        default: return MTLBlendOperationAdd;
    }
}
MTLStencilOperation StencilOperation(uint32_t v) {
    switch (v) {
        case 0: return MTLStencilOperationZero;
        case 0x1E01: return MTLStencilOperationReplace;
        case 0x1E02: return MTLStencilOperationIncrementClamp;
        case 0x1E03: return MTLStencilOperationDecrementClamp;
        case 0x150A: return MTLStencilOperationInvert;
        case 0x8507: return MTLStencilOperationIncrementWrap;
        case 0x8508: return MTLStencilOperationDecrementWrap;
        default: return MTLStencilOperationKeep;
    }
}
// D3DCMP_NEVER to ALWAYS as 0 to 7, the order Metal's comparisons take
MTLCompareFunction Compare(uint32_t v) { return MTLCompareFunction(CmpIndex(v)); }
MTLColorWriteMask WriteMask(uint8_t m) {
    return MTLColorWriteMask(((m & 1) ? MTLColorWriteMaskRed : 0) | ((m & 2) ? MTLColorWriteMaskGreen : 0) |
                             ((m & 4) ? MTLColorWriteMaskBlue : 0) | ((m & 8) ? MTLColorWriteMaskAlpha : 0));
}

// the fixed state of a draw (D3D11's blend, depth and rasterizer state objects)
struct Raster {
    bool blend = false;
    MTLBlendFactor src = MTLBlendFactorOne, dst = MTLBlendFactorZero, src_alpha = MTLBlendFactorOne,
                   dst_alpha = MTLBlendFactorZero;
    MTLBlendOperation op = MTLBlendOperationAdd, op_alpha = MTLBlendOperationAdd;
    uint8_t mask = 15;
    bool zen = false, zwrite = false;
    MTLCompareFunction zfunc = MTLCompareFunctionAlways;
    bool sten = false;
    MTLCompareFunction sfunc = MTLCompareFunctionAlways;
    uint32_t smask = 255, swmask = 255;
    MTLStencilOperation sfail = MTLStencilOperationKeep, szfail = MTLStencilOperationKeep,
                        spass = MTLStencilOperationKeep;
    bool cull = false;
    MTLWinding front = MTLWindingClockwise;
    bool wire = false;
    float zslope = 0, zbias = 0;
};
enum class DepthPass { Original, Color, Depth };

// where the draw's vertices come from: each register's format, stream and offset, and each stream's stride
struct Layout {
    struct Element {
        MTLVertexFormat format = MTLVertexFormatInvalid;
        uint32_t stride = 0, offset = 0, slot = 0;
    };
    uint16_t regs = 0;
    Element e[16];
    uint64_t hash = 0;
};

struct SampleQuery {
    uint32_t slot = 0;
    uint64_t serial = 0;  // the command buffer the draw is in
    double guest_per_sample = 1;
};
using Query = std::shared_ptr<SampleQuery>;
struct Report {
    uint32_t address;
    std::vector<Query> queries;
};
struct CacheRecord {
    uint64_t key, checksum;
    uint32_t bytes, reserved;
};
static_assert(sizeof(CacheRecord) == 24);
constexpr uint64_t kShaderCacheMagic = 0x3145484341534D4Dull;  // MMSCACHE1: a stage's textures, samplers, then its MSL
// bump when SourceToMsl makes other MSL of the same source
constexpr uint64_t kMslRevision = 3;
constexpr uint32_t kVisibilitySlots = 32768;  // 8 bytes each, the counted draws' passing samples

// a buffer written a piece at a time behind the GPU, started over in another store when full
struct Ring {
    id<MTLBuffer> buffer = nil;
    uint8_t* mapped = nullptr;
    uint32_t capacity = 0, next = 0, least = 0;
    // stores the buffer has had: a new one (grown, or the next when full) leaves what was written before behind, so a
    // range kept from the old one is the old one's
    uint64_t generation = 0;
    uint32_t frame_bytes = 0;  // put since the last Present
    // stores the GPU may still read: used again once the command buffer that last used them has completed
    struct Spare {
        id<MTLBuffer> buffer;
        uint64_t serial;
    };
    std::deque<Spare> spare;
};
constexpr size_t kRingStores = 6;  // stores a ring keeps behind the GPU before it waits for the oldest

class MetalBackend final : public Backend, Targets<MetalBackend, Image>, FramePictures<MetalBackend, Image>, DrawSteps<MetalBackend, Image>, PostEffects<MetalBackend, Image, View> {
    friend class Targets<MetalBackend, Image>;
    friend class FramePictures<MetalBackend, Image>;
    friend class DrawSteps<MetalBackend, Image>;
    friend class PostEffects<MetalBackend, Image, View>;
    static constexpr const char* kName = "metal";
    SDL_Window* window_ = nullptr;
    id<MTLDevice> device_ = nil;
    // MetalFX's spatial scaler (DrawMetalFx; an id<MTLFXSpatialScaler>, held untyped as it exists from macOS 13), the
    // sizes it was made for, and the picture it writes
    id mfx_scaler_ = nil;
    // the textures' mip bias under a MetalFX scaler, as NVIDIA and AMD advise for theirs: log2(render / output) (the
    // shaders take it, a Metal sampler cannot); set by the scaler at Present, in force the frame after (mfx_bias_frame_)
    float mfx_bias_ = 0.0f;
    uint64_t mfx_bias_frame_ = UINT64_MAX;
    void NoteMfxBias(const Image& picture, uint32_t out_h) {
        mfx_bias_ = -std::log2(std::max(float(out_h) / float(std::max(picture.h, 1u)), 1.0f));
        mfx_bias_frame_ = frame_;
    }
    float MfxBias() const {
        static const char* e = diag::Env("XBE_LOD_BIAS");  // 0: textures as the render size takes them
        if (e && *e == '0') return 0.0f;
        return mfx_bias_frame_ != UINT64_MAX && frame_ <= mfx_bias_frame_ + 2 ? mfx_bias_ : 0.0f;
    }
    bool mfx_on_ = false, mfx_t_failed_ = false;
    int mfx_t_supported_ = -1;
    uint64_t mfx_on_frame_ = UINT64_MAX;
    uint32_t mfx_in_w_ = 0, mfx_in_h_ = 0;
    Image mfx_out_;
    bool mfx_failed_ = false;
    // MetalFX's temporal scaler (an id<MTLFXTemporalScaler>) and what it is fed (the Metal backend's motion pass, below):
    // the 3D's target and depth as TrackMfx saw them, the depth kept as the 3D left it (mfx_depth_: the motion draws test
    // against it; mfx_depth_r32_: the same as the scaler reads it), the velocity the motion draws write, and the frame
    // they are for. mfx_reset_: the scaler has no picture before this one
    id mfx_temporal_ = nil;
    uint32_t mfx_t_in_w_ = 0, mfx_t_in_h_ = 0, mfx_t_out_w_ = 0, mfx_t_out_h_ = 0;
    Image mfx_depth_, mfx_depth_r32_, mfx_velocity_, mfx_t_out_;
    Surface mfx_rs_{}, mfx_zs_{};
    uint32_t mfx_rt_data_ = 0;
    bool mfx_z_ = false, mfx_kept_ = false, mfx_late_ = false, mfx_pass_ = false, mfx_reset_ = true;
    uint64_t mfx_velocity_frame_ = UINT64_MAX, mfx_scaled_frame_ = UINT64_MAX;  // frame_ values
    std::unordered_map<uint64_t, Stage*> mfx_vertex_stages_, mfx_pixel_stages_;
    // MetalFX's frame interpolator (an id<MTLFXFrameInterpolator>, macOS 26), which makes the picture between the frame
    // before and this one from the temporal scaler's two outputs, the depth and the motion. generated_[0] is the picture
    // it makes (shown first), generated_[1] the frame's own scaled picture (shown half a frame later, and the picture
    // before for the next frame); mfx_fg_frame_ is the frame_ of the last one kept, mfx_fg_shown_ whether this frame's
    // pictures are those (Display must not scale them again)
    id mfx_fg_ = nil;
    int mfx_fg_supported_ = -1;
    bool mfx_fg_failed_ = false, mfx_fg_shown_ = false;
    uint32_t mfx_motion_count_ = 0, mfx_fg_count_ = 0;  // the motion passes begun and the pictures between made, since the log line
    uint32_t mfx_fg_in_w_ = 0, mfx_fg_in_h_ = 0, mfx_fg_out_w_ = 0, mfx_fg_out_h_ = 0;
    uint64_t mfx_fg_frame_ = UINT64_MAX;
    // the 3D's projection as the game's constants give it (MfxView), what the interpolator weighs depth by: depth = A + B / w,
    // so near is where depth is 0, far where it is 1
    // the HUD drawn again at the output's size over the upscaled picture (Backend::SetHudDraw, as Vulkan's HudNative): the
    // scaler and the interpolator get the 3D as the first 2D draw after it found it (mfx_hudless_, a copy of the frame's
    // target taken then), the 2D from that draw on (mfx_hud_from_, of mfx_hud_n_ the frame's draws) comes again onto each
    // picture shown. Not done in a frame whose 2D tests depth (mfx_hud_unsafe_: its depth is the render size's), nor
    // once a replay failed (mfx_hud_off_). XBE_MFX_HUD=0: left out
    Backend::HudDraw hud_draw_ = nullptr;
    void* hud_self_ = nullptr;
    uint32_t mfx_hud_n_ = 0, mfx_hud_from_ = UINT32_MAX, mfx_hud_at_ = 0;
    bool mfx_hud_unsafe_ = false, mfx_hud_off_ = false, hud_replay_ = false;
    // the 3D's depth of field composite was the 2D's first draw: the hudless copy is taken again after it, at the next
    // draw or at Present (MfxKeepAfterDof), so its blur goes through the interpolator with the 3D. Drawn again over
    // the pictures made, it covered what it blurs in black
    bool mfx_dof_rekeep_ = false;
    Image mfx_hudless_, mfx_prev_, mfx_fg_in_;
    bool mfx_fg_scales_ = false;  // the interpolator was made from the temporal scaler (MfxScales)
    // with the game's frame generation (Pictures() over 1), each of the frame's pictures through the temporal scaler:
    // its jitter (mfx_jitter_ while it is drawn, advanced for each picture drawn again and for the next frame), its
    // depth and motion as its motion pass leaves them (MfxKeepSlot), and its picture scaled at Present in the order of
    // their times (MfxScaleKept) into mfx_slot_out_, which Display shows for generated_'s slot (mfx_scaled_mask_)
    std::array<float, 2> mfx_jitter_{};
    uint32_t mfx_jitter_i_ = 0, mfx_scaled_mask_ = 0;
    uint64_t mfx_multi_frame_ = UINT64_MAX;
    std::array<Image, 4> mfx_slot_vel_, mfx_slot_z_, mfx_slot_out_;
    // MotionInDraw (Backend): each 3D draw into the frame writes its motion as its pass's second output, into
    // mfx_velocity_ (cleared at the picture's first draw to kNoVelocity, which no pixel's motion is). A draw that stands
    // still, or moves as the camera does, writes that too where it writes depth, so what it covers lets go of a moving
    // draw's motion under it; MfxResolveVelocity, where the picture ends, fills those pixels from the depth and the
    // camera's rows. The picture's draws found in the one before by the render thread (DrawWas), their velocity scaled by
    // the pictures' times (MotionScale)
    static constexpr float kNoVelocity = 65504.0f;
    const Before* was_in_ = nullptr;
    bool was_paired_ = false;
    uint32_t mfx_vel_clean_ = 0, mfx_vel_jumped_ = 0;  // draws found without a jump, and found past one (a cut jumps all)
    bool mfx_vel_fresh_ = false, mfx_vel_live_ = false;  // cleared for this picture; its draws wrote it, unresolved
    uint64_t mfx_vel_frame_ = UINT64_MAX;                // frame_ it is for
    uint32_t mfx_vel_target_ = 0;                        // the presented target the picture's velocity belongs to
    std::array<float, 4> mfx_vel_scale_{1, 1, 1, 1};
    Image mfx_vel_copy_;  // the velocity as the draws wrote it, read while it is filled in
    struct VelCamera {
        bool have = false;
        std::array<float, 4> now[3] = {}, was[3] = {};  // the camera's rows, and the picture before's
    } mfx_vel_cam_;
    // the view of the 3D (MfxView): viewport rows, projection rows, and depth = A + B / distance
    std::array<float, 4> mfx_vp_[2]{}, mfx_pr_[4]{};
    float mfx_depth_ab_[2] = {};
    bool mfx_view_ok_ = false, mfx_view_many_ = false;
    uint64_t mfx_view_frame_ = UINT64_MAX;
    std::array<std::array<float, 2>, 4> mfx_slot_jitter_{};
    std::array<uint64_t, 4> mfx_slot_frame_{UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};
    uint32_t mfx_phases_ = 16;  // the jitter's cycle: 8 a pixel of the output each render pixel covers (as Vulkan's upscalers)
    float mfx_near_ = 1.0f, mfx_far_ = 1000.0f, mfx_fov_y_ = 1.0f, mfx_aspect_ = 16.0f / 9.0f;
    std::chrono::steady_clock::time_point mfx_fg_last_{};
    std::array<float, 2> jitter_{};  // the viewport offset of the 3D draws being made, in host pixels
    id<MTLCommandQueue> queue_ = nil;
    CAMetalLayer* layer_ = nil;
    bool bc_ = false;  // BC1 to BC3 textures
    int vsync_ = -1;
    Ring vertices_, indices_, uniforms_;
    // what a tessellated draw's vertex stage writes for the next to read (TessCaptureGlsl); the GPU's, never the CPU's
    Ring tess_ring_;
    std::unordered_map<uint64_t, Stage*> tess_capture_;  // by the vertex stage's hash
    std::unordered_map<uint32_t, Stage*> tess_domain_;   // by g_program_shading entry
    double driver_timing_[9]{};
    uint32_t driver_frames_ = 0;
    PerfClock::time_point driver_start_ = PerfClock::now();

    // ---- the command buffer and the pass in it
    id<MTLCommandBuffer> cmd_ = nil, last_ = nil;
    uint64_t issued_ = 0, cmd_serial_ = 0, committed_ = 0;
    std::shared_ptr<std::atomic<uint64_t>> completed_ = std::make_shared<std::atomic<uint64_t>>(0);
    // XBE_PERF: what the GPU took (command buffers' GPU times, in ns), and the passes encoded since the last line
    std::shared_ptr<std::atomic<uint64_t>> gpu_ns_ = std::make_shared<std::atomic<uint64_t>>(0);
    // XBE_PERF: the GPU time by what the command buffer held (SetBucket cuts them at the borders): 0 the rest, 1 the
    // motion pass, 2 the upscaler (MetalFX's), 3 the frame interpolator, 4 showing the pictures
    static constexpr int kBuckets = 9;
    struct Buckets {
        std::atomic<uint64_t> ns[kBuckets]{};
        std::atomic<uint64_t> last_end{0};  // the latest end of a buffer, ns
    };
    std::shared_ptr<Buckets> gpu_buckets_ = std::make_shared<Buckets>();
    int gpu_bucket_ = 0;
    void SetBucket(int b) {
        if (b == gpu_bucket_ || !diag::Perf()) return;
        Commit();
        gpu_bucket_ = b;
    }
    uint32_t perf_passes_ = 0, perf_commands_ = 0;
    uint64_t perf_pixels_ = 0;
    // XBE_PERF's 'metal gpu passes': a pair of GPU timestamps around each pass Encoder() begins (stage boundary
    // samples in a ring), resolved when the command buffer that held them completes, summed by what the pass was
    // (size, formats, its first draw's programs)
    static constexpr NSUInteger kPassSamples = 4096;
    struct PassNote {
        NSUInteger index;
        uint64_t vs = 0, ps = 0;
        uint32_t w = 0, h = 0, fmt = 0, samples = 1, draws = 0;
        bool depth_only = false;
    };
    struct PassSum {
        double ticks = 0, passes = 0, draws = 0;
    };
    struct PassStats {
        std::mutex lock;
        std::unordered_map<std::string, PassSum> sums;
        double all_ticks = 0;
        uint64_t last_end = 0;  // the latest end of a pass already counted
    };
    id<MTLCounterSampleBuffer> pass_samples_ = nil;
    NSUInteger pass_next_ = 0;
    std::vector<PassNote> pass_notes_;  // those in the command buffer being encoded
    std::shared_ptr<PassStats> pass_stats_ = std::make_shared<PassStats>();
    uint64_t pass_cpu0_ = 0, pass_gpu0_ = 0;
    void MakePassSamples() {
        if (!diag::Perf() || pass_samples_) return;
        if (![device_ supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
            LOGR("metal gpu passes: the device cannot sample timestamps at stage boundaries");
            return;
        }
        id<MTLCounterSet> set = nil;
        for (id<MTLCounterSet> c in device_.counterSets)
            if ([c.name isEqualToString:MTLCommonCounterSetTimestamp]) set = c;
        if (!set) {
            LOGR("metal gpu passes: no timestamp counter set");
            return;
        }
        MTLCounterSampleBufferDescriptor* d = [[MTLCounterSampleBufferDescriptor alloc] init];
        d.counterSet = set;
        d.storageMode = MTLStorageModeShared;
        d.sampleCount = kPassSamples;
        d.label = @"pass timestamps";
        NSError* err = nil;
        pass_samples_ = [device_ newCounterSampleBufferWithDescriptor:d error:&err];
        if (!pass_samples_) {
            LOGR("metal gpu passes: no sample buffer: %s", err ? err.localizedDescription.UTF8String : "?");
            return;
        }
        MTLTimestamp cpu = 0, gpu = 0;
        [device_ sampleTimestamps:&cpu gpuTimestamp:&gpu];
        pass_cpu0_ = cpu;
        pass_gpu0_ = gpu;
    }
    // the first draw of the pass just begun names it
    void NotePassDraw(uint64_t vs, uint64_t ps) {
        if (pass_notes_.empty() || !enc_) return;
        PassNote& n = pass_notes_.back();
        if (!n.draws) n.vs = vs, n.ps = ps;
        n.draws++;
    }
    id<MTLRenderCommandEncoder> enc_ = nil;
    __unsafe_unretained id<MTLTexture> enc_color_ = nil, enc_depth_ = nil;
    // the picture's velocity beside the colour (MotionInDraw), the pass's and the wanted one's; want_vel_write_: the
    // draws to come write it (their pipelines do), else only have it attached
    __unsafe_unretained id<MTLTexture> enc_vel_ = nil, want_vel_ = nil;
    bool want_vel_write_ = false;
    // a multisampled colour target's own texture, resolved into as its pass ends (Image::resolve): the pass's, the
    // wanted one's
    __unsafe_unretained id<MTLTexture> enc_resolve_ = nil, want_resolve_ = nil;
    // the multisampled colour textures whose last pass resolved them, and into what: nothing drawn into them since,
    // so a resolve asked for (ResolveTexture) is already made. Held, so their addresses stay theirs
    struct Resolved {
        id<MTLTexture> ms = nil, into = nil;
    };
    std::unordered_map<void*, Resolved> resolved_;
    // XBE_PERF: multisampled colour passes, those that loaded the samples, resolves made as a pass ended and alone
    uint32_t perf_ms_passes_ = 0, perf_ms_loads_ = 0, perf_resolves_folded_ = 0, perf_resolves_alone_ = 0;
    // the targets the next draw is into, and what is to be cleared as their pass begins
    __unsafe_unretained id<MTLTexture> want_color_ = nil, want_depth_ = nil;
    bool clear_color_ = false, clear_z_ = false, clear_stencil_ = false;
    float clear_rgba_[4]{}, clear_depth_ = 1;
    // what each depth texture's passes have shown of whether its contents outlive a pass: one that every pass of
    // begins with a full clear and nothing ever reads (sampled or copied) need not be stored when its pass ends
    struct DepthUse {
        __weak id<MTLTexture> tex = nil;
        uint32_t clear_streak = 0;  // passes in a row that began with a full clear
        bool keep = false;          // read, or loaded after a pass that dropped it: stored from then on
        bool dropped = false;       // the last pass's store was skipped
    };
    std::unordered_map<void*, DepthUse> depth_use_;
    static constexpr uint32_t kDepthDropAfter = 60;
    DepthUse& UseOf(id<MTLTexture> tex) {
        DepthUse& u = depth_use_[(__bridge void*)tex];
        if (u.tex != tex) {
            u = DepthUse{};
            u.tex = tex;
        }
        return u;
    }
    // a depth texture (or a view of one) read by a shader or a copy: its contents are wanted
    void MarkDepthRead(id<MTLTexture> tex) {
        if (!tex) return;
        id<MTLTexture> base = tex.parentTexture ? tex.parentTexture : tex;
        UseOf(base).keep = true;
    }
    uint32_t clear_stencil_value_ = 0;
    uint32_t enc_w_ = 0, enc_h_ = 0;
    bool skip_draw_ = false;  // the scissor is empty: nothing to draw

    std::unordered_map<uint64_t, Image> textures_;
    // a picture drawn in a texture's place (gpu::Replacement, a game's redrawn HUD art), found by the texels' hash at
    // each upload, kept with the texture's entry in textures_ (its key)
    struct Replaced {
        int index = -1;
        bool checked = false;  // looked for since the last upload
        uint64_t tags = 0;     // ReplacementTags when looked for
        Image image;
    };
    std::unordered_map<uint64_t, Replaced> replaced_;
    // a picture drawn from the texture's own texels changed (gpu::SetRedraw, a game's recolouring), found by the
    // texels' pack key, worked out at a bind after each upload while a redraw is set; kept with the texture's entry in
    // textures_ (its key)
    struct Redrawn {
        uint64_t key = 0;
        bool key_due = true;   // uploaded since the key was worked out
        bool dynamic = false;  // written again within seconds (a movie, a scrolling sign): never keyed
        uint32_t uploads = 0;
        uint64_t last_upload = 0;
        RedrawTrack track;
        Image image;
    };
    std::unordered_map<uint64_t, Redrawn> redrawn_;
    // a glyph atlas drawn again from the player's font (gpu::FontAtlas): its picture, made again when the atlas or
    // the title's texels changed
    struct FontPicture {
        uint64_t id = 0, signature = 0;
        Image image;
    };
    std::unordered_map<uint64_t, FontPicture> fonts_;
    // a texture pack's picture (gpu::pack), found by the texels' key at each upload, kept with the texture's entry in
    // textures_ (its key)
    struct Packed {
        uint64_t key = 0, last_upload = 0;
        uint32_t uploads = 0, shift = 0;  // shift: levels the picture has above the title's level 0
        bool wait = false;                // the pack is making it: asked again at each bind
        bool dynamic = false;             // written again within seconds (a movie, a scrolling sign): never keyed
        Image image;
    };
    std::unordered_map<uint64_t, Packed> packed_;
    uint32_t lod_[6] = {};  // the stage's texture is a pack's picture: levels it has above the title's level 0 (Sampler)
    // a level's baked lightmap made larger with its edges smoothed (app::Settings::smooth_lightmaps, lightmap.cpp): the
    // field made on a worker, the picture by a pass here once it is ready
    struct LightmapJob {
        Host host = Host::BGRA8;
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0, scale = 1;
        float along = 5;
        LightmapField field;
        std::atomic<bool> done{false};
    };
    struct Lightmap {
        uint32_t layers = 0;  // LightLayersGeneration it was looked up at
        bool layer = false, lightmap = false, failed = false;
        uint32_t params = 0;  // LightmapParams the job or image was made with
        std::shared_ptr<LightmapJob> job;
        Image image;
    };
    std::unordered_map<uint64_t, Lightmap> lightmaps_;
    // Character shadows (smooth_character_shadows): a silhouette the title draws small, at about the size it covers
    // on screen, was a staircase at its edge. Once a draw multiplies one onto the frame its target is made again
    // SilhouetteSupersample() times larger, and its reads average that back down (NoteStageReads)
    std::unordered_set<uint32_t> silhouettes_;
    static float SilhouetteSupersample() {
        static const float n = [] {
            const char* v = diag::Env("XBE_SHADOW_SS");  // 1 leaves them at the render scale, for an A/B
            return v ? std::clamp(float(std::atof(v)), 1.0f, 4.0f) : 2.0f;
        }();
        return n;
    }
    // what Targets::Target makes the surface at data larger by
    float SizeBoost(uint32_t data, bool depth) const {
        return !depth && app::Get().smooth_character_shadows && silhouettes_.count(data) ? SilhouetteSupersample() : 1.0f;
    }
    // a draw's textures read: a draw multiplying a small target onto the frame notes it a silhouette, and a read of a
    // larger one averages its texels, as the console's taps did
    void NoteStageReads(const State& s, const Image* rt, StageTextures& t) {
        const auto sm = [&](uint32_t method) { return s.simple[method >> 2]; };
        const bool multiplies = sm(kMBlendEnable) && ((sm(kMSrcBlend) == 0x306 && sm(kMDestBlend) == 0) ||
                                                      (sm(kMSrcBlend) == 0 && sm(kMDestBlend) == 0x300));
        const bool to_frame = rt && !rt->depth && rt->guest.w == guest_frame_.w && rt->guest.h == guest_frame_.h;
        for (int i = 0; i < 4; i++) {
            const Image* tx = t.images[i];
            if (!tx || !t.is_rt[i] || tx->depth) continue;
            const bool off_frame = tx->guest.w != guest_frame_.w || tx->guest.h != guest_frame_.h;
            if (multiplies && to_frame && off_frame && tx != rt && app::Get().smooth_character_shadows &&
                SilhouetteSupersample() > 1.0f && silhouettes_.insert(tx->data).second)
                LOGR("metal: shadow silhouette %08X (%ux%u) drawn %gx larger from the next frame", tx->data, tx->guest.w,
                     tx->guest.h, SilhouetteSupersample());
            const float boost = tx->boost;
            const float k = std::max(float(tx->w) / tx->guest.w, float(tx->h) / tx->guest.h);
            if (boost <= 1.0f || k <= kUpscaledMin) continue;
            // its softening reads its own target (a copy of it): each tap averages its console texel
            if (rt && tx->data == rt->data) {
                t.wide[i] = k;
                t.box[i] = 1;
                t.info[i].flags |= kTexWide;
            } else if (multiplies) {
                // laid onto the ground: each tap averages the boost's texels, one render scale texel
                t.wide[i] = k;
                t.box[i] = boost / k;
                t.info[i].flags |= kTexWide;
            }
        }
    }
    struct {
        std::mutex lock;
        std::condition_variable wake;
        std::deque<std::shared_ptr<LightmapJob>> queue;
        std::thread thread;
        bool stop = false;
    } lmw_;
    bool smooth_[6] = {};  // the stage's texture is a replacement: sampled linear across all its levels (Sampler)
    // stages by source hash, programs by their stages' hashes
    std::unordered_map<uint64_t, Stage> stages_;
    std::unordered_map<uint64_t, Stage*> vertex_stages_, pixel_stages_;
    std::unordered_map<uint64_t, Program> programs_;
    std::unordered_map<uint64_t, id<MTLRenderPipelineState>> pipelines_;
    std::unordered_map<uint64_t, id<MTLDepthStencilState>> depth_states_;
    std::unordered_map<ShadingField (*)(), Image> fields_;
    Image dof_[4];  // SmoothDepthOfField's: the half size picture, near h and v, the gather
    std::unordered_map<uint64_t, std::vector<uint8_t>> shader_cache_;
    std::filesystem::path shader_cache_path_;
    bool shader_cache_valid_ = false;
    std::mutex shader_cache_lock_;  // shader_cache_ and its file: the warm-up's threads compile too
    // The warm-up (StartWarmUp): the stages and pipelines shaders.rec, the shipped records (app::GameInfo::base_shaders)
    // and the disc's (gpu/shader_gen.h) name, made on threads under the title's while it boots, taken by CachedStage
    // and Pipeline as a draw first needs them. No MTLBinaryArchive: one read back took about 70 times its file's size
    // of heap, never given back (15 of about 20 MB: 15.5 GB, 28 s), so a later run's pipelines come from the system's
    // own cache of the GPU's code
    struct Warm {
        std::mutex lock;
        std::unordered_map<uint64_t, Stage> stages;                     // by SourceHash
        std::unordered_map<uint64_t, id<MTLRenderPipelineState>> psos;  // by PipelineHash
        std::atomic<bool> stop{false};
        std::atomic<bool> running{false};
        std::thread thread;
    } warm_;
    // the render thread's: shader_gen::Stamp of the last warm-up (0 none, or one stopped), the frames until the
    // settings are checked against it (CheckWarmUp), and the vertex programs recorded and since drawn
    uint64_t warm_stamp_ = 0;
    int warm_check_ = 0;
    shader_record::Programs warm_programs_;
    // the draws' shaders and pipelines recorded into shaders.rec as the Vulkan renderer records them (the same
    // VertexEntry, PixelKey and PipelineEntry: either renderer warms up from the other's), and each stage's record id
    shader_record::Recorder record_;
    std::unordered_map<const Stage*, uint64_t> record_ids_;
    // Metal 3 on macOS 14: a vertex stream's stride set as it is bound (MTLBufferLayoutStrideDynamic), not part of the
    // pipeline, as on Vulkan: records keep no strides, so the warm-up makes only such pipelines
    bool dyn_stride_ = false;
    std::array<std::array<float, 4>, 192> last_vsc_{};
    DrawConstants last_dc_{};
    bool last_vsc_valid_ = false, last_dc_valid_ = false;
    // where the draw's two constant blocks are in the uniform ring (the store they were put in, and its generation)
    id<MTLBuffer> vc_buffer_ = nil, dc_buffer_ = nil;
    uint32_t vc_offset_ = 0, dc_offset_ = 0;
    uint64_t vc_generation_ = 0, dc_generation_ = 0;
    std::unordered_map<uint64_t, id<MTLSamplerState>> samplers_;
    // the state of the pass in progress as last set (Set*): what is set again only when it differs
    struct Bound {
        bool valid = false;
        __unsafe_unretained id<MTLRenderPipelineState> pso = nil;
        __unsafe_unretained id<MTLDepthStencilState> depth_state = nil;
        bool cull = false, wire = false;
        MTLWinding front = MTLWindingClockwise;
        float zslope = 0, zbias = 0;
        float blend_color[4]{};
        uint32_t stencil_ref = 0;
        Viewport viewport{};
        Rect scissor{};
        struct Cb {
            __unsafe_unretained id<MTLBuffer> buffer = nil;
            uint32_t offset = 0;
        } cb[kBuffers];
        struct Vb {
            __unsafe_unretained id<MTLBuffer> buffer = nil;
            uint32_t offset = 0;
            uint32_t stride = 0;  // the dynamic stride set, 0 none
        } vb[16];
        __unsafe_unretained id<MTLTexture> tex[2][kSlots];
        __unsafe_unretained id<MTLSamplerState> smp[2][kSlots];
    } bound_;
    Stage *blit_vs_ = nullptr, *blit_ps_ = nullptr, *copy_ps_ = nullptr, *copy_depth_ps_ = nullptr,
          *copy_stencil_ps_ = nullptr, *clear_vs_ = nullptr, *clear_ps_ = nullptr;
    std::unordered_map<std::string, Stage*> pass_stages_;  // full-screen passes by entry and source
    Image screen_;  // the window's drawable while a picture is drawn onto it (Display)
    // HDR output (macOS calls it extended dynamic range): the layer a 16 bit float one in linear Rec.709 where 1 is the
    // system's SDR white (ConfigureHdr), the picture drawn at the window's size as for SDR into hdr_frame_ and the
    // overlay into hdr_ui_, kEdrGlsl putting both into the drawable
    bool lm_ready_ = false;  // the lightmap smoother runs
    bool hdr_ok_ = false;  // a display offers headroom
    bool hdr_on_ = false;  // the layer is set up for it
    Image hdr_frame_, hdr_ui_;
    // highlights (app::Settings::hdr_highlights): the 3D picture as the 2D came to draw over it (KeepHdrWorld), the
    // mask of where the finished picture still is it (MakeHdrMask, kept for the pictures made from it after)
    Image hdr_3d_, hdr_mask_;
    uint32_t hdr_3d_data_ = 0;
    bool hdr_kept_ = false, hdr_mask_ok_ = false;
    float hdr_headroom_ = 1.0f;  // the display's, as the last look found it
    PerfClock::time_point hdr_looked_{};
    HudSplit hud_;  // g_hud_split: the HUD's elements, and the draw's remap (its viewport and scissor)
    Image smaa_area_, smaa_search_;
    id<MTLSamplerState> blit_sampler_ = nil, copy_sampler_ = nil;
    id<MTLTexture> dummy_[5] = {};  // by MslTextureKind: what a texture slot with nothing for it reads
    std::vector<Query> counted_;
    id<MTLBuffer> visibility_ = nil;
    uint32_t visibility_next_ = 0;
    id<MTLBuffer> readback_ = nil;
    struct Recorded {
        Image im;
        std::string note;
    };
    std::vector<Recorded> recorded_;  // XBE_INTERP_RECORD's ring, the next written at recorded_next_
    uint64_t recorded_next_ = 0;
    std::vector<Report> reports_;
    uint32_t poll_draws_ = 0;  // Draw looks at reports_ every 32nd draw
    // drawing again: the frame's draws' geometry where they put it in the rings, by their serial (Draw calls in the
    // pass, Pass and Uncounted as Vulkan's pass_serial_), for a draw drawn again as the frame drew it (AsDrawn) to
    // draw from instead of putting the same bytes in again, while the stores they went to are the rings' still
    struct KeptGeometry {
        uint32_t serial = 0;
        uint64_t vertex_store = 0, index_store = 0;  // the rings' generations
        uint32_t buffer_count = 0, index_bytes = 0, index_offset = 0;
        MTLIndexType index_type = MTLIndexTypeUInt16;
        uint32_t base[16]{}, bytes[16]{};
        // as assembled, before Draw repacked misaligned streams, and the strides and element offsets after
        uint32_t source_bytes[16]{}, stride[16]{};
        uint16_t offset[16]{};
    };
    std::vector<KeptGeometry> kept_geometry_;
    size_t kept_next_ = 0;
    uint32_t serial_ = 0;
    bool as_drawn_ = false, uncounted_ = false;  // AsDrawn and Uncounted, for the next Draw
    bool keep_geometry_ = false;
    uint32_t ww_ = 0, wh_ = 0;
    uint32_t draws_since_ = 0, issued_draws_ = 0;
    int max_texture_ = 16384;
    bool ui_ = false;
    State sprite_;
    Assembled assembled_;
    std::array<std::vector<uint8_t>, 16> color_buffers_, padded_buffers_;

    // ---- F3: the next frame's draws and targets saved (frame.txt and bitmaps under diag::CaptureDir), as the Vulkan
    // renderer does it: each draw's line, its constants and shaders, a target written out when the frame leaves it
    FILE* cap_ = nullptr;
    std::filesystem::path cap_dir_;
    uint32_t cap_i_ = 0, cap_rt_ = 0, cap_seq_ = 0, cap_more_ = 0;
    std::unordered_set<uint32_t> cap_seen_;
    std::unordered_set<uint64_t> cap_sh_;
    std::array<std::array<float, 4>, 192> cap_vsc_{};
    decltype(DrawConstants::pc) cap_pc_{};
    Image cap_depth_, cap_scratch_;
    // XBE_CAPTURE_STEPS=1: a small target saved after each of the first draws into it (what each draw did)
    const Image* cap_last_ = nullptr;
    uint32_t cap_last_i_ = 0, cap_steps_ = 0;
    void CapFlushStep() {
        if (!cap_last_) return;
        char name[32];
        std::snprintf(name, sizeof(name), "step_%04u", cap_last_i_);
        CapSaveImage(*cap_last_, name);
        cap_last_ = nullptr;
    }

    // an image's pixels as a bitmap, at the console's size (XBE_CAPTURE_FULL=1: its own); a depth image as grey
    void CapSaveImage(const Image& im, const char* name) {
        static const bool full = diag::Env("XBE_CAPTURE_FULL") && std::atoi(diag::Env("XBE_CAPTURE_FULL"));
        if (!im.tex || im.samples != 1) return;
        const Image* src = &im;
        if (im.depth) {
            static const char* const kDepthGrey = R"(#version 450
layout(TEXB(0)) uniform texture2D depth;
)" GPU_FS_BEGIN R"(
void main() {
    ivec2 size = textureSize(depth, 0);
    float z = texelFetch(depth, min(ivec2(saturate(uv) * vec2(size)), size - 1), 0).x;
    frag = vec4(z, z, z, 1.0);
}
)" GPU_FS_END R"(
)";
            if (!ScratchColor(cap_depth_, im.w, im.h)) return;
            if (!FullScreenPass(kDepthGrey, "psmain", cap_depth_, ViewportOf(im.w, im.h), {im.view()}, {})) return;
            src = &cap_depth_;
        }
        const uint32_t w = full || !im.guest.w ? im.w : im.guest.w, h = full || !im.guest.h ? im.h : im.guest.h;
        if (w != src->w || h != src->h) {
            if (!ScratchColor(cap_scratch_, w, h)) return;
            if (!BlitColor(*src, WholeImage(*src), cap_scratch_, WholeImage(cap_scratch_), blit_sampler_)) return;
            src = &cap_scratch_;
        }
        std::vector<uint8_t> px(size_t(w) * h * 4);
        if (!ReadBack(*src, w, h, w * 4, px.data())) return;
        WriteBmp(cap_dir_ / (std::string(name) + ".bmp"), px, w, h);
    }
    // the frame moves to another target: save the one it leaves
    void CapStep(const Image* rt) {
        CapFlushStep();
        const uint32_t d = rt ? rt->data : 0;
        if (d == cap_rt_) return;
        if (cap_rt_) {
            char name[32];
            if (auto it = targets_.find(ResourceKey(cap_rt_, false)); it != targets_.end()) {
                std::snprintf(name, sizeof(name), "%04u_%08X", cap_i_, cap_rt_);
                CapSaveImage(it->second, name);
            }
            if (auto it = targets_.find(ResourceKey(cap_rt_, true)); it != targets_.end()) {
                std::snprintf(name, sizeof(name), "%04u_%08X_z", cap_i_, cap_rt_);
                CapSaveImage(it->second, name);
            }
        }
        cap_rt_ = d;
    }
    void CaptureShader(const char* kind, uint64_t key, const std::string& src) {
        if (!cap_sh_.insert(key).second) return;
        char name[48];
        std::snprintf(name, sizeof(name), "%s_%016llX.glsl", kind, (unsigned long long)key);
        if (FILE* f = OpenFile(cap_dir_ / name, "w")) {
            std::fwrite(src.data(), 1, src.size(), f);
            std::fclose(f);
        }
        std::fprintf(cap_, "     %s\n", name);
    }
    void StartCapture() {
        const std::time_t now = std::time(nullptr);
        const std::tm tm = *std::localtime(&now);
        char stamp[32];
        std::snprintf(stamp, sizeof(stamp), "%02d%02d%02d_%u", tm.tm_hour, tm.tm_min, tm.tm_sec, cap_seq_);
        std::error_code ec;
        cap_dir_ = std::filesystem::weakly_canonical(app::StateDir() / diag::CaptureDir() / stamp, ec);
        for (int n = 2; std::filesystem::exists(cap_dir_, ec); n++)
            cap_dir_ = std::filesystem::weakly_canonical(
                app::StateDir() / diag::CaptureDir() / (std::string(stamp) + "-" + std::to_string(n)), ec);
        std::filesystem::create_directories(cap_dir_, ec);
        cap_ = OpenFile(cap_dir_ / "frame.txt", "w");
        cap_i_ = cap_rt_ = 0;
        cap_seen_.clear();
        cap_sh_.clear();
        cap_vsc_ = {};
        std::memset(&cap_pc_, 0, sizeof(cap_pc_));
        // every texture uploaded again in this frame, so each one's pixels can be saved with its draw
        textures_.clear();
    }
    void FinishCapture(const Image* picture) {
        CapStep(nullptr);
        cap_steps_ = 0;
        if (picture) CapSaveImage(*picture, "final");
        std::fclose(cap_);
        cap_ = nullptr;
        LOGR("metal: frame captured to %s", cap_dir_.string().c_str());
    }
    // a draw's line: its state, textures, samplers, constants and shaders, and the bitmaps of its textures
    void CaptureDraw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices,
                     const Assembled& a, const Stage& vs, const Stage& ps, const PixelKey& pk, const Image* rt, const Image* ds,
                     const StageTextures& t, const DrawConstants& c, const ShaderChoice& sh) {
        PsoKey k{};
        k.vs = vs.hash;
        k.regs = a.regs;
        k.topo = uint32_t(a.topology);
        k.samples = 1;
        KeyBlend(s, k);
        KeyDepthStencil(s, a, k);
        KeyRasterizer(s, a, k);
        static const bool steps = diag::Env("XBE_CAPTURE_STEPS") && std::atoi(diag::Env("XBE_CAPTURE_STEPS"));
        if (steps && rt && rt->w <= 256 && cap_steps_++ < 24) {
            cap_last_ = rt;
            cap_last_i_ = cap_i_;
        }
        CaptureDrawLine(cap_, cap_i_++, ds ? s.zs.data : 0, s, prim, count, k, c);
        const interp::Tag& tag = interp::g_run_tag;
        std::fprintf(cap_, " op %X from %08X src %08X walked %08X", k.op, tag.caller, tag.source, tag.walked);
        if (tag.hud_depth) {
            std::fprintf(cap_, " scopes %u:", tag.hud_depth);
            for (uint32_t id : tag.hud)
                if (id) std::fprintf(cap_, " %08X", id);
        }
        if (tag.stack[0]) {
            std::fprintf(cap_, " stack");
            for (uint32_t ra : tag.stack)
                if (ra) std::fprintf(cap_, " %06X", ra);
        }
        for (int i = 0; i < 4; i++) {
            TextureDesc d;
            if (!s.textures[size_t(i)] || !Describe(s.textures[size_t(i)], d)) continue;
            const bool target = targets_.count(ResourceKey(d.data, Format(d.format).depth)) != 0;
            const Image* im = t.images[i];
            std::fprintf(cap_, " | t%d %08X fmt %X %ux%u%s%s%s", i, d.data, d.format, d.width, d.height,
                         target ? " target" : "", im ? "" : " unbound", t.info[i].shadow ? " shadow" : "");
            if (im && !target && t.info[i].kind == kTex2D && cap_seen_.insert(d.data).second &&
                im->tex.pixelFormat == MTLPixelFormatBGRA8Unorm && im->tex.storageMode == MTLStorageModeShared) {
                std::vector<uint8_t> px(size_t(im->w) * im->h * 4);
                [im->tex getBytes:px.data()
                      bytesPerRow:size_t(im->w) * 4
                       fromRegion:MTLRegionMake2D(0, 0, im->w, im->h)
                      mipmapLevel:0];
                char name[48];
                std::snprintf(name, sizeof(name), "tex_%08X.bmp", d.data);
                WriteBmp(cap_dir_ / name, px, im->w, im->h);
            }
        }
        std::fprintf(cap_, " pkey %016llX%s", (unsigned long long)ps.hash,
                     DescribeInputs(s, start, indices, std::min(2u, std::max(count, 1u))).c_str());
        if (sh.shading) std::fprintf(cap_, " | shading %u", sh.shading);
        std::fprintf(cap_, "\n     stages modes %05X", s.ps ? s.rs[kRsPsTextureModes] : 0);
        for (int i = 0; i < 4; i++) {
            if (!t.images[i] && i >= 2) continue;
            const auto& ts = s.tss[size_t(i)];
            std::fprintf(cap_, "\n     s%d filter %u %u %u | d3d addr %u %u border %08X shadow func %u", i,
                         ts[kTssMinFilter], ts[kTssMagFilter], ts[kTssMipFilter], ts[kTssAddressU], ts[kTssAddressV],
                         ts[kTssBorderColor], CmpIndex(s.rs[kRsShadowFunc]));
        }
        CaptureConstantChanges(cap_, s, cap_vsc_);
        std::fprintf(cap_, "\n     atest ref %g func %g", c.misc[0], c.misc[1]);
        if (std::memcmp(&cap_pc_, &c.pc, sizeof(cap_pc_)) != 0) {
            std::memcpy(&cap_pc_, &c.pc, sizeof(cap_pc_));
            std::fprintf(cap_, "\n     pcset");
            for (size_t r = 0; r < std::size(c.pc); r++)
                std::fprintf(cap_, " (%.3f %.3f %.3f %.3f)", c.pc[r][0], c.pc[r][1], c.pc[r][2], c.pc[r][3]);
        }
        if (count > kQuadVertices && !cap_sh_.count(vs.hash)) CaptureInputs(cap_, s, a, c);
        if (count <= kQuadVertices) CaptureInputs(cap_, s, a, c);
        std::fputc('\n', cap_);
        CaptureShader("vs", vs.hash, VertexGlsl(MakeVertexEntry(s, a, sh), DrawProgram(s, sh)));
        CaptureShader("ps", ps.hash, PixelGlsl(pk));
    }

    // Begin: a render size SetGuestSize changed worked out before anything is drawn at it
    bool rescale_ = false;
    void Begin() {
        if (std::exchange(rescale_, false)) ApplyRenderScale();
    }

    // ---- the command buffer
    id<MTLCommandBuffer> Cmd() {
        if (!cmd_) {
            cmd_ = [queue_ commandBuffer];
            cmd_serial_ = ++issued_;
        }
        return cmd_;
    }
    // the serial of the command buffer that reads what is encoded now
    uint64_t UseSerial() const { return cmd_ ? cmd_serial_ : issued_; }
    bool Done(uint64_t serial) const { return completed_->load(std::memory_order_acquire) >= serial; }
    // the pass in progress ended, after the clears waiting are made (a clear with no draw after it is still a clear)
    void EndEncoder() {
        if ((clear_color_ || clear_z_ || clear_stencil_) && (want_color_ || want_depth_)) Encoder();
        clear_color_ = clear_z_ = clear_stencil_ = false;
        EndEncoderNow();
    }
    void EndEncoderNow() {
        if (!enc_) return;
        if (enc_depth_) {
            DepthUse& u = UseOf(enc_depth_);
            const bool drop = !u.keep && u.clear_streak >= kDepthDropAfter;
            const MTLStoreAction action = drop ? MTLStoreActionDontCare : MTLStoreActionStore;
            [enc_ setDepthStoreAction:action];
            [enc_ setStencilStoreAction:action];
            u.dropped = drop;
        }
        if (enc_resolve_) {
            // kept, as later passes may load it, and resolved: the target is then the samples' as they are now
            [enc_ setColorStoreAction:MTLStoreActionStoreAndMultisampleResolve atIndex:0];
            if (resolved_.size() >= 256) resolved_.clear();
            resolved_[(__bridge void*)enc_color_] = Resolved{enc_color_, enc_resolve_};
        }
        [enc_ endEncoding];
        enc_ = nil;
        enc_color_ = enc_depth_ = enc_vel_ = nil;
        enc_resolve_ = nil;
    }
    // the shortest time a picture stays on screen when the pictures a second (the fps cap times frame generation) are a
    // whole number of the screen's refreshes, two or more (60 FPS on a 120 Hz ProMotion screen): each picture then shows
    // for as many refreshes, where one finished a little early or late would show for one refresh or three in place of
    // two. Half a millisecond short of it, so a picture on time isn't held a refresh more. 0, shown at the next refresh:
    // with vsync off, no cap, the rate at or past the screen's, or not a whole number of refreshes (ProMotion would show
    // the pictures at that rate, other screens round it up)
    static double PresentMinimum() {
        const auto& set = app::Get();
        if (!app::Vsync(set) || !set.fps_cap) return 0.0;
        const double rate = double(set.fps_cap) * double(std::max(set.frame_generation, 1u));
        const double refreshes = app::MonitorHz() / rate;
        if (refreshes < 1.9 || std::abs(refreshes - std::round(refreshes)) > 0.05) return 0.0;
        return 1.0 / rate - 0.0005;
    }
    // the work encoded so far to the GPU now, where a picture's own commit is a wait for a drawable and its time away:
    // the frame's 3D (each picture's, as it is kept), the scalers and the interpolator then run under what the CPU does
    // next and the pictures before. XBE_METAL_HOLD_COMMIT=1: only at the pictures' commits, as before
    void CommitAhead() {
        static const bool hold = diag::Env("XBE_METAL_HOLD_COMMIT") != nullptr;
        if (!hold) Commit();
    }
    // the command buffer to the GPU, shown on drawable if there is one
    void Commit(id<CAMetalDrawable> drawable = nil) {
        EndEncoder();
        if (!cmd_ && drawable) Cmd();
        if (!cmd_) return;
        if (drawable) {
            if (const double least = PresentMinimum(); least > 0.0)
                [cmd_ presentDrawable:drawable afterMinimumDuration:least];
            else
                [cmd_ presentDrawable:drawable];
        }
        const uint64_t serial = cmd_serial_;
        auto done = completed_;
        auto gpu = gpu_ns_;
        auto buckets = gpu_buckets_;
        const int bucket = gpu_bucket_;
        perf_commands_++;
        auto notes = std::move(pass_notes_);
        pass_notes_.clear();
        auto stats = pass_stats_;
        id<MTLCounterSampleBuffer> samples = pass_samples_;
        [cmd_ addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
            if (samples && !notes.empty()) {
                std::lock_guard<std::mutex> g(stats->lock);
                for (const PassNote& n : notes) {
                    NSData* data = [samples resolveCounterRange:NSMakeRange(n.index, 2)];
                    if (!data || data.length < 2 * sizeof(MTLCounterResultTimestamp)) continue;
                    const auto* t = static_cast<const MTLCounterResultTimestamp*>(data.bytes);
                    if (t[0].timestamp == MTLCounterErrorValue || t[1].timestamp == MTLCounterErrorValue ||
                        t[1].timestamp <= t[0].timestamp)
                        continue;
                    char key[160];
                    std::snprintf(key, sizeof(key), "%ux%u fmt %u%s x%u vs %llX ps %llX", n.w, n.h, n.fmt,
                                  n.depth_only ? " depth" : "", n.samples, (unsigned long long)n.vs,
                                  (unsigned long long)n.ps);
                    PassSum& sum = stats->sums[key];
                    // passes overlap (the next one's vertex work runs under this one's fragment work, and a span
                    // holds the wait for the one before): a pass is charged from the later of its start and the
                    // end of the one counted before, so the kinds add up to the GPU's busy time
                    const uint64_t from = std::max(t[0].timestamp, std::min(stats->last_end, t[1].timestamp));
                    stats->last_end = std::max(stats->last_end, t[1].timestamp);
                    const double ticks = double(t[1].timestamp - from);
                    sum.ticks += ticks;
                    sum.passes++;
                    sum.draws += n.draws;
                    stats->all_ticks += ticks;
                }
            }
            // busy time: from the later of its start and the end of the buffer before (a buffer's start can be when it
            // was queued, behind the one before, which counted twice and summed to more than the frame took)
            if (buffer.GPUEndTime > buffer.GPUStartTime) {
                const uint64_t start = uint64_t(buffer.GPUStartTime * 1e9), end = uint64_t(buffer.GPUEndTime * 1e9);
                uint64_t last = buckets->last_end.load();
                while (end > last && !buckets->last_end.compare_exchange_weak(last, end)) {
                }
                const uint64_t busy = end - std::max(start, std::min(last, end));
                gpu->fetch_add(busy);
                buckets->ns[bucket].fetch_add(busy);
            }
            if (buffer.error) MLOG(8, "metal: command buffer failed: %s", buffer.error.localizedDescription.UTF8String);
            uint64_t seen = done->load();
            while (seen < serial && !done->compare_exchange_weak(seen, serial)) {
            }
        }];
        [cmd_ commit];
        last_ = cmd_;
        cmd_ = nil;
        committed_ = serial;
    }
    // until the GPU is past the command buffer of serial (sent first if it isn't yet), a second at most
    void WaitSerial(uint64_t serial) {
        if (serial > committed_) Commit();
        const auto start = std::chrono::steady_clock::now();
        while (!Done(serial)) {
            if (std::chrono::steady_clock::now() - start > std::chrono::seconds(1)) {
                MLOG(4, "metal: the GPU took over a second to finish a command buffer");
                return;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }

    // ---- passes: what the next draw is drawn into
    void SetTargets(const Image* color, const Image* depth, const Image* vel = nullptr) {
        id<MTLTexture> c = color ? color->tex : nil;
        want_vel_ = color && vel ? vel->tex : nil;
        want_resolve_ = color && !color->depth && color->samples > 1 ? color->resolve : nil;
        id<MTLTexture> d = depth ? depth->tex : nil;
        // clears waiting belong to the targets they were asked for: made before others are wanted
        if ((clear_color_ || clear_z_ || clear_stencil_) && (c != want_color_ || d != want_depth_)) Encoder();
        want_color_ = c;
        want_depth_ = d;
    }
    // the pass for the targets wanted, begun if there is none or it is another's (or has clears waiting)
    // overwrites: the draw to come covers the whole color target, so a pass begun for it need not read it back
    id<MTLRenderCommandEncoder> Encoder(bool overwrites = false) {
        if (enc_ && enc_color_ == want_color_ && enc_depth_ == want_depth_ && enc_vel_ == want_vel_ && !clear_color_ &&
            !clear_z_ &&
            !clear_stencil_)
            return enc_;
        EndEncoderNow();
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        if (want_color_) {
            MTLRenderPassColorAttachmentDescriptor* c = pass.colorAttachments[0];
            c.texture = want_color_;
            c.storeAction = MTLStoreActionStore;
            if (clear_color_) {
                c.loadAction = MTLLoadActionClear;
                c.clearColor = MTLClearColorMake(clear_rgba_[0], clear_rgba_[1], clear_rgba_[2], clear_rgba_[3]);
            } else {
                c.loadAction = overwrites ? MTLLoadActionDontCare : MTLLoadActionLoad;
            }
            if (want_vel_) {
                MTLRenderPassColorAttachmentDescriptor* v = pass.colorAttachments[1];
                v.texture = want_vel_;
                v.loadAction = MTLLoadActionLoad;
                v.storeAction = MTLStoreActionStore;
            }
            resolved_.erase((__bridge void*)want_color_);  // drawn again: its resolve is to be made anew
            if (want_resolve_) {
                // multisampled: resolved into its target as the pass ends (EndEncoderNow), no pass of its own
                c.resolveTexture = want_resolve_;
                c.storeAction = MTLStoreActionUnknown;
                perf_ms_passes_++;
                if (c.loadAction == MTLLoadActionLoad) perf_ms_loads_++;
            }
        }
        if (want_depth_) {
            MTLRenderPassDepthAttachmentDescriptor* d = pass.depthAttachment;
            d.texture = want_depth_;
            d.storeAction = MTLStoreActionUnknown;  // decided as the pass ends (EndEncoderNow)
            d.loadAction = clear_z_ ? MTLLoadActionClear : MTLLoadActionLoad;
            d.clearDepth = double(clear_depth_);
            MTLRenderPassStencilAttachmentDescriptor* s = pass.stencilAttachment;
            s.texture = want_depth_;
            s.storeAction = MTLStoreActionUnknown;
            s.loadAction = clear_stencil_ ? MTLLoadActionClear : MTLLoadActionLoad;
            s.clearStencil = clear_stencil_value_;
            DepthUse& u = UseOf(want_depth_);
            if (clear_z_ && clear_stencil_) {
                u.clear_streak++;
            } else {
                u.clear_streak = 0;
                if (u.dropped) u.keep = true;  // loaded what was not stored: this once is lost, never again
            }
            u.dropped = false;
        }
        pass.visibilityResultBuffer = visibility_;
        clear_color_ = clear_z_ = clear_stencil_ = false;
        if (pass_samples_) {
            const NSUInteger index = pass_next_;
            pass_next_ = (pass_next_ + 2) % kPassSamples;
            MTLRenderPassSampleBufferAttachmentDescriptor* a = pass.sampleBufferAttachments[0];
            a.sampleBuffer = pass_samples_;
            a.startOfVertexSampleIndex = index;
            a.endOfFragmentSampleIndex = index + 1;
            PassNote n;
            n.index = index;
            id<MTLTexture> first = want_color_ ? want_color_ : want_depth_;
            n.w = first ? uint32_t(first.width) : 0;
            n.h = first ? uint32_t(first.height) : 0;
            n.fmt = first ? uint32_t(first.pixelFormat) : 0;
            n.samples = first ? uint32_t(first.sampleCount) : 1;
            n.depth_only = !want_color_;
            pass_notes_.push_back(n);
        }
        enc_ = [Cmd() renderCommandEncoderWithDescriptor:pass];
        enc_color_ = want_color_;
        enc_depth_ = want_depth_;
        enc_vel_ = want_color_ ? want_vel_ : nil;
        enc_resolve_ = want_color_ ? want_resolve_ : nil;
        id<MTLTexture> first = want_color_ ? want_color_ : want_depth_;
        enc_w_ = first ? uint32_t(first.width) : 0;
        enc_h_ = first ? uint32_t(first.height) : 0;
        perf_passes_++;
        perf_pixels_ += uint64_t(enc_w_) * enc_h_;
        bound_ = Bound{};
        skip_draw_ = false;
        return enc_;
    }
    // XBE_PERF: the passes' GPU time by kind, the largest first
    void LogPassTimes(double frames) {
        MTLTimestamp cpu = 0, gpu = 0;
        [device_ sampleTimestamps:&cpu gpuTimestamp:&gpu];
        double ns_per_tick = 0;
        if (gpu > pass_gpu0_ && cpu > pass_cpu0_) ns_per_tick = double(cpu - pass_cpu0_) / double(gpu - pass_gpu0_);
        std::unordered_map<std::string, PassSum> sums;
        double all = 0;
        {
            std::lock_guard<std::mutex> g(pass_stats_->lock);
            sums.swap(pass_stats_->sums);
            all = std::exchange(pass_stats_->all_ticks, 0.0);
        }
        std::vector<std::pair<std::string, PassSum>> list(sums.begin(), sums.end());
        std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.ticks > b.second.ticks; });
        std::string line;
        for (size_t i = 0; i < list.size() && i < 16; i++) {
            const auto& [k, v] = list[i];
            char part[256];
            std::snprintf(part, sizeof(part), "%s%s %.2f ms (%.1f passes, %.0f draws)", i ? ", " : "", k.c_str(),
                          v.ticks * ns_per_tick / 1e6 / frames, v.passes / frames, v.draws / frames);
            line += part;
        }
        LOGR("metal gpu passes: %.2f ms a frame in %zu kinds (ns per tick %.3f): %s", all * ns_per_tick / 1e6 / frames,
             list.size(), ns_per_tick, line.c_str());
    }
    // the targets wanted cleared whole, as their pass begins
    void ClearTargets(bool color, const float* rgba, bool z, float depth, bool stencil, uint32_t stencil_value) {
        // made as the pass for the next draw begins, so a color clear and a depth clear are one pass
        if (color && want_color_) {
            clear_color_ = true;
            std::memcpy(clear_rgba_, rgba, sizeof(clear_rgba_));
        }
        if (z && want_depth_) {
            clear_z_ = true;
            clear_depth_ = depth;
        }
        if (stencil && want_depth_) {
            clear_stencil_ = true;
            clear_stencil_value_ = stencil_value;
        }
    }

    // ---- the shader cache: each stage's textures, samplers and MSL by its source's hash
    void LoadShaderCache() {
        shader_cache_path_ = app::CacheDir() / "metal-shaders-v1.bin";
        FILE* f = OpenFile(shader_cache_path_, "rb");
        if (!f) return;
        std::fseek(f, 0, SEEK_END);
        const long length = std::ftell(f);
        std::rewind(f);
        uint64_t magic = 0;
        if (length < 8 || length > 128 * 1024 * 1024 || std::fread(&magic, 8, 1, f) != 1 ||
            magic != kShaderCacheMagic) {
            std::fclose(f);
            return;
        }
        shader_cache_valid_ = true;
        for (;;) {
            CacheRecord r{};
            const size_t got = std::fread(&r, 1, sizeof(r), f);
            if (!got && std::feof(f)) break;
            if (got != sizeof(r) || !r.bytes || r.bytes > 8 * 1024 * 1024 || r.reserved) {
                shader_cache_valid_ = false;
                break;
            }
            std::vector<uint8_t> bytes(r.bytes);
            if (std::fread(bytes.data(), 1, bytes.size(), f) != bytes.size() ||
                Hash(bytes.data(), bytes.size()) != r.checksum) {
                shader_cache_valid_ = false;
                break;
            }
            shader_cache_[r.key] = std::move(bytes);
        }
        std::fclose(f);
        LOGR("metal: loaded %zu cached shaders", shader_cache_.size());
    }
    void SaveShader(uint64_t key, std::vector<uint8_t> bytes) {
        FILE* f = OpenFile(shader_cache_path_, shader_cache_valid_ ? "ab" : "wb");
        shader_cache_[key] = std::move(bytes);
        if (!f) return;
        bool ok = true;
        auto put = [&](uint64_t k, const std::vector<uint8_t>& b) {
            const CacheRecord r{k, Hash(b.data(), b.size()), uint32_t(b.size()), 0};
            ok = ok && std::fwrite(&r, sizeof(r), 1, f) == 1 && std::fwrite(b.data(), 1, b.size(), f) == b.size();
        };
        if (!shader_cache_valid_) {
            ok = std::fwrite(&kShaderCacheMagic, 8, 1, f) == 1;
            for (const auto& [k, b] : shader_cache_) put(k, b);
        } else {
            put(key, shader_cache_[key]);
        }
        ok = std::fclose(f) == 0 && ok;
        shader_cache_valid_ = ok;
    }
    // a stage as the cache has it: the texture count, those textures (index, kind), the sampler mask, then the MSL
    static std::vector<uint8_t> PackStage(const MslStage& msl) {
        std::vector<uint8_t> bytes;
        bytes.push_back(uint8_t(msl.textures.size()));
        for (const MslTexture& t : msl.textures) {
            bytes.push_back(t.index);
            bytes.push_back(t.kind);
        }
        AppendBytes(bytes, &msl.samplers, sizeof(msl.samplers));
        AppendBytes(bytes, msl.source.data(), msl.source.size());
        return bytes;
    }
    static bool UnpackStage(const std::vector<uint8_t>& b, MslStage& msl) {
        if (b.empty()) return false;
        const size_t n = b[0], head = 1 + n * 2 + sizeof(msl.samplers);
        if (b.size() <= head) return false;
        msl.textures.resize(n);
        for (size_t i = 0; i < n; i++) msl.textures[i] = {b[1 + i * 2], b[2 + i * 2]};
        std::memcpy(&msl.samplers, b.data() + 1 + n * 2, sizeof(msl.samplers));
        msl.source.assign(reinterpret_cast<const char*>(b.data() + head), b.size() - head);
        return true;
    }

    // ---- stages and programs
    Stage Compile(const std::string& source, const char* entry, const char* profile) {
        PerfScope timing{g_perf.compile};
        bool translated = false;
        Stage out = CompileStage(source, entry, profile, translated);
        if (translated) g_perf.shaders++;
        return out;
    }
    // any thread (the warm-up's too): translated set when the MSL was made, not read from the cache
    Stage CompileStage(const std::string& source, const char* entry, const char* profile, bool& translated) {
        Stage out;
        out.hash = SourceHash(source, entry, profile);
        if (profile[0] == 'v') out.source = source;
        const uint64_t key = out.hash ^ (kMslRevision << 40);
        bool have = false;
        {
            std::lock_guard<std::mutex> lock(shader_cache_lock_);
            if (auto it = shader_cache_.find(key); it != shader_cache_.end()) have = UnpackStage(it->second, out.msl);
        }
        if (!have) {
            translated = true;
            const auto start = std::chrono::steady_clock::now();
            std::string err;
            out.msl = MslStage{};
            if (!SourceToMsl(source, entry, profile, out.msl, err)) {
                LOGE("metal: shader %s/%s: %s", entry, profile, err.c_str());
                return out;
            }
            const double ms = SinceMs(start);
            if (ms >= 100) LOGR("metal: translating %s took %.0f ms (saved for next launch)", profile, ms);
            std::vector<uint8_t> packed = PackStage(out.msl);
            std::lock_guard<std::mutex> lock(shader_cache_lock_);
            SaveShader(key, std::move(packed));
        }
        // the driver's compile of the MSL is real work too (its own cache answers in a millisecond or two): one that
        // took its time counts for the overlay
        const auto compile_start = std::chrono::steady_clock::now();
        NSError* error = nil;
        MTLCompileOptions* options = [MTLCompileOptions new];
        options.languageVersion = MTLLanguageVersion2_3;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        // vertex shaders exact (their positions are precise, for EQUAL depth passes); pixel shaders fast, as MoltenVK's
        options.fastMathEnabled = profile[0] != 'v';
#pragma clang diagnostic pop
        id<MTLLibrary> library = [device_ newLibraryWithSource:[NSString stringWithUTF8String:out.msl.source.c_str()]
                                                       options:options
                                                         error:&error];
        if (!library) {
            LOGE("metal: MSL %s/%s: %s", entry, profile, error.localizedDescription.UTF8String);
            MLOG(4, "metal: the MSL:\n%s", out.msl.source.c_str());
            return out;
        }
        out.function = [library newFunctionWithName:[NSString stringWithUTF8String:kMslEntry]];
        if (!out.function) LOGE("metal: %s/%s has no %s", entry, profile, kMslEntry);
        if (SinceMs(compile_start) >= 10) translated = true;
        out.msl.source.clear();
        out.msl.source.shrink_to_fit();
        return out;
    }
    Stage* CachedStage(const std::string& source, const char* entry, const char* profile) {
        const uint64_t key = SourceHash(source, entry, profile);
        auto [it, added] = stages_.try_emplace(key);
        if (added) {
            // made ahead by the warm-up, else now
            std::unique_lock<std::mutex> lock(warm_.lock);
            if (auto w = warm_.stages.find(key); w != warm_.stages.end()) {
                it->second = std::move(w->second);
                warm_.stages.erase(w);
            } else {
                lock.unlock();
                it->second = Compile(source, entry, profile);
            }
        }
        return it->second.function ? &it->second : nullptr;
    }
    Program* Link(const Stage* vs, const Stage* ps) {
        if (!vs || !ps) return nullptr;
        uint64_t key = 0x51ED27;
        key = Hash(&vs->hash, sizeof(vs->hash), key);
        key = Hash(&ps->hash, sizeof(ps->hash), key);
        auto [it, added] = programs_.try_emplace(key);
        if (added) it->second = {vs, ps};
        return &it->second;
    }
    Stage* PassStage(const char* source, const char* entry) {
        std::string name = std::string(entry) + '\n' + source;
        auto it = pass_stages_.find(name);
        if (it != pass_stages_.end()) return it->second;
        Stage* s = CachedStage(source, entry, "ps_5_0");
        if (s && diag::Perf()) {
            // what the hash in 'metal gpu passes' is: the entry and the source's first words
            std::string head;
            for (const char* c = source; *c && head.size() < 90; c++)
                if (*c != '\n' && *c != '\r') head += *c;
                else if (!head.empty() && head.back() != ' ') head += ' ';
            LOGR("metal pass stage %llX: %s: %s", (unsigned long long)s->hash, entry, head.c_str());
        }
        pass_stages_.emplace(std::move(name), s);
        return s;
    }

    // ---- pipelines and state objects
    // the key a draw's pipeline is kept by (pipelines_, warm_.psos)
    static uint64_t PipelineHash(uint64_t vs, uint64_t ps, const Layout* layout, const Raster& r, bool has_color,
                                 bool has_depth, MTLPrimitiveTopologyClass topology, uint32_t samples,
                                 MTLPixelFormat format, uint32_t vel = 0) {
        struct Key {
            uint64_t vs, ps, layout;
            uint32_t blend, src, dst, src_alpha, dst_alpha, op, op_alpha, mask, color, depth, topology, samples, format;
            uint32_t vel;
        } k{};
        k.vel = has_color ? vel : 0;
        k.vs = vs;
        k.ps = ps;
        k.layout = layout ? layout->hash : 0;
        k.blend = r.blend;
        k.src = uint32_t(r.src);
        k.dst = uint32_t(r.dst);
        k.src_alpha = uint32_t(r.src_alpha);
        k.dst_alpha = uint32_t(r.dst_alpha);
        k.op = uint32_t(r.op);
        k.op_alpha = uint32_t(r.op_alpha);
        k.mask = has_color ? r.mask : 0;
        k.color = has_color;
        k.depth = has_depth;
        k.topology = uint32_t(topology);
        k.samples = samples;
        k.format = uint32_t(format);
        return Hash(&k, sizeof(k));
    }
    // any thread: what a pipeline is made from
    MTLRenderPipelineDescriptor* PipelineDescriptor(const Program& p, const Layout* layout, const Raster& r,
                                                    bool has_color, bool has_depth,
                                                    MTLPrimitiveTopologyClass topology, uint32_t samples,
                                                    MTLPixelFormat format, uint32_t vel = 0) const {
        MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = p.vs->function;
        d.fragmentFunction = p.ps ? p.ps->function : nil;
        if (!p.ps) d.rasterizationEnabled = NO;  // a stage that only writes a buffer (tessellation's capture)
        d.inputPrimitiveTopology = topology;
        d.rasterSampleCount = samples;
        if (has_color) {
            MTLRenderPipelineColorAttachmentDescriptor* c = d.colorAttachments[0];
            c.pixelFormat = format;
            c.writeMask = WriteMask(r.mask);
            c.blendingEnabled = r.blend;
            if (r.blend) {
                c.sourceRGBBlendFactor = r.src;
                c.destinationRGBBlendFactor = r.dst;
                c.sourceAlphaBlendFactor = r.src_alpha;
                c.destinationAlphaBlendFactor = r.dst_alpha;
                c.rgbBlendOperation = r.op;
                c.alphaBlendOperation = r.op_alpha;
            }
            if (vel) {
                // the velocity beside it: the pixel shader's second output, written (2) or not (1)
                MTLRenderPipelineColorAttachmentDescriptor* v = d.colorAttachments[1];
                v.pixelFormat = MTLPixelFormatRG16Float;
                v.writeMask = vel == 2 ? (MTLColorWriteMaskRed | MTLColorWriteMaskGreen) : MTLColorWriteMaskNone;
                v.blendingEnabled = NO;
            }
        }
        if (has_depth) {
            d.depthAttachmentPixelFormat = kDepthFormat;
            d.stencilAttachmentPixelFormat = kDepthFormat;
        }
        if (layout) {
            MTLVertexDescriptor* v = [MTLVertexDescriptor vertexDescriptor];
            for (int reg = 0; reg < 16; reg++) {
                if (!((layout->regs >> reg) & 1)) continue;
                const Layout::Element& e = layout->e[reg];
                const uint32_t buffer = kMslVertexBuffer + e.slot;
                v.attributes[reg].format = e.format;
                v.attributes[reg].offset = e.offset;
                v.attributes[reg].bufferIndex = buffer;
                if (e.stride) {
                    // with dynamic strides set as the stream is bound (BindVertexBuffer)
                    if (@available(macOS 14.0, *))
                        v.layouts[buffer].stride = dyn_stride_ ? MTLBufferLayoutStrideDynamic : e.stride;
                    else
                        v.layouts[buffer].stride = e.stride;
                    v.layouts[buffer].stepFunction = MTLVertexStepFunctionPerVertex;
                } else {
                    // a stream with no stride reads the same vertex for all
                    v.layouts[buffer].stride = (e.offset + Attrib(0).bytes + 31) & ~3u;
                    v.layouts[buffer].stepFunction = MTLVertexStepFunctionConstant;
                    v.layouts[buffer].stepRate = 0;
                }
            }
            d.vertexDescriptor = v;
        }
        return d;
    }
    // made: set when the pipeline was made or taken from the warm-up now, not found made (a draw records it then)
    id<MTLRenderPipelineState> Pipeline(const Program& p, const Layout* layout, const Raster& r, bool has_color,
                                        bool has_depth, MTLPrimitiveTopologyClass topology, bool* made = nullptr) {
        // the targets wanted (SetTargets) say how many samples a pixel has
        const uint32_t samples =
            uint32_t(want_color_ ? want_color_.sampleCount : want_depth_ ? want_depth_.sampleCount : 1);
        // the colour target's format: the frame's, or a motion pass's velocity (RG16F)
        const MTLPixelFormat format = want_color_ ? want_color_.pixelFormat : kColorFormat;
        const uint32_t vel = want_vel_ ? (want_vel_write_ ? 2u : 1u) : 0u;
        const uint64_t key = PipelineHash(p.vs->hash, p.ps ? p.ps->hash : 0, layout, r, has_color, has_depth, topology,
                                          samples, format, vel);
        auto [it, added] = pipelines_.try_emplace(key, nil);
        if (!added) return it->second;
        if (made) *made = true;
        {
            std::lock_guard<std::mutex> lock(warm_.lock);
            if (auto w = warm_.psos.find(key); w != warm_.psos.end()) {
                it->second = w->second;
                warm_.psos.erase(w);
                return it->second;
            }
        }
        PerfScope timing{g_perf.compile};
        g_perf.psos++;
        MTLRenderPipelineDescriptor* d =
            PipelineDescriptor(p, layout, r, has_color, has_depth, topology, samples, format, vel);
        NSError* error = nil;
        id<MTLRenderPipelineState> pso = [device_ newRenderPipelineStateWithDescriptor:d error:&error];
        if (!pso) MLOG(16, "metal: pipeline: %s", error.localizedDescription.UTF8String);
        it->second = pso;
        return pso;
    }
    id<MTLDepthStencilState> DepthState(const Raster& r) {
        struct Key {
            uint32_t zen, zwrite, zfunc, sten, sfunc, smask, swmask, sfail, szfail, spass;
        } k{};
        k.zen = r.zen;
        k.zwrite = r.zen && r.zwrite;
        k.zfunc = r.zen ? uint32_t(r.zfunc) : uint32_t(MTLCompareFunctionAlways);
        k.sten = r.sten;
        if (r.sten) {
            k.sfunc = uint32_t(r.sfunc);
            k.smask = r.smask;
            k.swmask = r.swmask;
            k.sfail = uint32_t(r.sfail);
            k.szfail = uint32_t(r.szfail);
            k.spass = uint32_t(r.spass);
        }
        const uint64_t key = Hash(&k, sizeof(k));
        auto [it, added] = depth_states_.try_emplace(key, nil);
        if (!added) return it->second;
        MTLDepthStencilDescriptor* d = [MTLDepthStencilDescriptor new];
        d.depthCompareFunction = MTLCompareFunction(k.zfunc);
        d.depthWriteEnabled = k.zwrite != 0;
        if (r.sten) {
            MTLStencilDescriptor* s = [MTLStencilDescriptor new];
            s.stencilCompareFunction = r.sfunc;
            s.stencilFailureOperation = r.sfail;
            s.depthFailureOperation = r.szfail;
            s.depthStencilPassOperation = r.spass;
            s.readMask = r.smask;
            s.writeMask = r.swmask;
            d.frontFaceStencil = s;
            d.backFaceStencil = s;
        }
        it->second = [device_ newDepthStencilStateWithDescriptor:d];
        return it->second;
    }

    // ---- the pass's state, set only when it differs from what is set
    void SetPipeline(id<MTLRenderPipelineState> pso) {
        if (bound_.valid && bound_.pso == pso) return;
        [enc_ setRenderPipelineState:pso];
        bound_.pso = pso;
    }
    void SetViewport(const Viewport& v) {
        if (bound_.valid && !std::memcmp(&bound_.viewport, &v, sizeof(v))) return;
        const MTLViewport mv{double(v.x), double(v.y), double(v.w), double(v.h), 0.0, 1.0};
        [enc_ setViewport:mv];
        bound_.viewport = v;
    }
    // the scissor, inside the target; nothing is drawn while it is empty
    void SetScissor(const Rect& wanted) {
        Rect r{std::clamp(wanted.left, 0, int32_t(enc_w_)), std::clamp(wanted.top, 0, int32_t(enc_h_)),
               std::clamp(wanted.right, 0, int32_t(enc_w_)), std::clamp(wanted.bottom, 0, int32_t(enc_h_))};
        skip_draw_ = Empty(r);
        if (skip_draw_) return;
        if (bound_.valid && !std::memcmp(&bound_.scissor, &r, sizeof(r))) return;
        [enc_ setScissorRect:MTLScissorRect{NSUInteger(r.left), NSUInteger(r.top), NSUInteger(r.right - r.left),
                                            NSUInteger(r.bottom - r.top)}];
        bound_.scissor = r;
    }
    // the raster state a pipeline doesn't hold: depth and stencil, culling, winding, fill, bias, blend colour
    void ApplyRaster(const Raster& r, uint32_t stencil_ref, const float* blend) {
        id<MTLDepthStencilState> ds = DepthState(r);
        if (!bound_.valid || bound_.depth_state != ds) {
            [enc_ setDepthStencilState:ds];
            bound_.depth_state = ds;
        }
        if (r.sten && (!bound_.valid || bound_.stencil_ref != stencil_ref)) {
            [enc_ setStencilReferenceValue:stencil_ref];
            bound_.stencil_ref = stencil_ref;
        }
        if (!bound_.valid || bound_.cull != r.cull) {
            [enc_ setCullMode:r.cull ? MTLCullModeBack : MTLCullModeNone];
            bound_.cull = r.cull;
        }
        if (!bound_.valid || bound_.front != r.front) {
            [enc_ setFrontFacingWinding:r.front];
            bound_.front = r.front;
        }
        if (!bound_.valid || bound_.wire != r.wire) {
            [enc_ setTriangleFillMode:r.wire ? MTLTriangleFillModeLines : MTLTriangleFillModeFill];
            bound_.wire = r.wire;
        }
        if (!bound_.valid || bound_.zslope != r.zslope || bound_.zbias != r.zbias) {
            [enc_ setDepthBias:r.zbias slopeScale:r.zslope clamp:0];
            bound_.zslope = r.zslope;
            bound_.zbias = r.zbias;
        }
        if (r.blend && blend &&
            (!bound_.valid || std::memcmp(bound_.blend_color, blend, sizeof(bound_.blend_color)))) {
            [enc_ setBlendColorRed:blend[0] green:blend[1] blue:blend[2] alpha:blend[3]];
            std::memcpy(bound_.blend_color, blend, sizeof(bound_.blend_color));
        }
    }
    void BindConstants(uint32_t binding, id<MTLBuffer> buffer, uint32_t offset) {
        auto& c = bound_.cb[binding];
        if (bound_.valid && c.buffer == buffer && c.offset == offset) return;
        [enc_ setVertexBuffer:buffer offset:offset atIndex:binding];
        [enc_ setFragmentBuffer:buffer offset:offset atIndex:binding];
        c.buffer = buffer;
        c.offset = offset;
    }
    // a pipeline's layout leaves a stream's stride out with dynamic strides (PipelineDescriptor): set here
    void BindVertexBuffer(uint32_t slot, id<MTLBuffer> buffer, uint32_t offset, uint32_t stride) {
        auto& v = bound_.vb[slot];
        const uint32_t dynamic = dyn_stride_ && stride ? stride : 0;
        if (bound_.valid && v.buffer == buffer && v.offset == offset && v.stride == dynamic) return;
        if (@available(macOS 14.0, *)) {
            if (dynamic)
                [enc_ setVertexBuffer:buffer offset:offset attributeStride:dynamic atIndex:kMslVertexBuffer + slot];
            else
                [enc_ setVertexBuffer:buffer offset:offset atIndex:kMslVertexBuffer + slot];
        } else {
            [enc_ setVertexBuffer:buffer offset:offset atIndex:kMslVertexBuffer + slot];
        }
        v.buffer = buffer;
        v.offset = offset;
        v.stride = dynamic;
    }
    // a layout's key: each register's format, stream and offset, and its stream's stride unless strides are dynamic
    // (then only whether it has one: a stream without reads one vertex for all, a step function the pipeline keeps)
    void HashLayout(Layout& layout) const {
        uint32_t words[16 * 4]{};
        for (int r = 0; r < 16; r++) {
            if (!((layout.regs >> r) & 1)) continue;
            const Layout::Element& e = layout.e[r];
            words[r * 4] = uint32_t(e.format);
            words[r * 4 + 1] = dyn_stride_ ? uint32_t(e.stride != 0) : e.stride;
            words[r * 4 + 2] = e.offset;
            words[r * 4 + 3] = e.slot;
        }
        layout.hash = Hash(words, sizeof(words), layout.regs);
    }
    // a draw's pixel stage recorded for the warm-up (not a point sprite's: the Vulkan renderer has no such key)
    void RecordPixel(const Stage* stage, const PixelKey& pk) {
        if (!stage || (pk.proj & kProjPointSprite)) return;
        record_.Add(shader_record::kPixel, &pk, sizeof(pk));
        record_ids_[stage] = shader_record::Id(shader_record::kPixel, &pk, sizeof(pk));
    }
    // the state is as set: what is drawn next sets only what differs
    void Validate() { bound_.valid = true; }

    // does the texture suit what the shader's argument is
    static bool Fits(const View& v, uint8_t kind) {
        if (!v.tex) return false;
        switch (kind) {
            case kMslTexture2D: return v.kind == kView2D || v.kind == kViewDepth;
            case kMslTexture3D: return v.kind == kView3D;
            case kMslTextureCube: return v.kind == kViewCube;
            case kMslDepth2D: return v.kind == kViewDepth;
            case kMslTexture2DUint: return v.kind == kViewStencil;
            default: return false;
        }
    }
    // the textures and samplers a program's stages read, from views (t0 up) and samplers (s0 up)
    void BindViews(const Program& p, const View* views, size_t view_count, id<MTLSamplerState> const* samplers,
                   size_t sampler_count) {
        for (int stage = 0; stage < 2; stage++) {
            const MslStage& msl = (stage ? p.ps : p.vs)->msl;
            for (const MslTexture& t : msl.textures) {
                View v = t.index < view_count ? views[t.index] : View{};
                id<MTLTexture> tex = Fits(v, t.kind) ? v.tex : dummy_[t.kind];
                if (bound_.valid && bound_.tex[stage][t.index] == tex) continue;
                if (v.kind == kViewDepth || v.kind == kViewStencil) MarkDepthRead(v.tex);
                if (stage) [enc_ setFragmentTexture:tex atIndex:t.index];
                else [enc_ setVertexTexture:tex atIndex:t.index];
                bound_.tex[stage][t.index] = tex;
            }
            for (int s = 0; s < kSlots; s++) {
                if (!((msl.samplers >> s) & 1)) continue;
                id<MTLSamplerState> smp = s < int(sampler_count) && samplers[s] ? samplers[s] : copy_sampler_;
                if (bound_.valid && bound_.smp[stage][s] == smp) continue;
                if (stage) [enc_ setFragmentSamplerState:smp atIndex:s];
                else [enc_ setVertexSamplerState:smp atIndex:s];
                bound_.smp[stage][s] = smp;
            }
        }
    }

    // ---- buffers
    // room for bytes more in one store: grown or started over now if it hasn't, so the Puts that follow (a draw's
    // streams) land in the same store; one started over between them leaves those before behind
    void Reserve(Ring& r, uint32_t bytes) {
        if (bytes > r.capacity / 4 || !r.capacity) {
            const uint32_t wanted = std::max(r.least, std::bit_ceil(bytes * 4));
            if (wanted > r.capacity) {
                NewStore(r, wanted);
                return;
            }
        }
        if (uint64_t(r.next) + bytes > r.capacity) NewStore(r, r.capacity);
    }
    // a new store of capacity bytes, written from its start: the old one kept for when the GPU is past it
    void NewStore(Ring& r, uint32_t capacity) {
        r.generation++;
        r.next = 0;
        if (r.buffer) {
            if (capacity == r.capacity) r.spare.push_back({r.buffer, UseSerial()});
            r.buffer = nil;
            r.mapped = nullptr;
        }
        if (capacity != r.capacity) {
            r.spare.clear();
            r.capacity = capacity;
        }
        // many kept: the GPU frames behind, wait for the oldest
        if (r.spare.size() >= kRingStores) {
            WaitSerial(r.spare.front().serial);
            if (!Done(r.spare.front().serial)) MLOG(4, "metal: a ring's store still in use after a second");
        }
        if (!r.spare.empty() && Done(r.spare.front().serial)) {
            r.buffer = r.spare.front().buffer;
            r.spare.pop_front();
        } else {
            r.buffer = [device_ newBufferWithLength:capacity
                                            options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
        }
        r.mapped = r.buffer ? static_cast<uint8_t*>(r.buffer.contents) : nullptr;
        if (!r.mapped) MLOG(4, "metal: a %u byte buffer could not be made", capacity);
    }
    bool Put(Ring& r, const void* data, uint32_t bytes, uint32_t align, uint32_t& offset) {
        if (bytes > r.capacity / 4 || !r.capacity) {
            const uint32_t wanted = std::max(r.least, std::bit_ceil(bytes * 4));
            if (wanted > r.capacity) NewStore(r, wanted);
        }
        uint32_t at = (r.next + align - 1) / align * align;
        if (uint64_t(at) + bytes > r.capacity) {
            NewStore(r, r.capacity);
            at = 0;
        }
        if (!r.mapped) return false;
        std::memcpy(r.mapped + at, data, bytes);
        offset = at;
        r.next = at + bytes;
        r.frame_bytes += bytes;
        g_perf.upload += bytes;
        return true;
    }
    // bytes of the ring left for the GPU to write, not written now
    bool Allocate(Ring& r, uint32_t bytes, uint32_t align, uint32_t& offset) {
        if (bytes > r.capacity / 4 || !r.capacity) {
            const uint32_t wanted = std::max(r.least, std::bit_ceil(bytes * 4));
            if (wanted > r.capacity) NewStore(r, wanted);
        }
        uint32_t at = (r.next + align - 1) / align * align;
        if (uint64_t(at) + bytes > r.capacity) {
            NewStore(r, r.capacity);
            at = 0;
        }
        if (!r.buffer) return false;
        offset = at;
        r.next = at + bytes;
        return true;
    }
    // a constant block's bytes in the uniform ring: the store it went to, where, and its generation
    bool PutConstants(const void* data, uint32_t size, id<MTLBuffer> __strong& buffer, uint32_t& offset, uint64_t& generation) {
        if (!Put(uniforms_, data, size, kUniformAlign, offset)) return false;
        buffer = uniforms_.buffer;
        generation = uniforms_.generation;
        return true;
    }
    // a constant block at binding, put and bound now (a pass's)
    bool Constants(uint32_t binding, const void* data, uint32_t size) {
        id<MTLBuffer> buffer = nil;
        uint32_t offset = 0;
        uint64_t generation = 0;
        if (!PutConstants(data, size, buffer, offset, generation)) return false;
        BindConstants(binding, buffer, offset);
        return true;
    }

    // ---- textures
    id<MTLTexture> NewTexture(MTLTextureType type, MTLPixelFormat format, uint32_t w, uint32_t h, uint32_t depth,
                              uint32_t levels, MTLTextureUsage usage, MTLStorageMode storage, uint32_t samples = 1) {
        MTLTextureDescriptor* d = [MTLTextureDescriptor new];
        d.textureType = samples > 1 ? MTLTextureType2DMultisample : type;
        d.sampleCount = samples;
        d.pixelFormat = format;
        d.width = w;
        d.height = h;
        d.depth = type == MTLTextureType3D ? depth : 1;
        d.mipmapLevelCount = std::max(levels, 1u);
        d.usage = usage;
        d.storageMode = storage;
        return [device_ newTextureWithDescriptor:d];
    }
    // a colour texture of the pixels given (BGRA8, R32F: bytes a texel), shared storage written directly
    bool ColorTexture(Image& im, MTLPixelFormat format, uint32_t bytes, const void* pixels = nullptr,
                      uint32_t row = 0) {
        im.tex = NewTexture(MTLTextureType2D, format, im.w, im.h, 1, 1, MTLTextureUsageShaderRead,
                            MTLStorageModeShared);
        im.kind = kView2D;
        if (!im.tex) return false;
        if (pixels)
            [im.tex replaceRegion:MTLRegionMake2D(0, 0, im.w, im.h)
                      mipmapLevel:0
                        withBytes:pixels
                      bytesPerRow:row ? row : im.w * bytes];
        return true;
    }
    View GetField(ShadingField (*read)()) {
        if (!read) return {};
        const auto data = read();
        if (!data.data || !data.w || !data.h) return {};
        auto& field = fields_[read];
        if (!field.tex || field.w != data.w || field.h != data.h || field.epoch != data.version) {
            // a new texture: the draws before it in this command buffer still read the old one
            field = Image{};
            field.w = data.w;
            field.h = data.h;
            ColorTexture(field, MTLPixelFormatR32Float, 4, data.data);
            field.epoch = data.version;
        }
        return field.view();
    }
    uint32_t RenderSize(float size) const {
        return uint32_t(std::clamp(std::lround(size), 1L, long(max_texture_)));
    }
    // a new target cleared, as nothing in it is defined
    void ClearNew(const Image& im) {
        EndEncoder();
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        if (im.depth) {
            pass.depthAttachment.texture = im.tex;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.clearDepth = 1.0;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.stencilAttachment.texture = im.tex;
            pass.stencilAttachment.loadAction = MTLLoadActionClear;
            pass.stencilAttachment.clearStencil = 0;
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
        } else {
            pass.colorAttachments[0].texture = im.tex;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        }
        [[Cmd() renderCommandEncoderWithDescriptor:pass] endEncoding];
    }
    bool CreateTargetImage(Image& im) {
        im.kind = kView2D;
        // a multisampled target is only drawn into and resolved (ResolveTexture), never sampled
        im.tex = im.samples > 1
                     ? NewTexture(MTLTextureType2D, im.depth ? kDepthFormat : kColorFormat, im.w, im.h, 1, 1,
                                  MTLTextureUsageRenderTarget, MTLStorageModePrivate, im.samples)
                     : NewTexture(MTLTextureType2D, im.depth ? kDepthFormat : kColorFormat, im.w, im.h, 1, 1,
                                  MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
                                      (im.depth ? MTLTextureUsagePixelFormatView : 0),
                                  MTLStorageModePrivate);
        if (!im.tex) {
            MLOG(4, "metal: a %ux%u target could not be made", im.w, im.h);
            return false;
        }
        ClearNew(im);
        return true;
    }
    // source's from into destination's to: a copy where the rectangles are one size, else a draw (colour) with the
    // filter given
    void CopyRegion(const Image& source, const Rect& from, const Image& destination, const Rect& to) {
        if (source.depth) MarkDepthRead(source.tex);
        EndEncoder();
        resolved_.erase((__bridge void*)destination.tex);
        id<MTLBlitCommandEncoder> blit = [Cmd() blitCommandEncoder];
        [blit copyFromTexture:source.tex
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(NSUInteger(from.left), NSUInteger(from.top), 0)
                   sourceSize:MTLSizeMake(NSUInteger(from.right - from.left), NSUInteger(from.bottom - from.top), 1)
                    toTexture:destination.tex
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(NSUInteger(to.left), NSUInteger(to.top), 0)];
        [blit endEncoding];
    }
    // the whole of a texture of the same size and format
    void CopyWhole(const Image& source, const Image& destination) {
        if (source.depth) MarkDepthRead(source.tex);
        EndEncoder();
        resolved_.erase((__bridge void*)destination.tex);
        id<MTLBlitCommandEncoder> blit = [Cmd() blitCommandEncoder];
        [blit copyFromTexture:source.tex toTexture:destination.tex];
        [blit endEncoding];
    }
    Image* SnapshotResource(Image& source) {
        auto& copy = feedback_[ResourceKey(source.data, source.depth) | (uint64_t(source.samples) << 40)];
        if (!copy.tex || copy.w != source.w || copy.h != source.h || copy.samples != source.samples) {
            copy = Image{};
            copy.w = source.w;
            copy.h = source.h;
            copy.depth = source.depth;
            copy.data = source.data;
            copy.guest = source.guest;
            copy.samples = source.samples;
            if (!CreateTargetImage(copy)) return nullptr;
        }
        copy.boost = source.boost;
        CopyWhole(source, copy);
        return &copy;
    }
    // a depth image's stencil, as a texture reads it: a view of the depth image
    View StencilView(Image& depth) {
        if (!depth.depth || !depth.tex) return {};
        if (!depth.stencil) depth.stencil = [depth.tex newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
        return {depth.stencil, kViewStencil};
    }
    Image* DepthBytes(Image& source, uint32_t format, Image* furred = nullptr) {
        const uint64_t key = uint64_t(source.data) << 32 | format;
        auto& out = depth_bytes_[key];
        if (!out.tex || out.w != source.w || out.h != source.h) {
            out = Image{};
            out.w = source.w;
            out.h = source.h;
            out.guest = source.guest;
            if (!CreateTargetImage(out)) return nullptr;
        }
        if (!Resolve(source)) return nullptr;
        Image* sampled = SnapshotResource(source);
        if (!sampled) return nullptr;
        if (furred && !Resolve(*furred)) furred = nullptr;
        float constants[12]{};
        DepthByteOrder(format, constants);
        constants[7] = g_outlines.load(std::memory_order_relaxed) ? 1.0f : 0.0f;  // the marks left out
        if (furred) {
            constants[4] = 1;
            constants[5] = float(furred->w) / source.w;
            constants[6] = float(source.w) / source.guest.w;
        }
        const Viewport viewport{0, 0, float(out.w), float(out.h)};
        const View stencil = StencilView(*sampled);
        if (cap_) std::fprintf(cap_, "%04u depth bytes %08X format %X\n", cap_i_++, source.data, format);
        const bool made = FullScreenPass(kDepthBytesGlsl, "psmain", out, viewport,
                                         {sampled->view(), stencil, furred ? furred->view() : View{}}, constants);
        if (made && cap_) {
            char name[48];
            std::snprintf(name, sizeof(name), "%04u_zbytes_%08X_%X", cap_i_ - 1, source.data, format);
            CapSaveImage(out, name);
        }
        return made ? &out : nullptr;
    }
    // Smooth depth of field (vulkan.cpp's SmoothDepthOfField, kSmoothDofGlsl): the title's composite (NoteDepthOfField's
    // table) drawn over the frame as a lens blur at half size in its place; false when it can't be, the draw goes on
    bool SmoothDepthOfField(const State& s, Image& rt) {
        TextureDesc d;
        if (rt.depth || !s.textures[0] || !Describe(s.textures[0], d)) return false;
        auto zit = targets_.find(ResourceKey(d.data, true));
        if (zit == targets_.end() || zit->second.guest.w != d.width || zit->second.guest.h != d.height) return false;
        Image& z = zit->second;
        if (z.w != rt.w || z.h != rt.h) return false;
        const ShadingField table = FocusField();
        if (!table.data || table.w < 2) return false;
        const uint32_t hw = (rt.w + 1) / 2, hh = (rt.h + 1) / 2;
        for (Image& im : dof_)
            if (!MfxTarget(im, MTLPixelFormatRGBA16Float, hw, hh)) return false;
        const View field = GetField(&FocusField);
        Image* frame = Snapshot(rt);
        Image* depth = Snapshot(z);
        if (!field.tex || !frame || !depth) return false;
        NoteSmoothDepthOfField();  // super fur's haze by the lens blur's (HazeField)
        // fur marked the frame's alpha this frame: it lends its depth to its edge
        const bool furred = rt.fur_frame == frame_;
        const float k = float(rt.h) / float(std::max<uint32_t>(rt.guest.h, 1));  // host pixels per console pixel
        const float most = std::min(DofRadius() * k * 0.5f, 16.0f);               // half size pixels
        const float p[12] = {1.0f / rt.w, 1.0f / rt.h, float(rt.w), float(rt.h),
                             1.0f / hw,   1.0f / hh,   float(hw),   float(hh),
                             most,        DofFocus(table), furred ? 1.0f : 0.0f, std::max(k, 1.0f)};
        if (cap_) std::fprintf(cap_, "%04u smooth depth of field over %08X by %08X\n", cap_i_++, rt.data, z.data);
        const Viewport half{0, 0, float(hw), float(hh)};
        bool ok = FullScreenPass(kSmoothDofGlsl, "down", dof_[0], half, {depth->view(), frame->view(), field}, p) &&
                  FullScreenPass(kSmoothDofGlsl, "nearh", dof_[1], half, {dof_[0].view()}, p) &&
                  FullScreenPass(kSmoothDofGlsl, "nearv", dof_[2], half, {dof_[1].view()}, p) &&
                  FullScreenPass(kSmoothDofGlsl, "gather", dof_[3], half, {dof_[0].view(), dof_[2].view()}, p) &&
                  FullScreenPass(kSmoothDofGlsl, "apply", rt, {0, 0, float(rt.w), float(rt.h)},
                                 {frame->view(), dof_[3].view(), depth->view(), field}, p);
        if (ok) MarkWritten(rt);
        return ok;
    }
    // a full-screen triangle of ps into destination's viewport (a colour image, or a depth one for a pass that
    // writes depth), views at t0 up, the pass constants at b1 and b0
    bool Pass(Stage* ps, Image& destination, const Viewport& viewport, std::initializer_list<View> views,
              const void* b0 = nullptr, uint32_t b0_size = 0, const float* b1 = nullptr, const Raster* state = nullptr,
              uint32_t stencil_ref = 0) {
        if (!ps) return false;
        Program* p = Link(blit_vs_, ps);
        if (!p) return false;
        const Raster neutral;
        const Raster& raster = state ? *state : neutral;
        if (destination.depth) SetTargets(nullptr, &destination);
        else SetTargets(&destination, nullptr);
        // a plain full-target pass writes every pixel of a color target: nothing to load first
        Encoder(!state && !destination.depth && viewport.x <= 0 && viewport.y <= 0 &&
                viewport.w >= float(destination.w) && viewport.h >= float(destination.h));
        if (pass_samples_) NotePassDraw(1, ps->hash);  // 1: a full-screen pass (its program told in 'metal pass stage')
        id<MTLRenderPipelineState> pso = Pipeline(*p, nullptr, raster, !destination.depth, destination.depth,
                                                  MTLPrimitiveTopologyClassTriangle);
        if (!pso) return false;
        SetPipeline(pso);
        ApplyRaster(raster, stencil_ref, nullptr);
        SetViewport(viewport);
        SetScissor({0, 0, int32_t(destination.w), int32_t(destination.h)});
        if (b0 && !Constants(0, b0, b0_size)) return false;
        if (b1 && !Constants(1, b1, sizeof(float) * kPassConstantFloats)) return false;
        id<MTLSamplerState> const samplers[] = {blit_sampler_, copy_sampler_};
        BindViews(*p, views.begin(), views.size(), samplers, 2);
        Validate();
        [enc_ drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        return true;
    }
    bool FullScreenPass(const char* source, const char* entry, Image& destination, const Viewport& viewport,
                        std::initializer_list<View> views, std::span<const float> constants) {
        float padded[kPassConstantFloats]{};
        if (constants.size() > kPassConstantFloats) return false;
        std::copy(constants.begin(), constants.end(), padded);
        return Pass(PassStage(source, entry), destination, viewport, views, nullptr, 0, padded);
    }
    // source's from into destination's to, scaled with sampler's filter: a copy, or a draw where the sizes differ
    bool BlitColor(const Image& source, const Rect& from, Image& destination, const Rect& to,
                   id<MTLSamplerState> sampler) {
        if (source.samples > 1) return false;
        if (source.samples == destination.samples && from.right - from.left == to.right - to.left &&
            from.bottom - from.top == to.bottom - to.top) {
            CopyRegion(source, from, destination, to);
            return true;
        }
        const float uv[] = {float(from.left) / source.w, float(from.top) / source.h,
                            float(from.right - from.left) / source.w, float(from.bottom - from.top) / source.h};
        const Viewport vp{float(to.left), float(to.top), float(to.right - to.left), float(to.bottom - to.top)};
        if (!copy_ps_) return false;
        id<MTLSamplerState> const samplers[] = {sampler};
        Program* p = Link(blit_vs_, copy_ps_);
        if (!p) return false;
        SetTargets(&destination, nullptr);
        Encoder();
        if (pass_samples_) NotePassDraw(2, copy_ps_->hash);  // 2: a blit
        const Raster neutral;
        id<MTLRenderPipelineState> pso = Pipeline(*p, nullptr, neutral, true, false, MTLPrimitiveTopologyClassTriangle);
        if (!pso) return false;
        SetPipeline(pso);
        ApplyRaster(neutral, 0, nullptr);
        SetViewport(vp);
        SetScissor({0, 0, int32_t(destination.w), int32_t(destination.h)});
        if (!Constants(0, uv, sizeof(uv))) return false;
        const View view = source.view();
        BindViews(*p, &view, 1, samplers, 1);
        Validate();
        [enc_ drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        return true;
    }
    // source's depth and stencil into destination: a copy where they are one size, else drawn (the stencil a bit a
    // pass)
    bool PreserveDepth(Image& source, Image& destination) {
        if (cap_) std::fprintf(cap_, "%04u depth copy %08X to %08X\n", cap_i_++, source.data, destination.data);
        if (source.samples > 1 && destination.samples == 1) return ResolveTexture(source, destination);
        if (source.samples == destination.samples && source.w == destination.w && source.h == destination.h) {
            CopyWhole(source, destination);
            return true;
        }
        if (source.samples != 1 || !copy_depth_ps_) return false;
        Image* sampled = SnapshotResource(source);
        if (!sampled) return false;
        const View stencil = StencilView(*sampled);
        const View views[] = {sampled->view(), stencil};
        SetTargets(nullptr, &destination);
        const float no_color[4] = {};
        ClearTargets(false, no_color, true, 1.0f, true, 0);
        const Viewport viewport{0, 0, float(destination.w), float(destination.h)};
        Raster depth_state;
        depth_state.mask = 0;
        depth_state.zen = true;
        depth_state.zwrite = true;
        depth_state.swmask = 0;
        if (!Pass(copy_depth_ps_, destination, viewport, {views[0], views[1]}, nullptr, 0, nullptr, &depth_state))
            return false;
        if (copy_stencil_ps_) {
            for (uint32_t i = 0; i < 8; ++i) {
                Raster bit;
                bit.mask = 0;
                bit.sten = true;
                bit.sfunc = MTLCompareFunctionAlways;
                bit.spass = MTLStencilOperationReplace;
                bit.swmask = 1u << i;
                const uint32_t constants[4] = {1u << i};
                if (!Pass(copy_stencil_ps_, destination, viewport, {views[0], views[1]}, constants, sizeof(constants),
                          nullptr, &bit, 255))
                    break;
            }
        }
        return true;
    }
    Viewport PictureViewport() const {
        const float aspect = app::FrameAspect();
        const float width = std::min(float(ww_), wh_ * aspect);
        const float height = width / aspect;
        return {(ww_ - width) / 2, (wh_ - height) / 2, width, height};
    }
    bool SmaaLookup(Image& image, MTLPixelFormat format, uint32_t bytes, uint32_t width, uint32_t height,
                    const uint8_t* pixels) {
        if (image.tex) return true;
        image.w = width;
        image.h = height;
        return ColorTexture(image, format, bytes, pixels, width * bytes);
    }
    // what Targets asks of a backend, beside the images' own making and copying
    static bool HasTexture(const Image& image) { return image.tex != nil; }
    bool BlitWhole(const Image& source, Image& destination, bool linear) {
        return BlitColor(source, WholeImage(source), destination, WholeImage(destination),
                         linear ? blit_sampler_ : copy_sampler_);
    }
    void ResolveColor(const Image& source, Image& destination) { ResolveTexture(source, destination); }
    // a multisampled image's samples into the single sampled one of its size: an empty pass that loads the samples and
    // stores them as they were and resolved (depth and stencil take the first sample)
    bool ResolveTexture(const Image& source, Image& destination) {
        if (!source.tex || !destination.tex || source.samples < 2 || destination.samples != 1 ||
            source.w != destination.w || source.h != destination.h || source.depth != destination.depth)
            return false;
        if (source.depth) MarkDepthRead(source.tex);
        EndEncoder();
        if (!source.depth) {
            const auto r = resolved_.find((__bridge void*)source.tex);
            if (r != resolved_.end() && r->second.into == destination.tex) {
                perf_resolves_folded_++;
                return true;
            }
            perf_resolves_alone_++;
        }
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        if (source.depth) {
            MTLRenderPassDepthAttachmentDescriptor* d = pass.depthAttachment;
            d.texture = source.tex;
            d.resolveTexture = destination.tex;
            d.loadAction = MTLLoadActionLoad;
            d.storeAction = MTLStoreActionStoreAndMultisampleResolve;
            d.depthResolveFilter = MTLMultisampleDepthResolveFilterSample0;
            MTLRenderPassStencilAttachmentDescriptor* s = pass.stencilAttachment;
            s.texture = source.tex;
            s.resolveTexture = destination.tex;
            s.loadAction = MTLLoadActionLoad;
            s.storeAction = MTLStoreActionStoreAndMultisampleResolve;
            s.stencilResolveFilter = MTLMultisampleStencilResolveFilterSample0;
        } else {
            MTLRenderPassColorAttachmentDescriptor* c = pass.colorAttachments[0];
            c.texture = source.tex;
            c.resolveTexture = destination.tex;
            c.loadAction = MTLLoadActionLoad;
            c.storeAction = MTLStoreActionStoreAndMultisampleResolve;
        }
        [[Cmd() renderCommandEncoderWithDescriptor:pass] endEncoding];
        perf_passes_++;
        return true;
    }
    bool CopyPixels(const Image& source, GuestRect source_rect, Image& destination, GuestRect destination_rect) {
        const auto from = RenderRect(source, source_rect);
        const auto to = RenderRect(destination, destination_rect);
        if (Empty(from) || Empty(to)) return false;
        return BlitColor(source, from, destination, to, copy_sampler_);
    }
    void BeforeResize() {}
    // what DrawSteps asks of a backend: a draw's vertex constants, put and bound now (a fur shell's)
    bool VertexConstants(const void* data, size_t size) {
        last_vsc_valid_ = false;
        if (!PutConstants(data, uint32_t(size), vc_buffer_, vc_offset_, vc_generation_)) return false;
        BindConstants(0, vc_buffer_, vc_offset_);
        return true;
    }
    // what PostEffects asks of a backend, beside FullScreenPass
    static Viewport ViewportOf(uint32_t width, uint32_t height) { return {0, 0, float(width), float(height)}; }
    static std::pair<float, float> ViewportSize(const Viewport& viewport) { return {viewport.w, viewport.h}; }
    static View In(const Image& image) { return image.view(); }
    View StencilIn(Image& image) { return StencilView(image); }
    bool SmaaLookups(View& area, View& search) {
        if (!SmaaLookup(smaa_area_, MTLPixelFormatRG8Unorm, 2, kSmaaAreaW, kSmaaAreaH, kSmaaArea) ||
            !SmaaLookup(smaa_search_, MTLPixelFormatR8Unorm, 1, kSmaaSearchW, kSmaaSearchH, kSmaaSearch))
            return false;
        area = smaa_area_.view();
        search = smaa_search_.view();
        return true;
    }
    void ClearColor(Image& image) {
        SetTargets(&image, nullptr);
        const float zero[4] = {};
        ClearTargets(true, zero, false, 0, false, 0);
    }
    Image* StencilSnapshot(Image& depth) { return Snapshot(depth); }
    static const char* OutlineSource() { return kOutlineGlsl; }
    // HDR's highlights: the 3D picture copied as the 2D comes to draw over it
    bool HdrHighlights() const { return hdr_on_ && app::Get().hdr_highlights > 0; }
    void KeepHdrWorld(Image& target) {
        if (!HdrHighlights() || target.depth || !Resolve(target) || !target.tex ||
            target.tex.pixelFormat != kColorFormat ||
            !MfxTarget(hdr_3d_, kColorFormat, target.w, target.h))
            return;
        CopyWhole(target, hdr_3d_);
        hdr_3d_data_ = target.data;
        hdr_kept_ = true;
    }
    // the picture finished: where it is still the 3D as it was kept (red; green what is left of it under a faint
    // shadow), for the pictures shown until the next one's
    void MakeHdrMask(Image& image) {
        const bool have = hdr_kept_ && hdr_3d_data_ == image.data && hdr_3d_.w == image.w && hdr_3d_.h == image.h;
        hdr_kept_ = false;
        hdr_mask_ok_ = false;
        if (!HdrHighlights() || !have || image.samples != 1 || !image.tex ||
            !MfxTarget(hdr_mask_, MTLPixelFormatRG8Unorm, image.w, image.h))
            return;
        const float none[4] = {};
        hdr_mask_ok_ = FullScreenPass(kHdrGlsl, "mask", hdr_mask_, ViewportOf(image.w, image.h),
                                      {image.view(), hdr_3d_.view(), View{}}, none);
    }
    // the layer for linear extended range colour, or for plain SDR again
    void ConfigureHdr(bool on) {
        layer_.pixelFormat = on ? MTLPixelFormatRGBA16Float : kColorFormat;
        layer_.wantsExtendedDynamicRangeContent = on;
        CGColorSpaceRef space = CGColorSpaceCreateWithName(on ? kCGColorSpaceExtendedLinearSRGB : kCGColorSpaceSRGB);
        if (space) {
            layer_.colorspace = space;
            CGColorSpaceRelease(space);
        }
        hdr_on_ = on;
        hdr_looked_ = {};
        hdr_headroom_ = 1.0f;
        for (Image* im : {&hdr_frame_, &hdr_ui_, &hdr_3d_, &hdr_mask_}) *im = Image{};
        hdr_kept_ = hdr_mask_ok_ = false;
        LOGR("metal: %s output", on ? "HDR (extended range)" : "SDR");
    }
    // the screen the window is on: its headroom, how many times SDR white the display can show now (it follows the
    // brightness setting and what else is on screen), looked up twice a second
    float HdrHeadroom() {
        const auto now = PerfClock::now();
        if (hdr_looked_ == PerfClock::time_point{} || PerfMs(hdr_looked_) >= 500.0) {
            hdr_looked_ = now;
            NSView* view = [layer_.delegate isKindOfClass:[NSView class]] ? (NSView*)layer_.delegate : nil;
            NSScreen* screen = view.window.screen ?: NSScreen.mainScreen;
            float v = screen ? float(screen.maximumExtendedDynamicRangeColorComponentValue) : 1.0f;
            // a window gets headroom only once it shows something above SDR white (exclusive fullscreen gets it at once),
            // so while the system gives none and the display has some, a little is assumed to start it: the highlights
            // then go above 1, and the real value takes over as the system raises it
            if (v <= 1.01f && screen && screen.maximumPotentialExtendedDynamicRangeColorComponentValue > 1.0)
                v = std::min(float(screen.maximumPotentialExtendedDynamicRangeColorComponentValue), 1.5f);
            if (std::fabs(v - hdr_headroom_) > 0.01f) LOGR("metal: HDR headroom %.2f times SDR white", v);
            hdr_headroom_ = std::max(v, 1.0f);
        }
        return hdr_headroom_;
    }
    // a colour target's pixels from guest memory (pitch bytes a row), in order with the draws
    void Fill(const Image& im, const std::vector<uint8_t>& px, uint32_t pitch) {
        const size_t bytes = size_t(pitch) * im.h;
        if (px.size() < bytes) return;
        id<MTLBuffer> staging = [device_ newBufferWithBytes:px.data() length:bytes options:MTLResourceStorageModeShared];
        if (!staging) return;
        EndEncoder();
        id<MTLBlitCommandEncoder> blit = [Cmd() blitCommandEncoder];
        [blit copyFromBuffer:staging
                sourceOffset:0
           sourceBytesPerRow:pitch
         sourceBytesPerImage:bytes
                  sourceSize:MTLSizeMake(im.w, im.h, 1)
                   toTexture:im.tex
            destinationSlice:0
            destinationLevel:0
           destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
    }
    // an image's pixels as BGRA bytes (w x h of them, pitch bytes a row), the GPU waited for
    bool ReadBack(const Image& image, uint32_t w, uint32_t h, uint32_t pitch, uint8_t* out) {
        const size_t bytes = size_t(pitch) * h;
        if (!readback_ || readback_.length < bytes)
            readback_ = [device_ newBufferWithLength:std::max<size_t>(bytes, 1u << 20) options:MTLResourceStorageModeShared];
        if (!readback_) return false;
        EndEncoder();
        id<MTLBlitCommandEncoder> blit = [Cmd() blitCommandEncoder];
        [blit copyFromTexture:image.tex
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(w, h, 1)
                     toBuffer:readback_
            destinationOffset:0
       destinationBytesPerRow:pitch
     destinationBytesPerImage:bytes];
        [blit endEncoding];
        Commit();
        WaitSerial(committed_);
        std::memcpy(out, readback_.contents, bytes);
        return true;
    }

    // a shadow or colour texture's sampler
    id<MTLSamplerState> Sampler(const State& s, int stage, bool shadow, bool clamp = false, bool smooth = false,
                                  uint32_t lod = 0) {
        const auto& t = s.tss[stage];
        struct Desc {
            uint32_t min, mag, mip, wrap_s, wrap_t, wrap_r, aniso, compare;
            float min_lod, max_lod;
            uint32_t border;
        } d{};
        const bool min = t[kTssMinFilter] >= 2, mag = t[kTssMagFilter] >= 2, mip = t[kTssMipFilter] >= 2;
        const bool mips = t[kTssMipFilter] != 0;
        d.min = min ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.mag = mag ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        d.mip = !mips ? MTLSamplerMipFilterNotMipmapped : mip ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
        const uint32_t aniso = app::Get().aniso ? app::Get().aniso : t[kTssMaxAnisotropy];
        d.aniso = std::clamp(aniso, 1u, 16u);
        if (!(aniso > 1 && t[kTssMinFilter] == 3 && !shadow)) d.aniso = 1;
        auto address = [](uint32_t a) -> uint32_t {
            switch (a == 5 ? 3 : std::clamp(a, 1u, 4u)) {
                case 1: return MTLSamplerAddressModeRepeat;
                case 2: return MTLSamplerAddressModeMirrorRepeat;
                case 4: return MTLSamplerAddressModeClampToBorderColor;
                default: return MTLSamplerAddressModeClampToEdge;
            }
        };
        auto unit = [&](uint32_t mode) { return clamp && (mode == 1 || mode == 4) ? 3u : mode; };
        d.wrap_s = address(unit(t[kTssAddressU]));
        d.wrap_t = address(unit(t[kTssAddressV]));
        d.wrap_r = address(t[kTssAddressW]);
        d.min_lod = float(t[kTssMaxMipLevel] ? t[kTssMaxMipLevel] + lod : 0);
        d.max_lod = mips ? 1000.0f : 0.0f;
        d.max_lod = std::max(d.max_lod, d.min_lod);
        // the console tests texel OP r, Metal (as Vulkan) tests r OP texel
        static const uint8_t swap[8] = {0, 4, 2, 6, 1, 5, 3, 7};
        // XBE_METAL_SHADOW_SWAP=0 leaves the comparison as the console's own (OpenGL's and D3D11's), for an A/B
        static const bool swapped = [] {
            const char* v = diag::Env("XBE_METAL_SHADOW_SWAP");
            return !(v && *v == '0');
        }();
        d.compare = shadow ? uint32_t(swapped ? swap[CmpIndex(s.rs[kRsShadowFunc])] : CmpIndex(s.rs[kRsShadowFunc]))
                           : uint32_t(MTLCompareFunctionNever);
        if (smooth) {
            // a replacement's levels go down from its own size: linear across them all, as Vulkan's
            d.min = d.mag = MTLSamplerMinMagFilterLinear;
            d.mip = MTLSamplerMipFilterLinear;
            d.min_lod = 0;
            d.max_lod = 1000.0f;
            d.aniso = app::Get().aniso > 1 ? std::min(app::Get().aniso, 16u) : 1;
        }
        // Metal's border is one of three colours
        float border[4];
        Color(t[kTssBorderColor], border);
        // by its colour first: a shadow silhouette's border is white with no alpha (00FFFFFF), which must not become
        // transparent black (everything outside the silhouette went dark)
        d.border = (border[0] + border[1] + border[2]) / 3 >= 0.5f ? uint32_t(MTLSamplerBorderColorOpaqueWhite)
                   : border[3] < 0.5f                             ? uint32_t(MTLSamplerBorderColorTransparentBlack)
                                                                  : uint32_t(MTLSamplerBorderColorOpaqueBlack);
        // the mip bias has no sampler state in Metal: left out
        const uint64_t key = Hash(&d, sizeof(d));
        auto [it, added] = samplers_.try_emplace(key, nil);
        if (added) {
            MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilter(d.min);
            sd.magFilter = MTLSamplerMinMagFilter(d.mag);
            sd.mipFilter = MTLSamplerMipFilter(d.mip);
            sd.sAddressMode = MTLSamplerAddressMode(d.wrap_s);
            sd.tAddressMode = MTLSamplerAddressMode(d.wrap_t);
            sd.rAddressMode = MTLSamplerAddressMode(d.wrap_r);
            sd.maxAnisotropy = d.aniso;
            sd.lodMinClamp = d.min_lod;
            sd.lodMaxClamp = d.max_lod;
            sd.compareFunction = MTLCompareFunction(d.compare);
            sd.borderColor = MTLSamplerBorderColor(d.border);
            it->second = [device_ newSamplerStateWithDescriptor:sd];
        }
        return it->second;
    }
    id<MTLSamplerState> FixedSampler(MTLSamplerMinMagFilter filter) {
        MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
        sd.minFilter = filter;
        sd.magFilter = filter;
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sd.sAddressMode = sd.tAddressMode = sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
        return [device_ newSamplerStateWithDescriptor:sd];
    }

    // a replacement's picture as a texture: its levels as made (BGRA, straight alpha, rows tight)
    bool MakeReplacement(Image& im, const gpu::Replacement& r) {
        if (r.levels.empty() || !r.w || !r.h) return false;
        id<MTLTexture> tex = NewTexture(MTLTextureType2D, MTLPixelFormatBGRA8Unorm, r.w, r.h, 1, uint32_t(r.levels.size()),
                                        MTLTextureUsageShaderRead, MTLStorageModeShared);
        if (!tex) return false;
        for (uint32_t l = 0; l < r.levels.size(); l++) {
            const uint32_t w = std::max(r.w >> l, 1u), h = std::max(r.h >> l, 1u);
            if (r.levels[l].size() < size_t(w) * h * 4) return false;
            [tex replaceRegion:MTLRegionMake2D(0, 0, w, h)
                   mipmapLevel:l
                         slice:0
                     withBytes:r.levels[l].data()
                   bytesPerRow:size_t(w) * 4
                 bytesPerImage:0];
        }
        im = Image{};
        im.tex = tex;
        im.kind = kView2D;
        im.w = r.w;
        im.h = r.h;
        return true;
    }
    // the player's font's picture of a glyph atlas (ComposeFontAtlas over the title's level 0), each level after a box
    // over the one before
    bool MakeFontAtlas(Image& out, const TextureDesc& d, const FontAtlas& a, const uint8_t* guest,
                       const uint32_t* colors) {
        std::vector<uint8_t> px, up;
        uint32_t pitch = 0;
        DecodeLevel(d, 0, 0, guest, colors, px, pitch);
        if (pitch != d.width * 4)
            for (uint32_t y = 0; y < d.height && size_t(y + 1) * pitch <= px.size(); y++)
                std::memmove(&px[size_t(y) * d.width * 4], &px[size_t(y) * pitch], d.width * 4);
        px.resize(size_t(d.width) * 4 * d.height);
        ComposeFontAtlas(a, px, up);
        const uint32_t levels = FontAtlasLevels(a);
        uint32_t uw = a.w * a.scale, uh = a.h * a.scale;
        id<MTLTexture> tex = NewTexture(MTLTextureType2D, MTLPixelFormatBGRA8Unorm, uw, uh, 1, levels,
                                        MTLTextureUsageShaderRead, MTLStorageModeShared);
        if (!tex || up.size() < size_t(uw) * uh * 4) return false;
        const uint32_t w0 = uw, h0 = uh;
        auto put = [&](uint32_t l, uint32_t w, uint32_t h, const std::vector<uint8_t>& bytes) {
            [tex replaceRegion:MTLRegionMake2D(0, 0, w, h)
                   mipmapLevel:l
                         slice:0
                     withBytes:bytes.data()
                   bytesPerRow:size_t(w) * 4
                 bytesPerImage:0];
        };
        put(0, uw, uh, up);
        for (uint32_t l = 1; l < levels; l++) {
            const uint32_t w = std::max(uw >> 1, 1u), h = std::max(uh >> 1, 1u);
            px.resize(size_t(w) * 4 * h);
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++) {
                    const uint32_t x0 = std::min(x * 2, uw - 1), x1 = std::min(x * 2 + 1, uw - 1);
                    const uint32_t y0 = std::min(y * 2, uh - 1), y1 = std::min(y * 2 + 1, uh - 1);
                    for (uint32_t c = 0; c < 4; c++) {
                        const uint32_t sum = up[(size_t(y0) * uw + x0) * 4 + c] + up[(size_t(y0) * uw + x1) * 4 + c] +
                                             up[(size_t(y1) * uw + x0) * 4 + c] + up[(size_t(y1) * uw + x1) * 4 + c];
                        px[(size_t(y) * w + x) * 4 + c] = uint8_t((sum + 2) / 4);
                    }
                }
            put(l, w, h, px);
            up.swap(px);
            uw = w;
            uh = h;
        }
        out = Image{};
        out.tex = tex;
        out.kind = kView2D;
        out.w = w0;
        out.h = h0;
        return true;
    }
    // level 0 of a lightmap to the worker, which prepares its field
    void QueueLightmap(Lightmap& l, const TextureDesc& d, const FormatInfo& fi, const uint8_t* guest,
                       const uint32_t* colors) {
        auto job = std::make_shared<LightmapJob>();
        job->host = fi.host;
        job->w = d.width;
        job->h = d.height;
        // lightmap_size texels across at most: at 512, 128 four times its size, 256 twice, 512 smoothed at its own
        const app::Settings& set = app::Get();
        job->scale = std::max(set.lightmap_size / std::max(d.width, d.height), 1u);
        job->along = float(set.lightmap_smoothing);
        l.params = LightmapParams(set);
        uint32_t pitch = 0;
        DecodeLevel(d, 0, 0, guest, colors, job->px, pitch);
        if (fi.host == Host::BGRA8) {
            if (pitch != d.width * 4)
                for (uint32_t y = 0; y < d.height && size_t(y + 1) * pitch <= job->px.size(); y++)
                    std::memmove(&job->px[size_t(y) * d.width * 4], &job->px[size_t(y) * pitch], d.width * 4);
            job->px.resize(size_t(d.width) * 4 * d.height);
        }
        l.job = job;
        std::lock_guard<std::mutex> lock(lmw_.lock);
        lmw_.queue.push_back(job);
        if (!lmw_.thread.joinable())
            lmw_.thread = std::thread([this] {
                for (;;) {
                    std::shared_ptr<LightmapJob> j;
                    {
                        std::unique_lock<std::mutex> lock(lmw_.lock);
                        lmw_.wake.wait(lock, [&] { return lmw_.stop || !lmw_.queue.empty(); });
                        if (lmw_.stop) return;
                        j = std::move(lmw_.queue.front());
                        lmw_.queue.pop_front();
                    }
                    // a texture whose bytes changed, or that went, before its turn holds the only other reference
                    if (j.use_count() == 1) continue;
                    if (j->host != Host::BGRA8) {
                        std::vector<uint8_t> px;
                        DecodeBlocks(j->host, j->px.data(), j->w, j->h, px);
                        j->px.swap(px);
                    }
                    PrepareLightmap(j->px, j->w, j->h, j->along, j->field);
                    j->px = {};
                    j->done.store(true, std::memory_order_release);
                }
            });
        lmw_.wake.notify_one();
    }
    // the worker's field as the larger picture, with its levels
    bool SmoothLightmap(Lightmap& l) {
        const LightmapJob& j = *l.job;
        const LightmapField& f = j.field;
        const uint32_t w = j.w, h = j.h, ow = w * j.scale, oh = h * j.scale;
        const size_t floats = size_t(w) * h * 4;
        if (f.img.size() < floats || f.tensor.size() < floats) return false;
        auto field = [&](const std::vector<float>& v, Image& out) {
            out.tex = NewTexture(MTLTextureType2D, MTLPixelFormatRGBA32Float, w, h, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeShared);
            if (!out.tex) return false;
            out.kind = kView2D;
            out.w = w;
            out.h = h;
            [out.tex replaceRegion:MTLRegionMake2D(0, 0, w, h)
                       mipmapLevel:0
                             slice:0
                         withBytes:v.data()
                       bytesPerRow:size_t(w) * 16
                     bytesPerImage:0];
            return true;
        };
        Image img, ten, work;
        if (!field(f.img, img) || !field(f.tensor, ten) || !MfxTarget(work, kColorFormat, ow, oh)) return false;
        const float p[8] = {float(w), float(h), float(j.scale), float(std::max(f.steps, 0)), f.along, f.step, 0, 0};
        if (!FullScreenPass(kLightmapSmoothGlsl, "ps", work, ViewportOf(ow, oh), {img.view(), ten.view()}, p))
            return false;
        uint32_t levels = 1;
        while ((std::max(ow, oh) >> levels) > 0) levels++;
        id<MTLTexture> tex = NewTexture(MTLTextureType2D, kColorFormat, ow, oh, 1, levels,
                                        MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, MTLStorageModePrivate);
        if (!tex) return false;
        EndEncoder();
        id<MTLBlitCommandEncoder> blit = [Cmd() blitCommandEncoder];
        [blit copyFromTexture:work.tex
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(ow, oh, 1)
                    toTexture:tex
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit generateMipmapsForTexture:tex];  // each level a box over the one above
        [blit endEncoding];
        l.image = Image{};
        l.image.tex = tex;
        l.image.kind = kView2D;
        l.image.w = ow;
        l.image.h = oh;
        return true;
    }
    // a lightmap's smoothed copy once made, null while it is made or where the texture is none
    Image* LightmapTexture(uint64_t key, const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                           const uint32_t* colors) {
        constexpr uint32_t kMin = 16, kMax = 512;
        const app::Settings& set = app::Get();
        auto it = lightmaps_.find(key);
        const bool eligible = set.smooth_lightmaps && lm_ready_ && !d.linear &&
                              (fi.host == Host::BGRA8 || fi.host == Host::BC1 || fi.host == Host::BC2 ||
                               fi.host == Host::BC3) &&
                              std::min(d.width, d.height) >= kMin && std::max(d.width, d.height) <= kMax;
        if (!eligible) {
            if (it != lightmaps_.end()) lightmaps_.erase(it);
            return nullptr;
        }
        Lightmap& l = it != lightmaps_.end() ? it->second : lightmaps_[key];
        if (const uint32_t gen = LightLayersGeneration(); l.layers != gen) {
            l.layers = gen;
            l.layer = LightLayer(d.data);
            if (!l.layer) l.lightmap = false;
        }
        if (!l.lightmap && l.layer && MultipliesStage(s, stage)) l.lightmap = true;
        if (!l.lightmap) return nullptr;
        if ((l.image.tex || l.job || l.failed) && l.params != LightmapParams(set)) {
            l.image = Image{};
            l.job.reset();
            l.failed = false;
        }
        if (!l.image.tex && !l.job && !l.failed)
            QueueLightmap(l, d, fi, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), colors);
        if (l.job && l.job->done.load(std::memory_order_acquire)) {
            // a failed one stays failed, so the texture isn't queued again until it changes
            if (!SmoothLightmap(l)) l.failed = true;
            l.job.reset();
        }
        if (!l.image.tex) return nullptr;
        smooth_[stage] = true;
        return &l.image;
    }
    // a glyph atlas's picture from the player's font, null where the texture is none (or it can't be made)
    Image* FontTexture(uint64_t key, const TextureDesc& d, const FormatInfo& fi, int stage, Image* own,
                       const uint32_t* colors) {
        auto it = fonts_.find(key);
        if (!AnyFontAtlas() && it == fonts_.end()) return nullptr;
        std::shared_ptr<const FontAtlas> atlas;
        if (fi.host == Host::BGRA8 && !fi.compressed) atlas = FontAtlasFor(d.data);
        if (atlas && (atlas->w != d.width || atlas->h != d.height)) atlas.reset();
        if (!atlas) {
            if (it != fonts_.end()) fonts_.erase(it);
            return nullptr;
        }
        FontPicture& f = it != fonts_.end() ? it->second : fonts_[key];
        if (!f.image.tex || f.id != atlas->id || f.signature != own->signature) {
            f.id = atlas->id;
            f.signature = own->signature;
            if (!MakeFontAtlas(f.image, d, *atlas, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), colors))
                f.image = Image{};
        }
        if (!f.image.tex) return nullptr;
        smooth_[stage] = true;
        f.image.frame = frame_;
        return &f.image;
    }
    // the picture drawn in place of the guest texture own (the title's, found by its key), once made: the title's until
    // then
    Image* ReplacedTexture(uint64_t key, const TextureDesc& d, const FormatInfo& fi, const TexInfo& info, int stage,
                           Image* own, const uint32_t* colors, uint64_t palette_hash, const State& s) {
        if (!own || info.sign || fi.depth || d.cube || d.depth > 1) return own;
        auto it = replaced_.find(key);
        if (!AnyReplacement() && (it == replaced_.end() || it->second.index < 0))
            return RedrawnOr(key, s, stage, d, fi, own, colors, palette_hash);
        Replaced& r = it != replaced_.end() ? it->second : replaced_[key];
        if (const uint64_t tags = ReplacementTags(); !r.checked || r.tags != tags) {
            r.checked = true;
            r.tags = tags;
            const int index = FindReplacement(d, static_cast<const uint8_t*>(kernel::HostPtr(d.data)));
            if (index != r.index) r.image = Image{};
            r.index = index;
        }
        if (r.index >= 0 && !r.image.tex)
            if (const std::shared_ptr<const gpu::Replacement> picture = ReplacementPicture(r.index)) {
                if (MakeReplacement(r.image, *picture)) LOGI("textures: %08X drawn as its replacement, %ux%u", d.data, picture->w, picture->h);
                else r.index = -1;  // the title's texture stays, until its bytes change
            }
        if (!r.image.tex) return RedrawnOr(key, s, stage, d, fi, own, colors, palette_hash);
        smooth_[stage] = true;
        r.image.frame = frame_;
        return &r.image;
    }
    // the texture's recoloured picture (Redrawn), once made; the last one made while a newer is, the title's until then
    Image* RedrawnOr(uint64_t key, const State& s, int stage, const TextureDesc& d, const FormatInfo& fi, Image* own,
                     const uint32_t* colors, uint64_t palette_hash) {
        auto it = redrawn_.find(key);
        if (!AnyRedraw() && (it == redrawn_.end() || !it->second.image.tex))
            return PackedOr(key, s, stage, d, fi, own, colors);
        Redrawn& r = it != redrawn_.end() ? it->second : redrawn_[key];
        const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        if (r.key_due && AnyRedraw()) {
            r.key_due = false;
            r.key = !r.dynamic && pack::Keyable(d) ? pack::Key(d, guest, palette_hash) : 0;
        }
        TrackRedraw(
            r.track, r.dynamic ? 0 : r.key, d, guest, colors, r.image.tex != nil, [&] { r.image = Image{}; },
            [&](const gpu::Replacement& picture) { return MakeReplacement(r.image, picture); });
        if (!r.image.tex) return PackedOr(key, s, stage, d, fi, own, colors);
        smooth_[stage] = true;
        r.image.frame = frame_;
        return &r.image;
    }
    // a texture pack's picture as a texture: BC1 or BC3 as the pack made them, or decoded where the GPU has none
    bool MakePackImage(Image& im, const pack::Picture& r) {
        if (!r.width || !r.height || !r.levels || r.mips.size() < r.levels) return false;
        const uint32_t block = r.alpha ? 16 : 8;
        const Host host = r.alpha ? Host::BC3 : Host::BC1;
        const bool compressed = bc_ && !cap_;
        for (uint32_t l = 0; l < r.levels; l++) {
            const uint32_t w = std::max(r.width >> l, 1u), h = std::max(r.height >> l, 1u);
            if (r.mips[l].size() < size_t((w + 3) / 4) * ((h + 3) / 4) * block) return false;
        }
        id<MTLTexture> tex = NewTexture(MTLTextureType2D, MetalFormat(compressed ? host : Host::BGRA8), r.width, r.height,
                                        1, r.levels, MTLTextureUsageShaderRead, MTLStorageModeShared);
        if (!tex) return false;
        std::vector<uint8_t> px;
        for (uint32_t l = 0; l < r.levels; l++) {
            const uint32_t w = std::max(r.width >> l, 1u), h = std::max(r.height >> l, 1u);
            const void* bytes = r.mips[l].data();
            size_t row = size_t((w + 3) / 4) * block;
            if (!compressed) {
                DecodeBlocks(host, r.mips[l].data(), w, h, px);
                if (px.size() < size_t(w) * h * 4) return false;
                bytes = px.data();
                row = size_t(w) * 4;
            }
            [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:l slice:0 withBytes:bytes bytesPerRow:row bytesPerImage:0];
        }
        im = Image{};
        im.tex = tex;
        im.kind = kView2D;
        im.w = r.width;
        im.h = r.height;
        return true;
    }
    // the texture pack's picture for the texture, once made; a glyph atlas's from the player's font next, the title's
    // texture until then
    Image* PackedOr(uint64_t key, const State& s, int stage, const TextureDesc& d, const FormatInfo& fi, Image* own,
                    const uint32_t* colors) {
        if (auto it = packed_.find(key); it != packed_.end()) {
            Packed& p = it->second;
            if (p.wait) {
                pack::PictureRef r;
                const pack::State st = pack::Find(p.key, d, r);
                if (st != pack::State::Pending) p.wait = false;
                if (st == pack::State::Ready && r) {
                    if (MakePackImage(p.image, *r)) p.shift = r->shift;
                    else p.image = Image{};  // the title's texture stays, until its bytes change
                }
            }
            if (p.image.tex && app::Get().texture_pack) {
                lod_[stage] = p.shift;
                p.image.frame = frame_;
                return &p.image;
            }
        }
        if (Image* font = FontTexture(key, d, fi, stage, own, colors)) return font;
        return LightmapOr(key, s, stage, d, fi, own, colors);
    }
    Image* LightmapOr(uint64_t key, const State& s, int stage, const TextureDesc& d, const FormatInfo& fi, Image* own,
                      const uint32_t* colors) {
        if (Image* lm = LightmapTexture(key, s, stage, d, fi, colors)) return lm;
        return own;
    }

    Image* Texture(const State& s, int stage, TexInfo& info, bool& target, bool sampled) {
        PerfScope timing{g_perf.bind};
        TextureDesc d;
        info = {};
        target = false;
        smooth_[stage] = false;
        lod_[stage] = 0;
        if (!s.textures[stage] || !Describe(s.textures[stage], d)) return nullptr;
        const auto& fi = Format(d.format);
        info.kind = TextureKind(d);
        info.rect = d.linear;
        auto ti = targets_.find(ResourceKey(d.data, fi.depth));
        auto surface_format = [](uint32_t f) {
            switch (f) {
                case 0x02: case 0x03: case 0x05: case 0x06: case 0x07: case 0x10: case 0x11: case 0x12: case 0x1C:
                case 0x1E: return true;
                default: return false;
            }
        };
        if (ti != targets_.end() && !fi.depth && frame_ > ti->second.frame + 8 &&
            (ti->second.guest.w != d.width || ti->second.guest.h != d.height || !surface_format(d.format))) {
            targets_.erase(ti);
            ti = targets_.end();
        }
        if (ti != targets_.end() && !d.cube && d.depth == 1 && !fi.compressed && ti->second.guest.w == d.width &&
            ti->second.guest.h == d.height) {
            info.shadow = fi.depth ? ShadowDepthKind(d.format) : 0;
            target = true;
            if (!sampled) return nullptr;
            CpuWrite(ti->second);
            return Resolve(ti->second) ? &ti->second : nullptr;
        }
        if (!fi.depth && !fi.compressed && fi.bits == 32 && !d.cube && d.depth == 1) {
            auto z = targets_.find(ResourceKey(d.data, true));
            if (z != targets_.end() && z->second.guest.w == d.width && z->second.guest.h == d.height) {
                info.kind = kTex2D;
                info.flags = uint8_t(kTexDepthBytes | (DepthByteLayout(d.format) << kTexDepthLayoutShift));
                auto color = targets_.find(ResourceKey(s.rt.data, false));
                Image* furred =
                    color != targets_.end() && color->second.fur_frame == frame_ ? &color->second : nullptr;
                target = true;
                return sampled ? DepthBytes(z->second, d.format, furred) : nullptr;
            }
        }
        info.sign = OffsetSigned(d.format, s.tss[stage][kTssColorSign]);
        info.shadow = fi.depth ? ShadowDepthKind(d.format) : 0;
        if (!sampled) return nullptr;
        StagePalette pal;
        ReadStagePalette(s, stage, d, pal);
        const uint32_t layout[] = {d.data,  d.format, d.width, d.height, d.depth, d.levels, d.pitch,
                                   uint32_t(d.cube), uint32_t(d.linear)};
        uint64_t key = Hash(layout, sizeof(layout));
        key = Hash(&pal.va, sizeof(pal.va), key);
        key = Hash(&info.sign, sizeof(info.sign), key);
        auto& im = textures_[key];
        const uint64_t epoch = DirtyEpoch(d.data);
        if (im.tex && im.frame == frame_ && im.epoch == epoch && im.palette_hash == pal.hash)
            return ReplacedTexture(key, d, fi, info, stage, &im, pal.va ? pal.colors : nullptr, pal.hash, s);
        im.frame = frame_;
        auto check_start = PerfClock::now();
        const uint32_t texture_bytes = TotalSize(d);
        const uint64_t signature = MemSig(d.data, texture_bytes) ^ pal.hash;
        g_perf.sig += PerfMs(check_start);
        g_perf.sigs++;
        g_perf.sig_bytes += texture_bytes;
        if (im.tex && im.signature == signature && im.epoch == epoch)
            return ReplacedTexture(key, d, fi, info, stage, &im, pal.va ? pal.colors : nullptr, pal.hash, s);
        PerfScope uploading{g_perf.texup};
        // new bytes: the replacement looked up again, the smoothed lightmap made again
        if (auto r = replaced_.find(key); r != replaced_.end()) r->second.checked = false;
        if (auto r = redrawn_.find(key); r != redrawn_.end()) {
            constexpr uint64_t kRewriteFrames = 180;
            if (r->second.uploads++ && frame_ - r->second.last_upload < kRewriteFrames) r->second.dynamic = true;
            r->second.last_upload = frame_;
            r->second.key_due = true;
        }
        // the pack's picture for them looked up again
        if (auto r = packed_.find(key); r != packed_.end()) {
            r->second.image = Image{};
            r->second.wait = false;
            r->second.key = 0;
        }
        if (!info.sign && !fi.depth && pack::Keyable(d) && (pack::Active() || packed_.count(key))) {
            constexpr uint64_t kRewriteFrames = 180;
            Packed& p = packed_[key];
            if (p.uploads++ && frame_ - p.last_upload < kRewriteFrames) p.dynamic = true;
            p.last_upload = frame_;
            if (!p.dynamic && pack::Active()) {
                p.key = pack::Key(d, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), pal.hash);
                p.wait = true;
            }
        }
        if (auto m = lightmaps_.find(key); m != lightmaps_.end()) {
            m->second.image = Image{};
            m->second.job.reset();
            m->second.failed = false;
        }
        g_perf.texups++;
        g_perf.texup_bytes += texture_bytes;
        im.frame = frame_;
        im.signature = signature;
        im.epoch = DirtyEpoch(d.data);
        im.w = d.width;
        im.h = d.height;
        im.palette_hash = pal.hash;
        Host host = fi.host;
        MTLPixelFormat format = MetalFormat(host);
        if (format == MTLPixelFormatInvalid) return nullptr;
        // BC textures of fewer than 4x4 texels, volumes and a GPU without BC: decoded
        const bool expand = fi.compressed && (!bc_ || cap_ || d.width < 4 || d.height < 4 || d.depth > 1);
        if (expand) {
            host = Host::BGRA8;
            format = MetalFormat(host);
        }
        const bool compressed = fi.compressed && !expand;
        const uint32_t texel_bytes = host == Host::R16Unorm ? 2 : 4;
        const uint32_t levels =
            std::min(d.levels, uint32_t(std::bit_width(std::max({d.width, d.height, d.depth}))));
        const MTLTextureType type = d.cube ? MTLTextureTypeCube : d.depth > 1 ? MTLTextureType3D : MTLTextureType2D;
        // a new texture each time: the draws before it in this command buffer still read the old one
        im.tex = NewTexture(type, format, d.width, d.height, d.depth, levels, MTLTextureUsageShaderRead,
                            MTLStorageModeShared);
        im.kind = d.cube ? kViewCube : d.depth > 1 ? kView3D : kView2D;
        if (!im.tex) return nullptr;
        const auto* guest = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        std::vector<uint8_t> bytes, slice, all;
        for (uint32_t face = 0; face < (d.cube ? 6u : 1u); face++)
            for (uint32_t level = 0; level < levels; level++) {
                uint32_t pitch = 0;
                DecodeLevel(d, level, face, guest, pal.va ? pal.colors : nullptr, bytes, pitch);
                if (bytes.empty()) return nullptr;
                const uint32_t w = std::max(d.width >> level, 1u), h = std::max(d.height >> level, 1u),
                               slices = std::max(d.depth >> level, 1u);
                if (expand) {
                    const size_t block_slice = size_t(pitch) * std::max((h + 3) / 4, 1u);
                    all.clear();
                    for (uint32_t z = 0; z < slices; z++) {
                        DecodeBlocks(fi.host, bytes.data() + z * block_slice, w, h, slice);
                        AppendBytes(all, slice.data(), slice.size());
                    }
                    bytes.swap(all);
                    pitch = w * 4;
                }
                if (info.sign) {
                    const uint8_t mask[4] = {uint8_t(info.sign & 4 ? 128 : 0), uint8_t(info.sign & 2 ? 128 : 0),
                                             uint8_t(info.sign & 1 ? 128 : 0), uint8_t(info.sign & 8 ? 128 : 0)};
                    for (size_t i = 0; i < bytes.size(); i++) bytes[i] ^= mask[i & 3];
                }
                uint32_t row = pitch;
                if (compressed) {
                    // the block rows tight
                    row = std::max((w + 3) / 4, 1u) * (host == Host::BC1 ? 8u : 16u);
                    const uint32_t rows = std::max((h + 3) / 4, 1u);
                    if (pitch > row && bytes.size() >= size_t(pitch) * rows) {
                        for (uint32_t y = 1; y < rows; y++)
                            std::memmove(bytes.data() + size_t(y) * row, bytes.data() + size_t(y) * pitch, row);
                    }
                    bytes.resize(std::min(bytes.size(), size_t(row) * rows));
                    if (bytes.size() < size_t(row) * rows) return nullptr;
                } else if (bytes.size() < size_t(pitch) * h * slices || pitch < w * texel_bytes) {
                    return nullptr;
                }
                if (type == MTLTextureType3D) {
                    [im.tex replaceRegion:MTLRegionMake3D(0, 0, 0, w, h, slices)
                              mipmapLevel:level
                                    slice:0
                                withBytes:bytes.data()
                              bytesPerRow:row
                            bytesPerImage:bytes.size() / slices];
                } else {
                    [im.tex replaceRegion:MTLRegionMake2D(0, 0, w, h)
                              mipmapLevel:level
                                    slice:face
                                withBytes:bytes.data()
                              bytesPerRow:row
                            bytesPerImage:0];
                }
            }
        return ReplacedTexture(key, d, fi, info, stage, &im, pal.va ? pal.colors : nullptr, pal.hash, s);
    }

    // the draw's fixed state as the Vulkan renderer keys it (vs and regs 0: what the state takes alone)
    static PsoKey RasterKey(const State& s, const Assembled& a, uint32_t samples, DepthPass pass = DepthPass::Original,
                            bool fur_mask = false) {
        PsoKey k{};
        k.topo = uint32_t(a.topology);
        k.samples = samples;
        KeyBlend(s, k);
        KeyDepthStencil(s, a, k);
        KeyRasterizer(s, a, k);
        if (fur_mask && (k.wmask & 7)) k.wmask |= 8 | kWmaskAlphaMax;
        if (pass != DepthPass::Original) k.zwrite = pass == DepthPass::Depth;
        if (pass == DepthPass::Depth) k.blend = k.wmask = k.sten = 0;
        return k;
    }
    // any thread: k's state for Metal
    static Raster MakeRaster(const PsoKey& k) {
        Raster r;
        r.blend = k.blend;
        r.src = BlendFactor(k.src);
        r.dst = BlendFactor(k.dst);
        r.src_alpha = r.src;
        r.dst_alpha = r.dst;
        r.op = r.op_alpha = BlendEquation(k.op);
        r.mask = uint8_t(k.wmask & 15);
        if (k.wmask & kWmaskAlphaMax) {
            if (!k.blend) {
                r.blend = true;
                r.src = MTLBlendFactorOne;
                r.dst = MTLBlendFactorZero;
                r.op = MTLBlendOperationAdd;
            }
            r.src_alpha = r.dst_alpha = MTLBlendFactorOne;
            r.op_alpha = MTLBlendOperationMax;
        }
        r.zen = k.zen;
        r.zwrite = k.zwrite;
        r.zfunc = Compare(k.zfunc);
        r.sten = k.sten;
        r.smask = k.smask & 255;
        r.swmask = k.swmask & 255;
        r.sfunc = Compare(k.sfunc);
        r.sfail = StencilOperation(k.sfail);
        r.szfail = StencilOperation(k.szfail);
        r.spass = StencilOperation(k.spass);
        const bool points = k.topo == uint32_t(Topology::Points);
        r.wire = !points && k.fill == kFillWireframe;
        r.cull = k.cull;
        r.front = !points && k.ccw ? MTLWindingCounterClockwise : MTLWindingClockwise;
        r.zbias = float(k.zbias);
        r.zslope = k.zslope;
        return r;
    }
    const Raster& RasterOf(const State& s, const Assembled& a, uint64_t vs, uint32_t samples,
                           DepthPass pass = DepthPass::Original, bool fur_mask = false) {
        (void)vs;
        PerfScope timing{g_perf.d_pso};
        const PsoKey k = RasterKey(s, a, samples, pass, fur_mask);
        auto [it, added] = rasters_.try_emplace(Hash(&k, sizeof(k)));
        if (added) it->second = MakeRaster(k);
        return it->second;
    }
    std::unordered_map<uint64_t, Raster> rasters_;
    MTLPrimitiveType mode_ = MTLPrimitiveTypeTriangle;
    MTLIndexType index_type_ = MTLIndexTypeUInt16;
    uint32_t index_offset_ = 0;
    // the frame's geometry for the draw drawn again at serial_, when it is a's as assembled (the same streams' sizes
    // and indices) and still in the rings' stores; null to put it in again
    const KeptGeometry* KeptFor(const Assembled& a, uint32_t index_bytes) {
        while (kept_next_ < kept_geometry_.size() && kept_geometry_[kept_next_].serial < serial_) kept_next_++;
        if (kept_next_ >= kept_geometry_.size()) return nullptr;
        const KeptGeometry& k = kept_geometry_[kept_next_];
        if (k.serial != serial_ || k.vertex_store != vertices_.generation || k.buffer_count != a.buffer_count ||
            k.index_bytes != index_bytes || (index_bytes && k.index_store != indices_.generation) ||
            a.buffer_count > 16)
            return nullptr;
        for (uint32_t i = 0; i < a.buffer_count; i++)
            if (k.source_bytes[i] != a.buffers[i].bytes) return nullptr;
        return &k;
    }
    // a tessellated draw (Topology::Patches with a program that tessellates): the vertex stage captured into a buffer, and
    // a vertex stage that draws each triangle as a grid of pieces by the corners it reads there (TessDomainGlsl)
    struct Tess {
        Stage *capture = nullptr, *domain = nullptr;
        uint32_t pieces = 0, triangles = 0, vertices = 0;  // a side of the grid, triangles, vertex ids in the draw
        int32_t base = 0;
    };
    void SetUpTess(const Assembled& a, const Stage& vs, uint32_t shading, Tess& tess) {
        // the vertex stage's input as it is written: its registers raw (decoded in the shader) or not
        if (!a.regs) return;
        const uint32_t count = a.index_count ? a.index_count : a.draw_count;
        const uint32_t triangles = count / 3;
        if (!triangles) return;
        // the ids the vertex stage will have: an index and the base vertex
        int64_t lowest = 0, highest = int64_t(count) - 1;
        if (a.index_count) {
            lowest = INT64_MAX;
            highest = INT64_MIN;
            for (uint32_t i = 0; i < a.index_count; i++) {
                const int64_t v = a.index16 ? static_cast<const uint16_t*>(a.index_src)[i]
                                            : static_cast<const uint32_t*>(a.index_src)[i];
                lowest = std::min(lowest, v);
                highest = std::max(highest, v);
            }
            lowest += a.base_vertex;
            highest += a.base_vertex;
        }
        if (lowest < 0 || highest > 1 << 24) return;
        // as fine as a budget of vertices a draw allows
        uint32_t pieces = 0;
        for (uint32_t n : {16u, 8u, 4u, 2u})
            if (uint64_t(triangles) * 3 * n * n <= 3000000) {
                pieces = n;
                break;
            }
        if (!pieces) return;
        auto [cit, new_capture] = tess_capture_.try_emplace(vs.hash);
        if (new_capture)
            cit->second = CachedStage(TessCaptureGlsl(vs.source),
                                      "capture", "vs_5_0");
        auto [dit, new_domain] = tess_domain_.try_emplace(shading);
        if (new_domain) dit->second = CachedStage(TessDomainGlsl(shading), "main", "vs_5_0");
        if (!cit->second || !dit->second) return;
        tess = {cit->second, dit->second, pieces, triangles, uint32_t(highest + 1), a.base_vertex};
    }
    void IssueTess(const Assembled& a, const Tess& tess, id<MTLRenderPipelineState> capture,
                   id<MTLRenderPipelineState> domain) {
        if (skip_draw_ || !enc_) return;
        uint32_t at = 0;
        if (!Allocate(tess_ring_, tess.vertices * kTessCornerBytes, 256, at)) return;
        id<MTLBuffer> corners = tess_ring_.buffer;
        SetPipeline(capture);
        [enc_ setVertexBuffer:corners offset:at atIndex:8];
        IssueGeometry(a);
        [enc_ memoryBarrierWithScope:MTLBarrierScopeBuffers
                         afterStages:MTLRenderStageVertex
                        beforeStages:MTLRenderStageVertex];
        SetPipeline(domain);
        const int32_t params[4] = {int32_t(tess.pieces), a.index_count ? (a.index16 ? 1 : 2) : 0, a.base_vertex, 0};
        [enc_ setVertexBytes:params length:sizeof(params) atIndex:10];
        [enc_ setVertexBuffer:a.index_count ? indices_.buffer : corners offset:a.index_count ? index_offset_ : at atIndex:9];
        issued_draws_++;
        [enc_ drawPrimitives:MTLPrimitiveTypeTriangle
                 vertexStart:0
                 vertexCount:3 * tess.pieces * tess.pieces
               instanceCount:tess.triangles];
    }
    void IssueGeometry(const Assembled& a) {
        if (skip_draw_ || !enc_) return;
        issued_draws_++;
        if (a.index_count)
            [enc_ drawIndexedPrimitives:mode_
                             indexCount:a.index_count
                              indexType:index_type_
                            indexBuffer:indices_.buffer
                      indexBufferOffset:index_offset_
                          instanceCount:1
                             baseVertex:a.base_vertex
                           baseInstance:0];
        else
            [enc_ drawPrimitives:mode_ vertexStart:0 vertexCount:a.draw_count];
    }
    // a stream's stride a multiple of 4, as Metal wants: padded
    bool PadStreams(Assembled& a) {
        for (uint32_t slot = 0; slot < a.buffer_count && slot < 16; slot++) {
            auto& b = a.buffers[slot];
            if (!b.stride || b.stride % 4 == 0) continue;
            const uint32_t stride = (b.stride + 3) & ~3u;
            const uint32_t vertices = (b.bytes + b.stride - 1) / b.stride;
            auto& padded = padded_buffers_[slot];
            padded.assign(size_t(vertices) * stride, 0);
            for (uint32_t v = 0; v < vertices; v++) {
                const size_t from = size_t(v) * b.stride;
                std::memcpy(padded.data() + size_t(v) * stride, b.src + from,
                            std::min<size_t>(b.stride, size_t(b.bytes) - from));
            }
            b.src = padded.data();
            b.bytes = uint32_t(padded.size());
            b.stride = stride;
        }
        return true;
    }

    // the reports whose queries are done, written in the order made: the GPU ends them in that order, so the first
    // not done ends the look
    void PollReports(bool wait = false) {
        for (auto it = reports_.begin(); it != reports_.end();) {
            double samples = 0;
            bool ready = true;
            for (const auto& q : it->queries) {
                if (!Done(q->serial)) {
                    if (!wait) {
                        ready = false;
                        break;
                    }
                    WaitSerial(q->serial);
                    if (!Done(q->serial)) {
                        ready = false;
                        break;
                    }
                }
                const uint64_t n = static_cast<const uint64_t*>(visibility_.contents)[q->slot];
                samples += double(n) * q->guest_per_sample;
            }
            if (!ready) break;
            kernel::W32(it->address, uint32_t(frame_));
            kernel::W32(it->address + 4, 0);
            kernel::W32(it->address + 8, uint32_t(std::min(std::ceil(samples), double(UINT32_MAX))));
            std::atomic_thread_fence(std::memory_order_release);
            kernel::W32(it->address + 12, 0);
            it = reports_.erase(it);
        }
    }
    // A Retina screen (2 pixels a point or more) has 4 to 5 times the pixels of the 1080p the game is mostly drawn at
    // elsewhere, which the default render size (the whole window) all draws. The first time the Metal renderer starts on
    // one with the upscaling settings still at their defaults (100 %, no upscaler or FSR 1.0), the render size goes to
    // the screen's points (app::RenderPercentDefault, 50 % at 2x) and MetalFX's spatial scaler brings the picture to the
    // window (app::ApplyRetinaDefault). Once only (retina_default_done), so a size picked later stays; not on a first
    // launch's welcome screen, whose Start does it after its preset, nor on a screen of 1 pixel a point (a later start
    // on a Retina one still does it)
    void RetinaDefault() {
        app::Settings& s = app::Get();
        if (s.retina_default_done || (app::FirstRun() && app::kGame.welcome)) return;
        if (app::PixelDensity() < 1.5f) return;
        s.retina_default_done = true;
        app::ApplyRetinaDefault(true);
        app::SaveChanged();
    }
    bool Resize() {
        uint32_t w = 0, h = 0;
        app::PixelSize(w, h);
        if (!w || !h) return false;
        if (w != ww_ || h != wh_) {
            layer_.drawableSize = CGSizeMake(w, h);
            ww_ = w;
            wh_ = h;
        }
        return true;
    }
    // MetalFX's spatial scaler: picture (smaller than the viewport) upscaled into mfx_out_, the viewport's size. False
    // (nothing done) where there is nothing to upscale, the device or system has no MetalFX, or it failed to start
    bool DrawMetalFx(Image& picture, const Viewport& vp) {
        // the screen (borderless at a resolution: its size, the picture then stretched to the window)
        const float k = app::ResolutionShare();
        const uint32_t out_w = RenderSize(vp.w * k), out_h = RenderSize(vp.h * k);
        if (mfx_failed_ || (picture.w >= out_w && picture.h >= out_h)) return false;
        if (@available(macOS 13.0, *)) {
            if (!mfx_scaler_ || mfx_in_w_ != picture.w || mfx_in_h_ != picture.h || mfx_out_.w != out_w ||
                mfx_out_.h != out_h) {
                mfx_scaler_ = nil;
                mfx_out_ = Image{};
                if (![MTLFXSpatialScalerDescriptor supportsDevice:device_]) {
                    LOGR("metal: MetalFX's spatial scaler is not supported on this device");
                    mfx_failed_ = true;
                    return false;
                }
                MTLFXSpatialScalerDescriptor* d = [MTLFXSpatialScalerDescriptor new];
                d.colorTextureFormat = kColorFormat;
                d.outputTextureFormat = kColorFormat;
                d.inputWidth = picture.w;
                d.inputHeight = picture.h;
                d.outputWidth = out_w;
                d.outputHeight = out_h;
                // the picture is in the display's gamma, as the game draws it: perceptual
                d.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
                const auto made_at = PerfClock::now();
                id<MTLFXSpatialScaler> scaler = [d newSpatialScalerWithDevice:device_];
                LOGR("metal: MetalFX's spatial scaler made in %.1f ms", PerfMs(made_at));
                if (!scaler) {
                    LOGR("metal: MetalFX's spatial scaler could not be made for %ux%u to %ux%u", picture.w, picture.h,
                         out_w, out_h);
                    mfx_failed_ = true;
                    return false;
                }
                Image out;
                out.w = out_w;
                out.h = out_h;
                out.kind = kView2D;
                out.tex = NewTexture(MTLTextureType2D, kColorFormat, out_w, out_h, 1, 1,
                                     scaler.outputTextureUsage | MTLTextureUsageShaderRead, MTLStorageModePrivate);
                if (!out.tex) return false;
                mfx_out_ = std::move(out);
                mfx_scaler_ = scaler;
                mfx_in_w_ = picture.w;
                mfx_in_h_ = picture.h;
            }
            id<MTLFXSpatialScaler> scaler = mfx_scaler_;
            if ((picture.tex.usage & scaler.colorTextureUsage) != scaler.colorTextureUsage ||
                picture.tex.pixelFormat != kColorFormat)
                return false;
            const int bucket_was = gpu_bucket_;
            SetBucket(2);
            EndEncoder();
            scaler.colorTexture = picture.tex;
            scaler.outputTexture = mfx_out_.tex;
            [scaler encodeToCommandBuffer:Cmd()];
            SetBucket(bucket_was);
            NoteMfxBias(picture, out_h);
            mfx_out_.fur_frame = picture.fur_frame;
            return true;
        }
        return false;
    }
    // ---- MetalFX's temporal scaler. It wants, besides the picture at the render size, its depth and the motion of every
    // pixel (where it was in the picture before, less where it is, in pixels) and the sub-pixel jitter the 3D was drawn
    // with. The jitter moves the viewport of the frame's 3D draws (Draw); the depth is kept as the 3D leaves it, at the
    // first 2D drawn over it (TrackMfx); and the motion is written by the 3D draws themselves into a second output
    // (MotionInDraw), the pixels none wrote filled in from the depth and the camera (MfxResolveVelocity). With the game's frame generation each
    // picture it draws again has a jitter, depth and motion of its own, and all go through the scaler at Present
    // (MfxScaleKept)
    bool MfxOn() {
        if (mfx_on_frame_ == frame_) return mfx_on_;
        mfx_on_frame_ = frame_;
        mfx_on_ = false;
        if (mfx_t_failed_ || !queue_ || (app::Get().upscaler != "metalfx_temporal" && !MfxFgWanted()))
            return false;
        if (@available(macOS 13.0, *)) {
            if (mfx_t_supported_ < 0) {
                mfx_t_supported_ = [MTLFXTemporalScalerDescriptor supportsDevice:device_] ? 1 : 0;
                if (!mfx_t_supported_) LOGR("metal: MetalFX's temporal scaler is not supported on this device");
            }
            mfx_on_ = mfx_t_supported_ == 1;
        }
        return mfx_on_;
    }
    static float Halton(uint32_t i, uint32_t base) {
        float f = 1, r = 0;
        for (; i; i /= base) {
            f /= float(base);
            r += f * float(i % base);
        }
        return r;
    }
    // XBE_MFX_FLIP: letters x and y turn the jitter handed to the scaler round on that axis (its sign convention is
    // the one thing the docs leave open), X and Y the motion's
    // XBE_MFX_SKIP: letters to leave out for finding what costs what: m the motion draws, t the temporal scaler, f the
    // frame interpolator, j the jitter handed to the interpolator (the GPU line of the log says what each saves)
    static bool MfxSkip(char c) {
        static const char* e = diag::Env("XBE_MFX_SKIP");
        return e && std::strchr(e, c);
    }
    static const char* MfxFlip() {
        static const char* e = diag::Env("XBE_MFX_FLIP");
        return e ? e : "";
    }
    // the picture's 3D moved by this much, in host pixels: the next point of Halton's (2, 3) a picture drawn (each
    // frame, and each picture frame generation draws again: MfxNextJitter), within half a pixel each way
    std::array<float, 2> MfxJitter() const { return mfx_jitter_; }
    // none without the temporal scaler (MetalFX frame generation at the render size: the pictures shown as drawn)
    void MfxNextJitter() {
        const uint32_t i = ++mfx_jitter_i_ % mfx_phases_ + 1;
        mfx_jitter_ = MfxScales() ? std::array<float, 2>{Halton(i, 2) - 0.5f, Halton(i, 3) - 0.5f}
                                  : std::array<float, 2>{};
    }
    // the temporal scaler upscales the pictures (the upscaler metalfx_temporal); else MetalFX frame generation
    // interpolates the pictures as drawn, at the render size, and they are upscaled as any other
    bool MfxScales() const { return app::Get().upscaler == "metalfx_temporal" && !mfx_t_failed_; }
    // a draw's place in the frame, noted: the 3D draws' target and depth, and the first 2D after them takes the depth
    void TrackMfx(const State& s, bool flat, const Image* rt, bool hud) {
        if (!rt || rt->guest.w != guest_frame_.w || rt->guest.h != guest_frame_.h) return;
        if (!flat) {
            if (s.rs[kRsZEnable] && !hud) {
                MfxView(s);
                mfx_rs_ = s.rt;
                mfx_zs_ = s.zs;
                mfx_z_ = true;
                if (mfx_kept_) mfx_late_ = true;  // 3D after it was kept: kept again at the next 2D
            }
        }
        // the 2D begins at the first flat draw, or a perspective one without a depth test (a menu's title is geometry
        // in the 3D's projection: left out, it was in the scaler's picture and the interpolator doubled it)
        if ((flat || !(s.rs[kRsZEnable] && !hud)) && mfx_z_ && s.rt.data == mfx_rs_.data && (!mfx_kept_ || mfx_late_)) {
            MfxKeepDepth();
            if (mfx_kept_ && !mfx_late_) MfxKeepHudless();
        }
    }
    // the frame's target as the 3D left it, kept at the draw about to begin its 2D (the one the HUD is drawn again from)
    void MfxKeepHudless() {
        if (replaying_) return;  // (MetalFX frame generation's alone, which draws nothing again)
        mfx_hud_from_ = UINT32_MAX;
        mfx_hud_unsafe_ = false;
        static const bool off = [] {
            const char* e = diag::Env("XBE_MFX_HUD");
            return e && *e == '0';
        }();
        if (off || mfx_hud_off_) return;  // (hud_draw_ is set at Present, after the draws)
        auto ri = targets_.find(ResourceKey(mfx_rs_.data, false));
        if (ri == targets_.end()) return;
        Image& rt = ri->second;
        if (!MfxTarget(mfx_hudless_, kColorFormat, rt.w, rt.h)) return;
        Resolve(rt);
        if (!rt.tex || rt.tex.pixelFormat != kColorFormat) return;
        CopyWhole(rt, mfx_hudless_);
        mfx_hud_from_ = mfx_hud_at_;
        // the post effects (SMAA, grain, occlusion, outlines) run over the copy where they haven't over the frame yet:
        // TrackPost runs them at a flat draw reading no target, which can come after the 2D's start (or at Present),
        // and the pictures shown are made from this copy. Not by taking it again once they ran: the 2D drawn by then
        // went through the interpolator with the 3D (menu text ghosted). The frame's own run stays due
        if (!post_done_ && PostWanted()) {
            mfx_hudless_.data = rt.data;
            mfx_hudless_.guest = rt.guest;
            const bool post_was = post_done_, occlusion_was = occlusion_done_;
            ApplyPost(mfx_hudless_);
            post_done_ = post_was;
            occlusion_done_ = occlusion_was;
        }
    }
    // the hudless copy taken again after the depth of field composite (mfx_dof_rekeep_), the HUD drawn again from from
    void MfxKeepAfterDof(uint32_t from) {
        if (!std::exchange(mfx_dof_rekeep_, false)) return;
        MfxKeepHudless();
        if (mfx_hud_from_ != UINT32_MAX) mfx_hud_from_ = from;
    }
    // the camera of a 3D draw, as Vulkan's TrackView reads it from the view constants (a perspective projection only)
    void MfxView(const State& s) {
        const ViewConstants& vc = g_view_constants;
        if (vc.viewport < 0 || !(s.vs_handle & 1) || s.zscale == 0) return;
        const auto& v0 = s.vsc[size_t(vc.viewport)];
        const auto& v1 = s.vsc[size_t(vc.viewport + 1)];
        std::array<float, 4> pr[4];
        for (int i = 0; i < 4; i++) pr[i] = s.vsc[size_t(vc.projection + i)];
        const bool perspective = pr[0][0] != 0 && pr[0][1] == 0 && pr[1][0] == 0 && pr[1][1] != 0 && pr[2][0] == 0 &&
                                 pr[2][1] == 0 && pr[2][3] != 0 && pr[3][0] == 0 && pr[3][1] == 0 && pr[3][2] == -1 &&
                                 pr[3][3] == 0 && v0[0] != 0 && v0[1] != 0 && v0[2] != 0;
        if (!perspective) return;
        if (mfx_view_frame_ != frame_) mfx_view_ok_ = mfx_view_many_ = false;
        if (mfx_view_ok_ && (v0 != mfx_vp_[0] || v1 != mfx_vp_[1])) mfx_view_many_ = true;
        mfx_view_frame_ = frame_;
        mfx_vp_[0] = v0, mfx_vp_[1] = v1;
        std::copy(pr, pr + 4, mfx_pr_);
        mfx_view_ok_ = true;
        const float A = (v1[2] - v0[2] * pr[2][2]) / s.zscale, B = v0[2] * pr[2][3] / s.zscale;
        mfx_depth_ab_[0] = A, mfx_depth_ab_[1] = B;
        const float vx = 1.0f / std::fabs(pr[0][0]), vy = 1.0f / std::fabs(pr[1][1]);
        if (std::fabs(A) > 1e-9f && A < 1.0f && B != 0) {
            const float n = std::fabs(B / A), f = std::fabs(B / (1.0f - A));
            if (f > n * 1.01f) {
                mfx_near_ = n;
                mfx_far_ = f;
            }
        }
        mfx_fov_y_ = 2.0f * std::atan(vy);
        mfx_aspect_ = vx / std::max(vy, 1e-6f);
    }
    void MfxKeepDepth() {
        auto zi = targets_.find(ResourceKey(mfx_zs_.data, true));
        auto ri = targets_.find(ResourceKey(mfx_rs_.data, false));
        if (zi == targets_.end() || ri == targets_.end()) return;
        Image& z = zi->second;
        const Image& rt = ri->second;
        if (!z.tex || z.w != rt.w || z.h != rt.h) return;
        if (!HasTexture(mfx_depth_) || mfx_depth_.w != z.w || mfx_depth_.h != z.h) {
            Image next;
            next.w = z.w;
            next.h = z.h;
            next.depth = true;
            if (!CreateTargetImage(next)) return;
            mfx_depth_ = std::move(next);
        }
        Resolve(z);
        if (!PreserveDepth(z, mfx_depth_)) return;
        mfx_rt_data_ = rt.data;
        mfx_kept_ = true;
        mfx_late_ = false;
    }
    // a colour target of a format of its own, cleared, made again only when the size changes
    bool MfxTarget(Image& im, MTLPixelFormat format, uint32_t w, uint32_t h) {
        if (HasTexture(im) && im.w == w && im.h == h) return true;
        Image next;
        next.w = w;
        next.h = h;
        next.kind = kView2D;
        next.tex = NewTexture(MTLTextureType2D, format, w, h, 1, 1,
                              MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, MTLStorageModePrivate);
        if (!next.tex) return false;
        ClearNew(next);
        im = std::move(next);
        return true;
    }
    // MetalFX's output is the screen, as FSR 3's and DLSS's: the quality setting picks the render size under it
    // (UpscalePercent). XBE_MFX_OUT=<percent> makes it that share of the screen instead, for measuring what the scaler
    // and the interpolator cost by their pixels (the picture then stretched to the screen by EASU and RCAS)
    static float MfxOutScale() {
        static const char* e = diag::Env("XBE_MFX_OUT");
        return e ? std::clamp(float(std::atof(e)), 25.0f, 100.0f) / 100.0f : 1.0f;
    }
    // the temporal scaler's output: the screen (a game picture larger than it, the picture's size: anti-aliased, the
    // final pass bringing it down)
    bool MfxPlace(Image& picture, const Viewport& vp, uint32_t& out_w, uint32_t& out_h) {
        const float k = MfxOutScale() * app::ResolutionShare();  // borderless at a resolution: its size
        out_w = std::max(RenderSize(vp.w * k), picture.w);
        out_h = std::max(RenderSize(vp.h * k), picture.h);
        return true;
    }
    // the most the temporal scaler upscales by on this device, output over input (0: not known): the device's scale
    // factors are the upscale's (a least of 1 is no upscaling), not a share of the output
    float MfxMostScale() {
        static float most = -1.0f;
        if (most < 0.0f && device_) {
            most = 0.0f;
            float least = 0.0f;
            if (@available(macOS 14.0, *)) {
                least = [MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:device_];
                most = [MTLFXTemporalScalerDescriptor supportedInputContentMaxScaleForDevice:device_];
            }
            LOGR("metal: MetalFX's temporal scaler upscales by %.2f to %.2f on this device", least, most);
            g_metalfx_max_upscale.store(most, std::memory_order_relaxed);
        }
        return std::max(most, 0.0f);
    }
    // the picture upscaled by the temporal scaler into mfx_t_out_, the viewport's size; false (nothing done) where
    // there is no motion for it (the spatial scaler is the next try)
    bool DrawMetalFxTemporal(Image& picture, const Viewport& vp) {
        if (MfxOn()) MfxResolveVelocity(std::max(Pictures(), 1u) - 1);  // (the picture's draws wrote it, not yet finished)
        if (!MfxOn() || MfxSkip('t') || mfx_velocity_frame_ != frame_ || !HasTexture(mfx_velocity_) || !HasTexture(mfx_depth_r32_) ||
            picture.w != mfx_velocity_.w || picture.h != mfx_velocity_.h)
            return false;
        uint32_t out_w = 0, out_h = 0;
        if (!MfxPlace(picture, vp, out_w, out_h)) return false;
        // the scaler makes none past the most it upscales by: the output is held to that (a lower render scale had it not
        // made at all, and the setting could not be chosen again)
        if (const float most = MfxMostScale(); most >= 1.0f) {
            out_w = std::max(picture.w, std::min(out_w, uint32_t(float(picture.w) * most)));
            out_h = std::max(picture.h, std::min(out_h, uint32_t(float(picture.h) * most)));
        }
        if (@available(macOS 13.0, *)) {
            if (!mfx_temporal_ || mfx_t_in_w_ != picture.w || mfx_t_in_h_ != picture.h || mfx_t_out_w_ != out_w ||
                mfx_t_out_h_ != out_h) {
                mfx_temporal_ = nil;
                mfx_t_out_ = Image{};
                MTLFXTemporalScalerDescriptor* d = [MTLFXTemporalScalerDescriptor new];
                d.colorTextureFormat = kColorFormat;
                d.depthTextureFormat = MTLPixelFormatR32Float;
                d.motionTextureFormat = MTLPixelFormatRG16Float;
                d.outputTextureFormat = kColorFormat;
                d.inputWidth = picture.w;
                d.inputHeight = picture.h;
                d.outputWidth = out_w;
                d.outputHeight = out_h;
                d.autoExposureEnabled = YES;
                // its fast pipelines compiled before it returns, not in the background with a slower interim scaler
                // meanwhile: the frame interpolator is made from it (MfxFrameGenerate) right after
                d.requiresSynchronousInitialization = YES;
                const auto made_at = PerfClock::now();
                id<MTLFXTemporalScaler> scaler = [d newTemporalScalerWithDevice:device_];
                LOGR("metal: MetalFX's temporal scaler made in %.1f ms: %ux%u in, %ux%u out (window picture %.0fx%.0f, MetalFX size %.0f%%)", PerfMs(made_at),
                     picture.w, picture.h, out_w, out_h, vp.w, vp.h, MfxOutScale() * 100.0f);
                if (!scaler) {
                    LOGR("metal: MetalFX's temporal scaler could not be made for %ux%u to %ux%u", picture.w, picture.h,
                         out_w, out_h);
                    mfx_t_failed_ = true;
                    g_metalfx_temporal_failed.store(true, std::memory_order_relaxed);
                    mfx_on_frame_ = UINT64_MAX;
                    return false;
                }
                const auto fits = [](id<MTLTexture> t, MTLTextureUsage need) {
                    return (t.usage & need) == need;
                };
                if (!fits(mfx_depth_r32_.tex, scaler.depthTextureUsage) ||
                    !fits(mfx_velocity_.tex, scaler.motionTextureUsage) ||
                    !fits(picture.tex, scaler.colorTextureUsage)) {
                    LOGR("metal: MetalFX's temporal scaler wants other texture usage than the targets have");
                    mfx_t_failed_ = true;
                    g_metalfx_temporal_failed.store(true, std::memory_order_relaxed);
                    mfx_on_frame_ = UINT64_MAX;
                    return false;
                }
                Image out;
                out.w = out_w;
                out.h = out_h;
                out.kind = kView2D;
                out.tex = NewTexture(MTLTextureType2D, kColorFormat, out_w, out_h, 1, 1,
                                     scaler.outputTextureUsage | MTLTextureUsageShaderRead, MTLStorageModePrivate);
                if (!out.tex) return false;
                mfx_t_out_ = std::move(out);
                mfx_temporal_ = scaler;
                mfx_t_in_w_ = picture.w;
                mfx_t_in_h_ = picture.h;
                mfx_t_out_w_ = out_w;
                mfx_t_out_h_ = out_h;
                {
                    const float ratio = float(out_h) / float(std::max(picture.h, 1u));
                    mfx_phases_ = std::clamp(uint32_t(std::lround(8.0f * ratio * ratio)), 8u, 72u);
                }
                mfx_reset_ = true;
            }
            id<MTLFXTemporalScaler> scaler = mfx_temporal_;
            // no picture scaled just before this one (a menu, a pause): no history
            if (mfx_scaled_frame_ != frame_ && mfx_scaled_frame_ + 1 != frame_) mfx_reset_ = true;
            const char* flip = MfxFlip();
            const auto jitter = MfxJitter();
            const int bucket_was = gpu_bucket_;
            SetBucket(2);
            EndEncoder();
            scaler.colorTexture = picture.tex;
            scaler.depthTexture = mfx_depth_r32_.tex;
            scaler.motionTexture = mfx_velocity_.tex;
            scaler.outputTexture = mfx_t_out_.tex;
            scaler.inputContentWidth = picture.w;
            scaler.inputContentHeight = picture.h;
            scaler.jitterOffsetX = std::strchr(flip, 'x') ? -jitter[0] : jitter[0];
            scaler.jitterOffsetY = std::strchr(flip, 'y') ? -jitter[1] : jitter[1];
            // the velocity is in UV units, where a pixel was less where it is, y down: the scaler's, in pixels
            scaler.motionVectorScaleX = (std::strchr(flip, 'X') ? -1.0f : 1.0f) * float(picture.w);
            scaler.motionVectorScaleY = (std::strchr(flip, 'Y') ? -1.0f : 1.0f) * float(picture.h);
            scaler.reset = mfx_reset_;
            scaler.depthReversed = NO;
            [scaler encodeToCommandBuffer:MfxProbe(Cmd(), "temporal scaler")];
            SetBucket(bucket_was);
            mfx_reset_ = false;
            mfx_scaled_frame_ = frame_;
            NoteMfxBias(picture, out_h);
            mfx_t_out_.fur_frame = picture.fur_frame;
            return true;
        }
        return false;
    }
    // frame generation by MetalFX (app::Settings::frame_generator "metalfx"): two pictures a frame (it makes the one
    // between), the temporal scaler's pictures its input, so the 3D is jittered and its motion drawn whatever the
    // upscaler setting says. The game draws once a frame meanwhile (Pictures)
    // MetalFX's temporal scaler anti-aliases the picture itself (by accumulating), so neither MSAA nor SMAA is added
    // under it; the spatial scaler and MetalFX frame generation without the temporal one leave them to the settings
public:
    // (public: targets.h and post_effects.h ask it from outside the class, where a private one read as missing)
    bool UpscalerOwnsAa() {
        const std::string& u = app::Get().upscaler;
        return u == "metalfx_temporal" && !mfx_t_failed_;  // (failed: the spatial one stands in)
    }
    // the render size where MetalFX's temporal scaler runs (the upscaler metalfx_temporal, with frame generation by
    // MetalFX or the game or without; MetalFX frame generation without it works at the render size setting's) as a
    // share of the screen: the quality setting's, as FSR 3's (app::Settings::upscaler_quality: Native AA 1x,
    // Quality 1.5x, Balanced 1.7x, Performance 2x, Ultra performance 3x; Custom upscaler_percent). 0 elsewhere: the
    // render size setting. Settings only (not a capture or a minimised window), so the targets aren't remade by them
    float UpscalePercent() const {
        const app::Settings& set = app::Get();
        if (set.upscaler != "metalfx_temporal" || mfx_t_failed_) return 0.0f;
        float percent;
        if (set.upscaler_quality >= 5) {
            percent = float(std::clamp<uint32_t>(set.upscaler_percent, 10, 100));
        } else {
            constexpr float kRatios[] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f};
            percent = 100.0f / kRatios[set.upscaler_quality];
        }
        // not past the most the scaler upscales by (the output a share of the screen, MfxOutScale)
        const float most = const_cast<MetalBackend*>(this)->MfxMostScale();
        return most >= 1.0f ? std::max(percent, 100.0f * MfxOutScale() / most) : percent;
    }

private:
    bool MfxFgWanted() {
        const app::Settings& set = app::Get();
        if (mfx_fg_failed_ || !queue_ || set.frame_generator != "metalfx" || set.frame_generation != 2 ||
            g_capture.load() || (window_ && (SDL_GetWindowFlags(window_) & SDL_WINDOW_MINIMIZED)))
            return false;
        return MfxFgSupported();
    }
    // whether this device and system have the interpolator (and the temporal scaler it builds on), asked once
    bool MfxFgSupported() {
        if (mfx_fg_supported_ < 0) {
            mfx_fg_supported_ = 0;
            if (@available(macOS 26.0, *)) {
                mfx_fg_supported_ = [MTLFXFrameInterpolatorDescriptor supportsDevice:device_] &&
                                            [MTLFXTemporalScalerDescriptor supportsDevice:device_]
                                        ? 1
                                        : 0;
            }
            if (!mfx_fg_supported_) LOGR("metal: MetalFX's frame interpolation is not supported here (macOS 26 and a GPU with it)");
            g_mfx_fg_state = mfx_fg_supported_ ? 1 : 3;
        }
        return mfx_fg_supported_ == 1;
    }
    // a colour image of the size, its texture with at least this usage, made anew when either differs
    bool MfxFgImage(Image& im, uint32_t w, uint32_t h, MTLTextureUsage need) {
        need |= MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        if (HasTexture(im) && im.w == w && im.h == h && (im.tex.usage & need) == need) return true;
        Image next;
        next.w = w;
        next.h = h;
        next.kind = kView2D;
        next.tex = NewTexture(MTLTextureType2D, kColorFormat, w, h, 1, 1, need, MTLStorageModePrivate);
        if (!next.tex) return false;
        ClearNew(next);
        im = std::move(next);
        return true;
    }
    // Present's step with frame generation on: the frame's picture upscaled by the temporal scaler, the one between it
    // and the frame before made from them, and both kept as the frame's pictures (generated_[0] first, [1] its own),
    // for ShowFrame to show on its schedule. Nothing kept (the frame shown alone) where the scaler had no motion, and
    // the picture between left out with no frame before it
    // the frame's draws from mfx_hud_from_ on drawn again onto picture (the output's size), which stands in for the
    // frame's target meanwhile
    bool MfxDrawHud(Image& picture, uint32_t slot) {
        auto it = targets_.find(ResourceKey(mfx_rs_.data, false));
        if (it == targets_.end() || !picture.tex || !hud_draw_) return false;
        Image* t = &it->second;
        Image stand;
        stand.tex = picture.tex;
        stand.kind = picture.kind;
        stand.w = picture.w;
        stand.h = picture.h;
        stand.data = t->data;
        stand.guest = t->guest;
        stand.surface = t->surface;
        stand.drawn = true;
        stand.epoch = t->epoch;  // as current as the target it stands in for: nothing of guest memory is put into it
        stand.signature = t->signature;
        stand.frame = t->frame;
        stand.palette_hash = t->palette_hash;
        EndEncoder();
        std::swap(*t, stand);
        const bool was = std::exchange(replaying_, true);
        hud_replay_ = true;
        const bool done = hud_draw_(hud_self_, slot, mfx_hud_from_, mfx_hud_n_, false);
        hud_replay_ = false;
        replaying_ = was;
        EndEncoder();
        std::swap(*t, stand);
        return done;
    }
    // the command buffer MetalFX encodes what (the scaler, the interpolator) into: a stand-in that notes its work
    // (mfxprobe) on the frames probed (XBE_PERF: the 120th, 180th and 240th pictures between, after the warm-up; the scaler
    // in the same frames), the buffer itself otherwise
    uint32_t mfx_probe_seen_ = 0, mfx_probe_done_ = 0;
    id<MTLCounterSampleBuffer> mfx_probe_samples_ = nil;
    bool MfxProbeFrame() const {
        static const char* e = diag::Env("XBE_MFX_PROBE");
        return diag::Perf() && !(e && e[0] == '0') && mfx_probe_done_ < 3 &&
               mfx_probe_seen_ == 120 + 60 * mfx_probe_done_;  // (a second apart: each probe's samples resolved first)
    }
    id<MTLCommandBuffer> MfxProbe(id<MTLCommandBuffer> real, const char* what) {
        if (!MfxProbeFrame()) return real;
        if (!mfx_probe_samples_) {
            id<MTLCounterSet> set = nil;
            for (id<MTLCounterSet> c in device_.counterSets)
                if ([c.name isEqualToString:MTLCommonCounterSetTimestamp]) set = c;
            if (set && [device_ supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
                MTLCounterSampleBufferDescriptor* d = [[MTLCounterSampleBufferDescriptor alloc] init];
                d.counterSet = set;
                d.storageMode = MTLStorageModeShared;
                d.sampleCount = 1024;
                d.label = @"MetalFX probe timestamps";
                mfx_probe_samples_ = [device_ newCounterSampleBufferWithDescriptor:d error:nil];
            }
            if (!mfx_probe_samples_) LOGR("metal mfx probe: no timestamps here (the encoders are listed without times)");
        }
        auto log = std::make_shared<mfxprobe::Log>();
        log->name = what;
        log->frame = (unsigned long long)frame_;
        log->samples = mfx_probe_samples_;
        // the scaler's half, then the interpolator's, of the sample buffer
        const NSUInteger first = std::strcmp(what, "interpolator") ? 0 : 512;
        log->next = first;
        log->capacity = first + 512;
        MTLTimestamp cpu0 = 0, gpu0 = 0;
        [device_ sampleTimestamps:&cpu0 gpuTimestamp:&gpu0];
        id<MTLDevice> device = device_;
        LOGR("metal mfx probe: frame %llu: %s encoded through a stand-in command buffer", log->frame, what);
        [real addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
            MTLTimestamp cpu1 = 0, gpu1 = 0;
            [device sampleTimestamps:&cpu1 gpuTimestamp:&gpu1];
            const double ns = gpu1 > gpu0 && cpu1 > cpu0 ? double(cpu1 - cpu0) / double(gpu1 - gpu0) : 1.0;
            const MTLCounterResultTimestamp* t = nullptr;
            NSData* data = nil;
            if (log->samples && log->next > first) {
                data = [log->samples resolveCounterRange:NSMakeRange(first, log->next - first)];
                if (data && data.length >= (log->next - first) * sizeof(MTLCounterResultTimestamp))
                    t = static_cast<const MTLCounterResultTimestamp*>(data.bytes);
            }
            const auto at = [&](NSUInteger i) -> uint64_t {
                if (!t || i == NSUIntegerMax || i < first || i >= log->next) return 0;
                const uint64_t v = t[i - first].timestamp;
                return v == MTLCounterErrorValue ? 0 : v;
            };
            uint64_t lo = UINT64_MAX, hi = 0, prev_end = 0;
            double busy = 0, gaps = 0;
            for (const auto& p : log->passes) {
                const uint64_t a = at(p.sample), b = p.sample == NSUIntegerMax ? 0 : at(p.sample + 1);
                if (a && b > a) {
                    lo = std::min(lo, a);
                    hi = std::max(hi, b);
                    busy += double(b - std::max(a, std::min(prev_end, b)));
                    if (prev_end && a > prev_end) gaps += double(a - prev_end);
                    prev_end = std::max(prev_end, b);
                }
            }
            std::string calls;
            for (const auto& [k, n] : log->calls) calls += " " + k + (n > 1 ? " x" + std::to_string(n) : "");
            LOGR("metal mfx probe: frame %llu %s: %zu encoders, %zu pipelines, first start to last end %.2f ms, in "
                 "encoders %.2f ms, between them %.2f ms, the buffer %.2f ms (%s) | other calls:%s",
                 log->frame, log->name.c_str(), log->passes.size(), log->pipes.size(),
                 hi > lo ? double(hi - lo) * ns / 1e6 : 0.0, busy * ns / 1e6, gaps * ns / 1e6,
                 (buffer.GPUEndTime - buffer.GPUStartTime) * 1e3, buffer.error ? "failed" : "ok",
                 calls.empty() ? " none" : calls.c_str());
            uint64_t before = 0;
            for (size_t i = 0; i < log->passes.size(); i++) {
                const auto& p = log->passes[i];
                const uint64_t a = at(p.sample), b = p.sample == NSUIntegerMax ? 0 : at(p.sample + 1);
                std::string grids, tex, other;
                for (const auto& [k, n] : p.grids)
                    grids += (grids.empty() ? "" : "; ") + k + (n > 1 ? " x" + std::to_string(n) : "");
                for (const auto& k : p.textures) tex += (tex.empty() ? "" : ", ") + k;
                for (const auto& [k, n] : p.other) other += " " + k + (n > 1 ? " x" + std::to_string(n) : "");
                // (end after the one before's end: the time it added, where its start sample is early, as a
                // render pass with no vertex stage)
                LOGR("metal mfx probe:   %zu %s [%s] %.3f ms, ends %.3f ms after the one before (gap before %.3f): %u "
                     "dispatches %.2fM threads, %u draws | %s | textures %s |%s",
                     i, p.kind.c_str(), p.group.c_str(), a && b > a ? double(b - a) * ns / 1e6 : -1.0,
                     before && b > before ? double(b - before) * ns / 1e6 : -1.0,
                     before && a > before ? double(a - before) * ns / 1e6 : 0.0, p.dispatches, p.threads / 1e6, p.draws,
                     grids.c_str(), tex.c_str(), other.c_str());
                if (b) before = std::max(before, b);
            }
            log->keep = nil;  // the stand-ins let go (they hold the log)
        }];
        XbeMfxCmdProbe* probe = [XbeMfxCmdProbe alloc];
        probe->target_ = real;
        probe->log_ = log;
        [log->keep addObject:probe];
        return (id<MTLCommandBuffer>)probe;
    }
    // the log says when the reason a frame went out as one picture changes (XBE_PERF)
    void MfxFgWhy(const char* why) {
        // (the first changes of it are in the log without XBE_PERF: why a frame came out as one picture)
        if ((!diag::Perf() && mfx_fg_why_n_ >= 24) || mfx_fg_why_n_ >= 400 || mfx_fg_last_why_ == why) return;
        mfx_fg_last_why_ = why;
        mfx_fg_why_n_++;
        LOGR("metal mfx: frame %llu: %s", (unsigned long long)frame_, why);
    }
    std::string mfx_fg_last_why_;
    std::string mfx_fg_why_text_;
    uint32_t mfx_fg_why_n_ = 0;
    void MfxFrameGenerate(Image& image) {
        mfx_fg_shown_ = false;
        if (!MfxFgWanted()) return MfxFgWhy("one picture: generator off or frame_generation is not 2 (or captured, minimised, unsupported)");
        if (!MfxOn() || !queue_) return MfxFgWhy("one picture: the temporal scaler is off this frame");
        if (@available(macOS 26.0, *)) {
            const auto vp = PictureViewport();
            // the 3D alone through the scaler and the interpolator where the HUD can be drawn again over what they make
            // (and only where the picture shown is the target the 3D was drawn on: a menu that makes its picture in
            // another, from the 3D's, draws its text there, not onto the 3D's)
            const auto front = targets_.find(ResourceKey(mfx_rs_.data, false));
            const bool hud_native = hud_draw_ && mfx_hud_from_ != UINT32_MAX && !mfx_hud_unsafe_ && !mfx_hud_off_ &&
                                    front != targets_.end() && &front->second == &image && HasTexture(mfx_hudless_) &&
                                    mfx_hudless_.w == image.w && mfx_hudless_.h == image.h;
            // (the interpolator's colour is the scaler's output, at the output's size: given the render size's, its picture
            // came out in the top left corner)
            Image& input = hud_native ? mfx_hudless_ : image;
            // with the temporal scaler (the upscaler metalfx_temporal) the interpolator takes its output, at the
            // screen's size; without, the picture as drawn, at the render size, and both pictures are upscaled as any
            // other when shown. Its cost follows its pixels (an optical flow over them: 11 ms at 2922x1898 on an M3)
            const bool scales = MfxScales();
            if (scales && !DrawMetalFxTemporal(input, vp))
                return MfxFgWhy("one picture: no motion or depth for the temporal scaler this frame (or the sizes differ)");
            const bool was_live = mfx_vel_live_;
            if (!scales) MfxResolveVelocity(0);
            if (!scales && (mfx_velocity_frame_ != frame_ || !HasTexture(mfx_velocity_) || !HasTexture(mfx_depth_r32_) ||
                            input.w != mfx_velocity_.w || input.h != mfx_velocity_.h)) {
                // what the check saw, so a frame that fails says which part
                char why[320];
                std::snprintf(why, sizeof(why),
                              "one picture: no motion or depth this frame: velocity drawn %d (frame %lld of %lld, target %X), "
                              "depth kept %d (late %d, z seen %d), velocity %ux%u %s, depth copy %ux%u %s, depth %ux%u %s, "
                              "picture %ux%u (hudless %d, %ux%u), the 3D's target %X",
                              was_live, (long long)mfx_vel_frame_, (long long)frame_, mfx_vel_target_, mfx_kept_, mfx_late_,
                              mfx_z_, mfx_velocity_.w, mfx_velocity_.h, HasTexture(mfx_velocity_) ? "ok" : "none",
                              mfx_depth_r32_.w, mfx_depth_r32_.h, HasTexture(mfx_depth_r32_) ? "ok" : "none", mfx_depth_.w,
                              mfx_depth_.h, HasTexture(mfx_depth_) ? "ok" : "none", input.w, input.h, int(hud_native),
                              mfx_hudless_.w, mfx_hudless_.h, mfx_rs_.data);
                mfx_fg_why_text_ = why;
                return MfxFgWhy(mfx_fg_why_text_.c_str());
            }
            const uint32_t in_w = mfx_velocity_.w, in_h = mfx_velocity_.h;
            const uint32_t out_w = scales ? mfx_t_out_.w : in_w, out_h = scales ? mfx_t_out_.h : in_h;
            const bool new_scaler = !mfx_fg_ || mfx_fg_in_w_ != in_w || mfx_fg_in_h_ != in_h ||
                                    mfx_fg_out_w_ != out_w || mfx_fg_out_h_ != out_h || mfx_fg_scales_ != scales;
            if (new_scaler) {
                mfx_fg_ = nil;
                MTLFXFrameInterpolatorDescriptor* d = [MTLFXFrameInterpolatorDescriptor new];
                d.scaler = scales ? mfx_temporal_ : nil;
                d.colorTextureFormat = kColorFormat;
                d.outputTextureFormat = kColorFormat;
                d.depthTextureFormat = MTLPixelFormatR32Float;
                d.motionTextureFormat = MTLPixelFormatRG16Float;
                d.uiTextureFormat = MTLPixelFormatInvalid;
                d.inputWidth = in_w;
                d.inputHeight = in_h;
                d.outputWidth = out_w;
                d.outputHeight = out_h;
                const auto made_at = PerfClock::now();
                id<MTLFXFrameInterpolator> made = [d newFrameInterpolatorWithDevice:device_];
                LOGR("metal: MetalFX's frame interpolator made in %.1f ms", PerfMs(made_at));
                if (!made) {
                    LOGR("metal: MetalFX's frame interpolator could not be made for %ux%u to %ux%u", in_w, in_h, out_w,
                         out_h);
                    mfx_fg_failed_ = true;
                    g_mfx_fg_state = 2;
                    return;
                }
                const auto fits = [](id<MTLTexture> t, MTLTextureUsage need) { return (t.usage & need) == need; };
                if (!fits(mfx_depth_r32_.tex, made.depthTextureUsage) || !fits(mfx_velocity_.tex, made.motionTextureUsage)) {
                    LOGR("metal: MetalFX's frame interpolator wants other texture usage than the targets have");
                    mfx_fg_failed_ = true;
                    g_mfx_fg_state = 2;
                    return;
                }
                mfx_fg_ = made;
                mfx_fg_in_w_ = in_w;
                mfx_fg_in_h_ = in_h;
                mfx_fg_out_w_ = out_w;
                mfx_fg_out_h_ = out_h;
                mfx_fg_scales_ = scales;
                LOGR("metal: MetalFX's frame interpolator works at %ux%u (%s)", out_w, out_h,
                     scales ? "the temporal scaler's output" : "the render size, the pictures upscaled when shown");
                mfx_fg_frame_ = UINT64_MAX;
                g_mfx_fg_state = 1;
            }
            id<MTLFXFrameInterpolator> fi = mfx_fg_;
            // the picture as drawn, in a texture of the usage the interpolator's colour wants
            if (!scales) {
                if (!MfxFgImage(mfx_fg_in_, in_w, in_h, fi.colorTextureUsage))
                    return MfxFgWhy("one picture: the picture's copy could not be made");
                CopyWhole(input, mfx_fg_in_);
                mfx_fg_in_.fur_frame = input.fur_frame;
            }
            Image& cur = scales ? mfx_t_out_ : mfx_fg_in_;
            const bool own = MfxFgImage(generated_[1], cur.w, cur.h, 0) &&
                             MfxFgImage(mfx_prev_, cur.w, cur.h, fi.colorTextureUsage);
            const bool out = MfxFgImage(generated_[0], cur.w, cur.h, fi.outputTextureUsage);
            if (!own) return MfxFgWhy("one picture: the kept picture could not be made");
            const auto now = std::chrono::steady_clock::now();
            float seconds = std::chrono::duration<float>(now - mfx_fg_last_).count();
            if (!(seconds > 0 && seconds < 1)) seconds = 1.0f / 60.0f;
            mfx_fg_last_ = now;
            // generated_[1] still holds the frame before's picture: the one before for this
            const bool between = out && mfx_fg_frame_ + 1 == frame_ && (!scales || mfx_scaled_frame_ == frame_);
            if (between && !MfxSkip('f')) {
                const char* flip = MfxFlip();
                const auto jitter = MfxJitter();
                const int bucket_was = gpu_bucket_;
                SetBucket(3);
                EndEncoder();
                fi.colorTexture = cur.tex;
                fi.prevColorTexture = mfx_prev_.tex;
                fi.depthTexture = mfx_depth_r32_.tex;
                fi.motionTexture = mfx_velocity_.tex;
                fi.outputTexture = generated_[0].tex;
                fi.uiTexture = nil;
                // (its colour is the scaler's output, already without the jitter: XBE_MFX_SKIP=j gives it none, to see
                // whether the offset shifts the two pictures it blends against each other)
                const float jx = MfxSkip('j') ? 0.0f : jitter[0], jy = MfxSkip('j') ? 0.0f : jitter[1];
                fi.jitterOffsetX = std::strchr(flip, 'x') ? -jx : jx;
                fi.jitterOffsetY = std::strchr(flip, 'y') ? -jy : jy;
                fi.motionVectorScaleX = (std::strchr(flip, 'X') ? -1.0f : 1.0f) * float(in_w);
                fi.motionVectorScaleY = (std::strchr(flip, 'Y') ? -1.0f : 1.0f) * float(in_h);
                fi.deltaTime = seconds;
                // the game's projection (MfxView)
                fi.nearPlane = mfx_near_;
                fi.farPlane = mfx_far_;
                fi.fieldOfView = mfx_fov_y_ * (180.0f / 3.14159265f);  // MetalFX takes degrees
                fi.aspectRatio = mfx_aspect_;
                fi.depthReversed = NO;
                fi.shouldResetHistory = NO;  // (the frame before was scaled and kept: `between`)
                [fi encodeToCommandBuffer:MfxProbe(Cmd(), "interpolator")];
                if (MfxProbeFrame()) mfx_probe_done_++;
                mfx_probe_seen_++;
                SetBucket(bucket_was);
            }
            MfxFgWhy(between                         ? "two pictures: the one between made"
                     : !out                          ? "one picture: the picture between could not be made"
                     : mfx_fg_frame_ + 1 != frame_   ? "one picture: no frame before this one (history reset)"
                                                     : "one picture: the interpolator is skipped (XBE_MFX_SKIP)");
            // the frame's own, kept as the one before for the next (without the HUD) and as the picture shown
            SetBucket(6);
            CopyWhole(cur, mfx_prev_);
            CopyWhole(cur, generated_[1]);
            SetBucket(0);
            generated_[1].fur_frame = cur.fur_frame;
            if (hud_native) {
                // the HUD over each picture shown, at the output's size
                SetBucket(5);
                bool drawn = MfxDrawHud(generated_[1], 1);
                if (drawn && between && !MfxSkip('f')) drawn = MfxDrawHud(generated_[0], 0);
                SetBucket(0);
                static bool told = false;
                if (drawn && !std::exchange(told, true))
                    LOGR("metal: the HUD drawn again at the output's size over the upscaled pictures (from draw %u of %u)",
                         mfx_hud_from_, mfx_hud_n_);
                if (!drawn) {
                    mfx_hud_off_ = true;
                    LOGR("metal: the HUD could not be drawn again over the upscaled picture (the frame's draws number "
                         "other than counted?): it goes through the scaler from now on");
                }
            }
            // the 3D, the scalers and the interpolator go now, not when the first picture has a drawable and its time
            CommitAhead();
            mfx_fg_frame_ = frame_;
            mfx_fg_count_ += between && !MfxSkip('f');
            mfx_fg_shown_ = true;
            taken_ = between ? 3u : 2u;
            generated_count_ = 2;
            last_picture_ = 1;
        }
    }
    // the picture drawn onto the window's drawable, then the overlay over it, and shown
    void Display(Image* picture = nullptr, bool count = true) {
        if (!layer_ || !Resize()) return;
        SetBucket(4);
        const int vsync = app::Vsync(app::Get()) ? 1 : 0;
        if (vsync != vsync_) {
            layer_.displaySyncEnabled = vsync != 0;
            vsync_ = vsync;
        }
        if (const bool want = hdr_ok_ && app::Get().hdr; want != hdr_on_) ConfigureHdr(want);
        // a screenshot reads the picture back, from the drawable where it is drawn straight into it
        const bool shot = screenshot::Take();
        if (shot) layer_.framebufferOnly = NO;
        id<CAMetalDrawable> drawable = nil;
        // what the frame encoded so far (its 3D, the scalers) goes to the GPU before the wait for a drawable: that comes
        // only once an earlier picture has left the screen, and the work held behind it started a frame a whole GPU
        // latency late (a frame a multiple of the refresh, 40 FPS at 120 Hz). XBE_METAL_HOLD_COMMIT=1: as before
        CommitAhead();
        {
            PerfScope timing{g_perf.swap};
            drawable = [layer_ nextDrawable];
        }
        if (shot) layer_.framebufferOnly = YES;
        if (!drawable) {
            if (shot) screenshot::Request();
            MLOG(4, "metal: no drawable to show a picture on");
            return;
        }
        screen_ = Image{};
        screen_.tex = drawable.texture;
        screen_.w = uint32_t(drawable.texture.width);
        screen_.h = uint32_t(drawable.texture.height);
        // under HDR the picture is drawn at the window's size as for SDR, into an image the encode pass reads
        const bool hdr = hdr_on_ && MfxTarget(hdr_frame_, kColorFormat, screen_.w, screen_.h);
        Image& canvas = hdr ? hdr_frame_ : screen_;
        SetTargets(&canvas, nullptr);
        const float black[4] = {0, 0, 0, 1};
        ClearTargets(true, black, false, 0, false, 0);
        // the calibration's test pattern instead of the picture, through the same gamma and brightness settings
        const uint32_t calib = g_calibrate.load(std::memory_order_relaxed);
        if (calib) {
            const float p[8] = {float(screen_.w), float(screen_.h), float(calib), float(app::Get().gamma) / 220.0f,
                                float(app::Get().brightness) / 100.0f, 0.0f, 0.0f, 0.0f};
            FullScreenPass(kCalibGlsl, "ps", canvas, ViewportOf(screen_.w, screen_.h), {}, p);
            picture = nullptr;
        } else if (!picture) {
            auto it = targets_.find(shown_);
            if (it != targets_.end()) picture = &it->second;
        }
        const auto vp = PictureViewport();
        MLOG(6, "metal: display: picture %s (%ux%u, %s), screen %ux%u, viewport %.0f,%.0f %.0fx%.0f, %u draws asked, %u issued",
             picture ? "set" : "none", picture ? picture->w : 0, picture ? picture->h : 0,
             picture && picture->tex ? "texture" : "no texture", screen_.w, screen_.h, vp.x, vp.y, vp.w, vp.h,
             draws_since_, issued_draws_);
        draws_since_ = issued_draws_ = 0;
        if (picture && picture->tex && !picture->depth && picture->samples == 1) {
            // MetalFX's upscale (where the picture is smaller than its place) goes through RCAS's sharpening as FSR 1's
            // does, so its sharpness setting and the fade apply to both
            const bool temporal = app::Get().upscaler == "metalfx_temporal";
            const bool metalfx = temporal || app::Get().upscaler == "metalfx";
            // the temporal scaler where the frame's motion was written (MotionInDraw), else the spatial one; a picture
            // the game's frame generation kept, scaled at Present (MfxScaleKept)
            bool prescaled = mfx_fg_shown_ && mfx_fg_scales_ && (picture == &generated_[0] || picture == &generated_[1]);
            for (uint32_t k = 0; k < mfx_slot_out_.size(); k++)
                if (picture == &generated_[k] && (mfx_scaled_mask_ >> k & 1)) {
                    picture = &mfx_slot_out_[k];
                    prescaled = true;
                    break;
                }
            if (metalfx && !prescaled) {
                // (with several pictures a frame the scaler takes each at Present only, in their order)
                if (temporal && Pictures() == 1 && DrawMetalFxTemporal(*picture, vp)) picture = &mfx_t_out_;
                else if (DrawMetalFx(*picture, vp)) picture = &mfx_out_;
            }
            // (the pictures MetalFX frame generation made too, whatever the upscaler setting: they are smaller than the
            // window under Auto/the size setting, and the plain blit below would stretch them bilinearly, unsharpened)
            SetBucket(7);
            // (a picture MetalFX scaled isn't upscaled again by EASU: RCAS takes it at the window's pixels)
            const bool scaled = prescaled || picture == &mfx_t_out_ || picture == &mfx_out_;
            const bool fsr_done = (app::Get().fsr || metalfx || prescaled) && DrawFsr(*picture, canvas, vp, scaled);
            SetBucket(4);
            if (!fsr_done) {
                const float constants[4] = {g_fade.load(), float(app::Get().gamma) / 220.0f,
                                            float(app::Get().brightness) / 100.0f, 0};
                if (!Pass(blit_ps_, canvas, vp, {picture->view()}, constants, sizeof(constants)))
                    MLOG(6, "metal: the picture's pass could not be encoded");
            }
        }
        // the picture as it is here, before the overlay
        id<MTLBuffer> shot_buffer = nil;
        id<MTLCommandBuffer> shot_commands = nil;
        const uint32_t shot_x = uint32_t(std::lround(vp.x)), shot_y = uint32_t(std::lround(vp.y));
        const uint32_t shot_w = std::min<uint32_t>(uint32_t(std::lround(vp.w)), canvas.w - shot_x);
        const uint32_t shot_h = std::min<uint32_t>(uint32_t(std::lround(vp.h)), canvas.h - shot_y);
        if (shot) {
            EndEncoder();
            shot_buffer = [canvas.tex.device newBufferWithLength:size_t(shot_w) * shot_h * 4 options:MTLResourceStorageModeShared];
            id<MTLBlitCommandEncoder> blit = [Cmd() blitCommandEncoder];
            [blit copyFromTexture:canvas.tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(shot_x, shot_y, 0)
                       sourceSize:MTLSizeMake(shot_w, shot_h, 1) toBuffer:shot_buffer destinationOffset:0
           destinationBytesPerRow:size_t(shot_w) * 4 destinationBytesPerImage:size_t(shot_w) * shot_h * 4];
            [blit endEncoding];
            shot_commands = Cmd();
        }
        bool overlay = false;
        if (ui_) {
            std::lock_guard lock(app::UiLock());
            app::UiNewFrame();
            app::UiFontResize();
            // under HDR the overlay is drawn on its own over transparent, so that its white stays at the SDR white
            // over the highlights
            const bool apart = hdr && MfxTarget(hdr_ui_, kColorFormat, screen_.w, screen_.h);
            MTLRenderPassDescriptor* target = [MTLRenderPassDescriptor renderPassDescriptor];
            target.colorAttachments[0].texture = apart ? hdr_ui_.tex : drawable.texture;
            target.colorAttachments[0].loadAction = MTLLoadActionLoad;
            target.colorAttachments[0].storeAction = MTLStoreActionStore;
            ImGui_ImplMetal_NewFrame(target);
            ImGui::NewFrame();
            if (app::Welcoming()) app::DrawWelcome();
            else if (app::kGame.ui) app::kGame.ui(fps_);
            ImGui::Render();
            const ImDrawData* data = ImGui::GetDrawData();
            if (!hdr || apart) {
                overlay = hdr && data && data->TotalVtxCount > 0;
                if (!hdr || overlay) {
                    SetTargets(apart ? &hdr_ui_ : &screen_, nullptr);
                    if (apart) {
                        const float clear[4] = {};
                        ClearTargets(true, clear, false, 0, false, 0);
                    }
                    Encoder();
                    ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), Cmd(), enc_);
                    bound_ = Bound{};  // the overlay set all it drew with
                }
            }
        }
        if (hdr) {
            // into the drawable: white at the system's, highlights over the 3D as far as the display's headroom
            const float headroom = HdrHeadroom();
            const bool expand = hdr_mask_ok_ && HdrHighlights() && headroom > 1.01f && !calib;
            // the whole headroom (up to 16 times white on an XDR display) made every clipped white a searing flat patch:
            // the highlights setting also says how far above white they go, 1.0 + 3 * setting, 2.5 times at the default
            const float peak = std::min(headroom, 1.0f + 3.0f * float(app::Get().hdr_highlights) / 100.0f);
            const float knee = 1.0f - 0.5f * float(app::Get().hdr_highlights) / 100.0f;
            const float p[12] = {2.2f, 0.0f, peak, knee,
                                 vp.x, vp.y, 1.0f / std::max(vp.w, 1.0f), 1.0f / std::max(vp.h, 1.0f),
                                 expand ? 1.0f : 0.0f, overlay ? 1.0f : 0.0f, float(frame_ % 1024), 0.0f};
            if (!FullScreenPass(kEdrGlsl, "ps", screen_, {0, 0, float(screen_.w), float(screen_.h)},
                                {hdr_frame_.view(), expand ? hdr_mask_.view() : View{}, overlay ? hdr_ui_.view() : View{}},
                                p))
                MLOG(4, "metal: the HDR picture's pass could not be encoded");
        }
        screen_ = Image{};
        SetTargets(nullptr, nullptr);
        {
            PerfScope timing{g_perf.swap};
            Commit(drawable);
        }
        if (shot_buffer) {
            [shot_commands waitUntilCompleted];
            const uint8_t* at = static_cast<const uint8_t*>(shot_buffer.contents);
            screenshot::Save({at, at + shot_buffer.length}, shot_w, shot_h, size_t(shot_w) * 4, true);
        }
        SetBucket(0);
        if (count) CountPicture();
    }
    // ---- MotionInDraw
    bool MotionInDraw() override { return MfxOn() && !MfxSkip('m'); }
    void DrawWas(bool paired, const Before& was) override {
        was_in_ = &was;
        was_paired_ = paired;
    }
    void MotionScale(uint32_t slot, float scale) override {
        if (slot < mfx_vel_scale_.size()) mfx_vel_scale_[slot] = scale;
    }
    // a colour image cleared to (r, g)
    void ClearTo(const Image& im, double r, double g) {
        EndEncoder();
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = im.tex;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(r, g, 0, 0);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[Cmd() renderCommandEncoderWithDescriptor:pass] endEncoding];
    }
    // the picture's velocity for a draw into rt: the frame's own target (a presented one at the frame's size), made at
    // the picture's first draw and cleared to kNoVelocity; null where it can't be
    Image* MfxVelocityFor(const State& s, const Image& rt) {
        // (a new frame starts over before the target is compared: the game swaps between two back buffers, and the one
        // the frame before drew into was taken for this frame's, so every second frame had no velocity at all)
        if (mfx_vel_frame_ != frame_) {
            mfx_vel_frame_ = frame_;
            mfx_vel_fresh_ = mfx_vel_live_ = false;
            mfx_vel_target_ = 0;
        }
        if (!interp::IsPresented(s.rt.data) || (mfx_vel_target_ && mfx_vel_target_ != s.rt.data)) return nullptr;
        if (!MfxTarget(mfx_velocity_, MTLPixelFormatRG16Float, rt.w, rt.h)) return nullptr;
        if (!mfx_vel_fresh_) {
            ClearTo(mfx_velocity_, kNoVelocity, kNoVelocity);
            mfx_vel_fresh_ = true;
            mfx_vel_cam_ = {};
            mfx_vel_clean_ = mfx_vel_jumped_ = 0;
        }
        mfx_vel_live_ = true;
        mfx_vel_target_ = s.rt.data;
        mfx_velocity_frame_ = frame_;
        return &mfx_velocity_;
    }
    // whether a draw moves of itself: a register or transform of it beside the camera's rows differs from the picture
    // before's (a draw not found there is taken as standing in the world)
    static bool DrawMoves(bool paired, const Before* was) {
        if (!paired || !was) return false;
        if (!was->xf.empty()) return true;
        const int cam = g_view_constants.camera;
        for (const auto& [r, v] : was->vsc)
            if (cam < 0 || r < uint32_t(cam) || r >= uint32_t(cam) + 4) return true;
        return false;
    }
    // the camera's rows now and as the picture before had them, from the first draw into the frame whose camera rows
    // moved: what MfxResolveVelocity moves the pixels no draw wrote by (the title's camera block, tagged by the row
    // after it)
    void MfxNoteCamera(const State& s, const Before& was) {
        const int cam = g_view_constants.camera;
        if (cam < 0 || mfx_vel_cam_.have || was.vsc.empty() || size_t(cam) + 4 > s.vsc.size()) return;
        const auto& tag = s.vsc[size_t(cam + 3)];
        if (tag[3] != 1.0f || tag[1] != 0.0f || tag[2] != 0.0f) return;
        VelCamera c;
        bool moved = false;
        for (int i = 0; i < 3; i++) c.now[i] = c.was[i] = s.vsc[size_t(cam + i)];
        for (const auto& [r, v] : was.vsc) {
            if (r < uint32_t(cam) || r >= uint32_t(cam) + 3) continue;
            c.was[r - uint32_t(cam)] = v;
            moved = true;
        }
        if (!moved) return;
        c.have = true;
        mfx_vel_cam_ = c;
    }
    // b0 of a moving draw's vertex shader (MotionVertexGlsl): the registers now, those the picture before had, and the
    // fixed function's transform then
    bool MfxMotionConstants(const State& s, const Before& before, const ShaderChoice& sh, const DrawConstants& c,
                            const GuestExtent& extent, id<MTLBuffer> __strong& buffer, uint32_t& offset) {
        constexpr size_t kVc = sizeof(s.vsc.v), kWvp = sizeof(DrawConstants::wvp);
        static std::vector<uint8_t> motion_vc;
        motion_vc.resize(kVc * 2 + kWvp);
        auto was = s.vsc.v;
        for (const auto& [r, v] : before.vsc)
            if (r < was.size()) was[r] = v;
        float wvp[16];
        std::memcpy(wvp, c.wvp, kWvp);
        if (sh.fixed_transform && !before.xf.empty()) {
            State& w = const_cast<State&>(s);  // the render thread's own, its matrices the picture before's meanwhile
            std::vector<std::pair<uint32_t, std::array<float, 16>>> put;
            for (const auto& [i, m] : before.xf) {
                put.emplace_back(i, w.transforms[i]);
                w.transforms[i] = m;
            }
            DrawConstants pc{};
            FillTransformConstants(w, extent, pc);
            for (const auto& [i, m] : put) w.transforms[i] = m;
            std::memcpy(wvp, pc.wvp, kWvp);
        }
        std::memcpy(motion_vc.data(), s.vsc.data(), kVc);
        std::memcpy(motion_vc.data() + kVc, was.data(), kVc);
        std::memcpy(motion_vc.data() + kVc * 2, wvp, kWvp);
        uint64_t generation = 0;
        return PutConstants(motion_vc.data(), uint32_t(motion_vc.size()), buffer, offset, generation);
    }
    // the picture's velocity finished: the depth the 3D left in the form the scaler reads (mfx_depth_r32_), and the
    // pixels no draw wrote (they still hold kNoVelocity) the camera's motion at the pixel's depth, or none where the
    // camera's isn't known; all of it scaled by the picture's time against the picture shown before it (MotionScale)
    void MfxResolveVelocity(uint32_t slot) {
        if (!mfx_vel_live_) return;
        mfx_vel_live_ = false;
        slot = std::min<uint32_t>(slot, uint32_t(mfx_vel_scale_.size()) - 1);
        const float scale = std::exchange(mfx_vel_scale_[slot], 1.0f);
        SetBucket(1);
        Begin();
        if (mfx_z_ && (!mfx_kept_ || mfx_late_)) MfxKeepDepth();
        const uint32_t w = mfx_velocity_.w, h = mfx_velocity_.h;
        bool ok = mfx_kept_ && HasTexture(mfx_depth_) && mfx_depth_.w == w && mfx_depth_.h == h &&
                  MfxTarget(mfx_depth_r32_, MTLPixelFormatR32Float, w, h) &&
                  MfxTarget(mfx_vel_copy_, MTLPixelFormatRG16Float, w, h);
        if (ok) {
            static const char* const kDepthToColor = R"(#version 450
layout(TEXB(0)) uniform texture2D depth;
)" GPU_FS_BEGIN R"(
void main() {
    ivec2 size = textureSize(depth, 0);
    frag = vec4(texelFetch(depth, min(ivec2(saturate(uv) * vec2(size)), size - 1), 0).x, 0.0, 0.0, 1.0);
}
)" GPU_FS_END R"(
)";
            MarkDepthRead(mfx_depth_.tex);
            ok = FullScreenPass(kDepthToColor, "psmain", mfx_depth_r32_, ViewportOf(w, h), {mfx_depth_.view()}, {});
        }
        if (ok) {
            CopyWhole(mfx_velocity_, mfx_vel_copy_);
            float bp[kPassConstantFloats] = {};
            bp[0] = scale;
            const char* entry = "fill";
            std::array<float, 12> d{};
            if (mfx_vel_cam_.have && mfx_view_ok_ && !mfx_view_many_ && mfx_view_frame_ == frame_ &&
                CameraMotion(mfx_vel_cam_.now, mfx_vel_cam_.was, d.data())) {
                const auto &sc = mfx_vp_[0], &o = mfx_vp_[1], &x = mfx_pr_[0], &y = mfx_pr_[1];
                bp[4] = float(guest_frame_.w), bp[5] = float(guest_frame_.h);
                bp[6] = mfx_depth_ab_[0], bp[7] = mfx_depth_ab_[1];
                bp[8] = sc[0], bp[9] = sc[1], bp[10] = o[0], bp[11] = o[1];
                bp[12] = x[0], bp[13] = x[2], bp[14] = x[3];
                bp[16] = y[1], bp[17] = y[2], bp[18] = y[3];
                std::copy(d.begin(), d.end(), bp + 20);
                entry = "resolve";
            }
            ok = FullScreenPass(kMotionCameraGlsl, entry, mfx_velocity_, ViewportOf(w, h),
                                {mfx_vel_copy_.view(), mfx_depth_r32_.view()}, {bp, kPassConstantFloats});
        }
        // no depth kept of it: the scaler takes the picture as having no motion pass (its spatial fallback)
        mfx_velocity_frame_ = ok ? frame_ : UINT64_MAX;
        SetBucket(0);
    }
    // a picture of the frame's other than the last done: its velocity resolved and, for the kept ones, set aside
    void MfxEndPicture(uint32_t slot) {
        const bool drew = mfx_vel_live_;
        MfxResolveVelocity(slot);
        if (drew && mfx_velocity_frame_ == frame_) MfxKeepSlot(slot);
        mfx_vel_fresh_ = mfx_vel_live_ = false;
        mfx_vel_target_ = 0;
    }
    // a kept picture's motion pass done: its motion, depth and jitter set aside for its slot, for MfxScaleKept (the
    // next picture's pass makes or takes other targets)
    void MfxKeepSlot(uint32_t slot) {
        if (mfx_multi_frame_ != frame_ || slot >= mfx_slot_vel_.size()) return;
        std::swap(mfx_velocity_, mfx_slot_vel_[slot]);
        std::swap(mfx_depth_r32_, mfx_slot_z_[slot]);
        mfx_slot_jitter_[slot] = mfx_jitter_;
        mfx_slot_frame_[slot] = frame_;
    }
    // the frame's kept pictures through the temporal scaler in the order of their times (slots in turn, its own
    // last), each with its own motion, depth and jitter, into mfx_slot_out_. A picture without them (no motion pass)
    // is shown as before, through the spatial scaler, and the history starts over after it
    void MfxScaleKept() {
        mfx_scaled_mask_ = 0;
        if (mfx_multi_frame_ != frame_ || !MfxOn()) return;
        const auto vp = PictureViewport();
        const auto jitter_was = mfx_jitter_;
        const uint32_t n = std::min<uint32_t>(generated_count_, uint32_t(mfx_slot_out_.size()));
        for (uint32_t k = 0; k < n; k++) {
            if (!(taken_ >> k & 1)) continue;
            bool ok = false;
            if (mfx_slot_frame_[k] == frame_) {
                std::swap(mfx_velocity_, mfx_slot_vel_[k]);
                std::swap(mfx_depth_r32_, mfx_slot_z_[k]);
                mfx_jitter_ = mfx_slot_jitter_[k];
                ok = DrawMetalFxTemporal(generated_[k], vp);
                std::swap(mfx_velocity_, mfx_slot_vel_[k]);
                std::swap(mfx_depth_r32_, mfx_slot_z_[k]);
            }
            if (!ok || !MfxFgImage(mfx_slot_out_[k], mfx_t_out_.w, mfx_t_out_.h, 0)) {
                mfx_reset_ = true;
                continue;
            }
            const int bucket_was = gpu_bucket_;
            SetBucket(6);
            CopyWhole(mfx_t_out_, mfx_slot_out_[k]);
            SetBucket(bucket_was);
            mfx_slot_out_[k].fur_frame = mfx_t_out_.fur_frame;
            mfx_scaled_mask_ |= 1u << k;
        }
        mfx_jitter_ = jitter_was;
    }
    void FinishPicture(Image& image) {
        FinishPost(image);
        Resolve(image);
        MakeHdrMask(image);
        ResetView();
    }
    // what FramePictures asks of a backend
    void FinishPicture(Image& image, uint32_t /*slot*/) { FinishPicture(image); }
    void CopyPicture(const Image& source, Image& destination) { CopyWhole(source, destination); }
    void DisplayKept(int slot, bool count) { Display(&generated_[slot], count); }
    bool SwapDone() { return true; }  // no GPU wait between a frame's pictures here
    void DisplayAlone(Image* image, bool count) { Display(image, count); }

public:
    MetalBackend() = default;
    // ---- the warm-up: the recorded, shipped and disc's shaders and pipelines made while the title boots
    shader_gen::Context WarmContext() const {
        shader_gen::Context ctx;  // the frame's format (kColorFormat), no tessellation or shading rate in the records
        ctx.samples = std::max(samples_, 1u);
        return ctx;
    }
    void StartWarmUp() {
        // a second instance on this Mac shares the files: it reads them only
        record_.Open(app::CacheDir(), RecordLayout(), app::Instance() <= 1);
        std::vector<shader_record::Entry> entries = record_.TakeEntries();
        warm_programs_ = record_.TakePrograms();
        if (!app::Get().shader_warmup) return;
        const shader_gen::Context ctx = WarmContext();
        warm_stamp_ = shader_gen::Stamp(ctx);
        warm_.running = true;
        warm_.thread = std::thread([this, e = std::move(entries), p = warm_programs_, ctx]() mutable {
            WarmUp(std::move(e), std::move(p), ctx);
            warm_.running = false;
        });
    }
    // the warm-up again once the settings menu has shut on settings that draw with other shaders (MSAA, fog, a shading
    // on or off), as VulkanBackend::CheckWarmUp: a few frames after, one still running for the old settings stopped first
    void CheckWarmUp() {
        if (shader_record::g_settings_closed.exchange(false)) warm_check_ = 3;
        if (!warm_check_ || (warm_check_ > 1 && --warm_check_)) return;
        const shader_gen::Context ctx = WarmContext();
        const uint64_t stamp = shader_gen::Stamp(ctx);
        if (!app::Get().shader_warmup || stamp == warm_stamp_) {
            warm_check_ = 0;
            return;
        }
        if (warm_.running) {
            warm_.stop = true;
            warm_stamp_ = 0;
            return;
        }
        if (warm_.thread.joinable()) warm_.thread.join();
        warm_.stop = false;
        warm_check_ = 0;
        warm_stamp_ = stamp;
        warm_.running = true;
        LOGR("shaders: the settings changed, warming up again");
        warm_.thread = std::thread([this, p = warm_programs_, ctx]() mutable {
            std::vector<shader_record::Entry> entries;
            shader_record::ReadRecords(app::CacheDir() / "shaders.rec", RecordLayout(), entries);
            WarmUp(std::move(entries), std::move(p), ctx);
            warm_.running = false;
        });
    }
    void StopWarmUp() {
        warm_.stop = true;
        if (warm_.thread.joinable()) warm_.thread.join();
    }
    // the pipeline archives runs before wrote (metal-pipelines.bin, metal-pipelines-N.bin): no longer read
    static void RemoveArchives() {
        std::error_code ec;
        std::vector<std::filesystem::path> old;
        for (const auto& f : std::filesystem::directory_iterator(app::CacheDir(), ec)) {
            const std::string name = f.path().filename().string();
            if (name.rfind("metal-pipelines", 0) == 0) old.push_back(f.path());
        }
        for (const auto& path : old) std::filesystem::remove(path, ec);
        if (!old.empty()) LOGR("metal: %zu pipeline archives of runs before removed", old.size());
    }
    void WarmUp(std::vector<shader_record::Entry> entries, shader_record::Programs programs,
                shader_gen::Context ctx) {
        struct Done {
            ~Done() { shader_record::SetWork(shader_record::Work::None); }
        } done;
        if (app::Instance() <= 1) RemoveArchives();
        shader_record::AddDiscPrograms(programs);  // the recorded vertex programs this machine hasn't run yet
        // the disc's records beside the recorded ones: kept from a run before, or made after those are (a first run)
        std::unordered_set<uint64_t> ids;
        for (const auto& e : entries) ids.insert(e.id);
        AddBaseShaders(entries, ids, ctx.samples);
        std::vector<shader_record::Entry> disc;
        const bool kept = shader_gen::Load(ctx, false, warm_.stop, disc);
        for (auto& e : disc)
            if (ids.insert(e.id).second) entries.push_back(std::move(e));
        std::unordered_map<uint64_t, WarmMade> made;
        WarmEntries(entries, programs, made, kept ? "recorded and disc" : "recorded");
        if (kept || warm_.stop) return;
        shader_record::SetWork(shader_record::Work::Generating);
        if (!shader_gen::Load(ctx, true, warm_.stop, disc)) return;
        std::vector<shader_record::Entry> fresh;
        for (auto& e : disc)
            if (ids.insert(e.id).second) fresh.push_back(std::move(e));
        WarmEntries(fresh, programs, made, "disc");
    }
    // app::GameInfo::base_shaders not among ids yet; recorded at one sample, so with MSAA each of their pipelines is
    // also made at the frame's samples (VulkanBackend::AddBaseShaders)
    static void AddBaseShaders(std::vector<shader_record::Entry>& entries, std::unordered_set<uint64_t>& ids,
                               uint32_t samples) {
        std::vector<shader_record::Entry> base;
        if (!app::kGame.base_shaders) return;
        if (!shader_record::ReadRecords(app::kGame.base_shaders, app::kGame.base_shaders_size, kRecordLayout, base)) {
            LOGR("shaders: the shipped records are of another layout, left out");
            return;
        }
        const size_t before = entries.size();
        for (auto& e : base) {
            if (samples > 1 && e.kind == shader_record::kPipeline && e.bytes.size() == sizeof(PipelineEntry)) {
                PipelineEntry p;
                std::memcpy(&p, e.bytes.data(), sizeof(p));
                if (p.k.samples == 1) {
                    p.k.samples = samples;
                    const uint64_t id = shader_record::Id(e.kind, &p, sizeof(p));
                    if (ids.insert(id).second) {
                        const auto* b = reinterpret_cast<const uint8_t*>(&p);
                        entries.push_back({e.kind, id, std::vector<uint8_t>(b, b + sizeof(p))});
                    }
                }
            }
            if (ids.insert(e.id).second) entries.push_back(std::move(e));
        }
        LOGR("shaders: %zu of %zu shipped records added", entries.size() - before, base.size());
    }
    // a stage the warm-up made, by its record id: what a pipeline needs of it (the stage itself goes to warm_.stages,
    // which the render thread may take meanwhile)
    struct WarmMade {
        uint64_t hash = 0;
        id<MTLFunction> function = nil;
    };
    void WarmEntries(const std::vector<shader_record::Entry>& entries, const shader_record::Programs& programs,
                     std::unordered_map<uint64_t, WarmMade>& made, const char* what) {
        if (entries.empty()) return;
        const auto t = std::chrono::steady_clock::now();
        std::vector<const shader_record::Entry*> shaders, pipelines;
        for (const auto& e : entries) {
            if (e.kind == shader_record::kVertex || e.kind == shader_record::kPixel) shaders.push_back(&e);
            else if (e.kind == shader_record::kPipeline) pipelines.push_back(&e);
            // the motion pass's: the Vulkan renderer's own
        }
        const size_t before = made.size();
        shader_record::SetWork(shader_record::Work::Compiling, uint32_t(shaders.size() + pipelines.size()));
        WarmShaders(shaders, programs, made);
        const size_t psos = WarmPipelines(pipelines, made);
        LOGR("shaders: made %zu of %zu %s shaders and %zu of %zu pipelines ahead in %.0f ms%s",
             made.size() - before, shaders.size(), what, psos, pipelines.size(), SinceMs(t),
             warm_.stop ? ", stopped" : "");
    }
    // counted for the overlay however it ends; real: work done, not caches read back (shader_record::g_work_real)
    struct WarmTick {
        bool real = false;
        ~WarmTick() {
            if (real) shader_record::g_work_real.store(true, std::memory_order_relaxed);
            shader_record::g_work_done.fetch_add(1, std::memory_order_relaxed);
        }
    };
    // vertex shaders of programs this machine has not run yet are left out: shader_programs.bin has no words for them
    void WarmShaders(const std::vector<const shader_record::Entry*>& list, const shader_record::Programs& programs,
                     std::unordered_map<uint64_t, WarmMade>& made) {
        std::mutex made_lock;
        ParallelFor(list.size(), warm_.stop, [&](size_t i) {
            WarmTick tick;
            const shader_record::Entry& e = *list[i];
            static const std::vector<uint32_t> none;
            std::string src;
            const char* profile = "vs_5_0";
            if (e.kind == shader_record::kVertex && e.bytes.size() == sizeof(shader_record::VertexEntry)) {
                shader_record::VertexEntry v;
                std::memcpy(&v, e.bytes.data(), sizeof(v));
                if (v.shading > g_program_shading.size()) return;
                auto p = programs.find(v.program);
                if (v.program && p == programs.end()) return;
                src = VertexGlsl(v, v.program ? p->second : none);
            } else if (e.kind == shader_record::kPixel && e.bytes.size() == sizeof(PixelKey)) {
                PixelKey pk;
                std::memcpy(&pk, e.bytes.data(), sizeof(pk));
                if (pk.shading > g_program_shading.size()) return;
                src = PixelGlsl(pk);
                profile = "ps_5_0";
            } else {
                return;
            }
            const uint64_t hash = SourceHash(src, "main", profile);
            {
                // made already (this run's draws, or another record with the same source)
                std::lock_guard<std::mutex> lock(warm_.lock);
                if (auto w = warm_.stages.find(hash); w != warm_.stages.end() && w->second.function) {
                    std::lock_guard<std::mutex> m(made_lock);
                    made[e.id] = {hash, w->second.function};
                    return;
                }
            }
            @autoreleasepool {
                Stage stage = CompileStage(src, "main", profile, tick.real);
                if (!stage.function) return;
                const WarmMade m{hash, stage.function};
                {
                    std::lock_guard<std::mutex> lock(warm_.lock);
                    warm_.stages.emplace(hash, std::move(stage));
                }
                std::lock_guard<std::mutex> lock(made_lock);
                made[e.id] = m;
            }
        });
    }
    // the pipelines whose shaders WarmShaders made, how many were made; with dynamic strides only (the records keep
    // none), not points (a point's vertex stage is vs_5_0p here, its sprite unknown) nor patches (made as drawn)
    size_t WarmPipelines(const std::vector<const shader_record::Entry*>& list,
                         const std::unordered_map<uint64_t, WarmMade>& made) {
        if (!dyn_stride_) {
            shader_record::g_work_done.fetch_add(uint32_t(list.size()), std::memory_order_relaxed);
            return 0;
        }
        std::atomic<size_t> n{0};
        ParallelFor(list.size(), warm_.stop, [&](size_t i) {
            WarmTick tick;
            const shader_record::Entry& e = *list[i];
            if (e.bytes.size() != sizeof(PipelineEntry)) return;
            PipelineEntry p;
            std::memcpy(&p, e.bytes.data(), sizeof(p));
            const PsoKey& k = p.k;
            MTLPrimitiveTopologyClass topology;
            if (k.topo == uint32_t(Topology::Triangles)) topology = MTLPrimitiveTopologyClassTriangle;
            else if (k.topo == uint32_t(Topology::Lines)) topology = MTLPrimitiveTopologyClassLine;
            else return;
            if (k.rtfmt != DXGI_FORMAT_B8G8R8A8_UNORM || (!k.has_rt && !k.has_ds)) return;
            const uint32_t samples = std::max(k.samples, 1u);
            if (!(supported_samples_ & samples) && samples > 1) return;
            auto vs = made.find(p.vs_id);
            auto ps = made.find(p.ps_id);
            if (vs == made.end() || ps == made.end()) return;
            Layout layout;
            layout.regs = uint16_t(k.regs);
            for (int r = 0; r < 16; r++) {
                if (!((k.regs >> r) & 1)) continue;
                const uint32_t w = k.elements[r];
                const AttribFormat f = Attrib(w & 0xFF);
                if (f.format == MTLVertexFormatInvalid) return;
                // a stride of some size: set as bound (dynamic), the records keep none
                layout.e[r] = {f.format, 1, w >> 16, (w >> 8) & 0xFF};
            }
            HashLayout(layout);
            const Raster raster = MakeRaster(k);
            const uint64_t key = PipelineHash(vs->second.hash, ps->second.hash, &layout, raster, k.has_rt != 0,
                                              k.has_ds != 0, topology, samples, kColorFormat);
            {
                std::lock_guard<std::mutex> lock(warm_.lock);
                if (warm_.psos.count(key)) return;
            }
            @autoreleasepool {
                Stage vs_stage, ps_stage;
                vs_stage.function = vs->second.function;
                ps_stage.function = ps->second.function;
                const Program program{&vs_stage, &ps_stage};
                MTLRenderPipelineDescriptor* d = PipelineDescriptor(program, &layout, raster, k.has_rt != 0,
                                                                    k.has_ds != 0, topology, samples, kColorFormat);
                NSError* error = nil;
                const auto pso_start = std::chrono::steady_clock::now();
                id<MTLRenderPipelineState> pso = [device_ newRenderPipelineStateWithDescriptor:d error:&error];
                // archives are gone: a pipeline the driver had to build is real work for the overlay (as with shaders)
                if (SinceMs(pso_start) >= 10) tick.real = true;
                if (!pso) {
                    MLOG(16, "metal: warm-up pipeline: %s", error ? error.localizedDescription.UTF8String : "?");
                    return;
                }
                std::lock_guard<std::mutex> lock(warm_.lock);
                if (warm_.psos.emplace(key, pso).second) n++;
            }
        });
        return n;
    }

    ~MetalBackend() override {
        StopWarmUp();
        {
            std::lock_guard<std::mutex> lock(lmw_.lock);
            lmw_.stop = true;
        }
        lmw_.wake.notify_all();
        if (lmw_.thread.joinable()) lmw_.thread.join();
        g_lightmap_smoothing = false;
        if (cap_) std::fclose(cap_);
        if (device_) {
            Pool pool;
            Commit();
            if (last_) [last_ waitUntilCompleted];
            if (ui_) {
                std::lock_guard lock(app::UiLock());
                ImGui_ImplMetal_Shutdown();
            }
            targets_.clear();
            textures_.clear();
            replaced_.clear();
            redrawn_.clear();
            fonts_.clear();
            packed_.clear();
            lightmaps_.clear();
            feedback_.clear();
            depth_bytes_.clear();
            fields_.clear();
            generated_ = {};
            for (auto* a : {&mfx_slot_vel_, &mfx_slot_z_, &mfx_slot_out_})
                for (Image& im : *a) im = Image{};
            mfx_scaled_mask_ = 0;
            recorded_.clear();
            for (Image* im : {&post_edges_, &post_weights_, &post_blend_, &fsr_easu_, &occlusion_, &occlusion_blur_,
                              &motion_blur_, &outline_, &screen_, &smaa_area_, &smaa_search_, &native_color_,
                              &cap_depth_, &cap_scratch_, &hdr_frame_, &hdr_ui_, &hdr_3d_, &hdr_mask_, &mfx_out_, &mfx_depth_, &mfx_depth_r32_, &mfx_velocity_, &mfx_t_out_, &mfx_hudless_, &mfx_prev_, &mfx_fg_in_})
                *im = Image{};
            mfx_scaler_ = mfx_temporal_ = mfx_fg_ = nil;
        }
    }
    bool Init(uint32_t width, uint32_t height) override {
        Pool pool;
        g_dlss_state = 4;  // no DLSS here: the menu says so and keeps the render size and FSR 1 (ui.cpp)
        g_opengl = true;   // the menu greys out what only Vulkan's draws, as for OpenGL, which this matches
        g_metal = true;
        if (!width || !height) return false;
        guest_frame_ = {width, height};
        window_ = static_cast<SDL_Window*>(app::Window());
        if (!window_ || !(SDL_GetWindowFlags(window_) & SDL_WINDOW_METAL)) {
            LOGE("metal: the window was made for another renderer");
            return false;
        }
        void* layer = app::MetalLayer();
        if (!layer) {
            LOGE("metal: no Metal layer for the window");
            return false;
        }
        layer_ = (__bridge CAMetalLayer*)layer;
        device_ = MTLCreateSystemDefaultDevice();
        if (!device_) {
            LOGE("metal: no Metal device");
            return false;
        }
        queue_ = [device_ newCommandQueue];
        if (!queue_) return false;
        const char* name = device_.name.UTF8String;
        LOGR("metal: %s", name ? name : "?");
        MakePassSamples();
        MfxFgSupported();  // the menu's choice of it
        MfxMostScale();    // the menu's limit on the quality modes and the Custom size
        if (name && std::find(Adapters().begin(), Adapters().end(), name) == Adapters().end())
            Adapters().push_back(name);
        for (uint32_t samples : {2u, 4u, 8u})
            if ([device_ supportsTextureSampleCount:samples]) supported_samples_ |= samples;
        bc_ = [device_ supportsBCTextureCompression];
        LOGR("metal: BC textures %s", bc_ ? "yes" : "no (decoded)");
        layer_.device = device_;
        layer_.pixelFormat = kColorFormat;
        layer_.framebufferOnly = YES;
        layer_.maximumDrawableCount = 3;
        {
            CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            if (space) {
                layer_.colorspace = space;
                CGColorSpaceRelease(space);
            }
        }
        // written ahead of the GPU: room for a few frames' worth per store
        vertices_.least = 32u << 20;
        indices_.least = 4u << 20;
        uniforms_.least = 16u << 20;
        tess_ring_.least = 8u << 20;
        visibility_ = [device_ newBufferWithLength:size_t(kVisibilitySlots) * 8 options:MTLResourceStorageModeShared];
        if (visibility_) std::memset(visibility_.contents, 0, size_t(kVisibilitySlots) * 8);
        // offered where a display has headroom over SDR white
        for (NSScreen* screen in NSScreen.screens)
            hdr_ok_ |= screen.maximumPotentialExtendedDynamicRangeColorComponentValue > 1.0;
        SetHdrAvailable(hdr_ok_);
        lm_ready_ = true;
        g_lightmap_smoothing = true;
        pack::Start();
        g_font_atlases = true;  // the game patches its fonts only where a renderer draws their atlases
        MslInit();
        if (@available(macOS 14.0, *))
            dyn_stride_ = [device_ supportsFamily:MTLGPUFamilyMetal3] && !diag::Env("XBE_METAL_FIXED_STRIDE");
        LOGR("metal: vertex strides %s", dyn_stride_ ? "dynamic (pipelines made ahead)" : "in the pipelines (shaders made ahead only)");
        g_shader_sample_bias = true;  // (before any shader is made)
        LoadShaderCache();
        blit_sampler_ = FixedSampler(MTLSamplerMinMagFilterLinear);
        copy_sampler_ = FixedSampler(MTLSamplerMinMagFilterNearest);
        blit_vs_ = CachedStage(kBlit, "vs", "vs_5_0");
        blit_ps_ = CachedStage(kBlit, "ps", "ps_5_0");
        copy_ps_ = CachedStage(kCopyColor, "main", "ps_5_0");
        copy_depth_ps_ = CachedStage(kCopyDepthStencil, "copy_depth", "ps_5_0");
        copy_stencil_ps_ = CachedStage(kCopyDepthStencil, "copy_stencil", "ps_5_0");
        clear_vs_ = CachedStage(kClear, "vs", "vs_5_0");
        clear_ps_ = CachedStage(kClear, "ps", "ps_5_0");
        if (!blit_vs_ || !blit_ps_ || !copy_ps_ || !clear_vs_ || !clear_ps_) return false;
        if (!MakeDummies()) return false;
        {
            std::lock_guard lock(app::UiLock());
            ui_ = ImGui_ImplMetal_Init(device_);
        }
        if (!ui_ || !Resize()) return false;
        RetinaDefault();
        ApplyRenderScale();
        StartWarmUp();
        return true;
    }
    // what a texture slot with nothing for it reads: a texel of each kind, zero (depth: far)
    bool MakeDummies() {
        const uint8_t zero[16] = {};
        auto make = [&](MTLTextureType type, MTLPixelFormat format) {
            id<MTLTexture> t = NewTexture(type, format, 1, 1, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeShared);
            if (!t) return t;
            if (type == MTLTextureTypeCube) {
                for (NSUInteger face = 0; face < 6; face++)
                    [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:face withBytes:zero bytesPerRow:4 bytesPerImage:0];
            } else if (type == MTLTextureType3D) {
                [t replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1) mipmapLevel:0 slice:0 withBytes:zero bytesPerRow:4 bytesPerImage:4];
            } else {
                [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:zero bytesPerRow:4];
            }
            return t;
        };
        dummy_[kMslTexture2D] = make(MTLTextureType2D, MTLPixelFormatBGRA8Unorm);
        dummy_[kMslTexture3D] = make(MTLTextureType3D, MTLPixelFormatBGRA8Unorm);
        dummy_[kMslTextureCube] = make(MTLTextureTypeCube, MTLPixelFormatBGRA8Unorm);
        dummy_[kMslTexture2DUint] = make(MTLTextureType2D, MTLPixelFormatR32Uint);
        Image far;
        far.w = far.h = 1;
        far.depth = true;
        if (!CreateTargetImage(far)) return false;
        dummy_[kMslDepth2D] = far.tex;
        for (id<MTLTexture> t : dummy_)
            if (!t) return false;
        return true;
    }
    // the title's thread, before the render thread takes the backend over: the render size worked out again by the
    // next to draw (Begin)
    void SetGuestSize(uint32_t width, uint32_t height) override {
        if (!width || !height || (width == guest_frame_.w && height == guest_frame_.h)) return;
        guest_frame_ = {width, height};
        requested_frame_ = {};
        rescale_ = true;
    }
    // g_hud_split: the sides a frame wide HUD draw no longer covers, black (kHudInPlaceBars), on color (target's
    // attachment); over the draw's own edge by a console pixel: its outermost texels blend with what lies under, a
    // hairline where the frame's edge hid it
    void HudBars(Image& color, const Image& target) {
        const float W = float(target.w), sc = W / float(std::max<uint32_t>(target.guest.w, 1));
        const float inset = std::ceil(hud_.scale * sc);
        const float l = std::ceil(hud_.shift * sc + inset), r = std::floor(hud_.shift * sc + W * hud_.scale - inset);
        SetTargets(&color, nullptr);
        const float black[4] = {0, 0, 0, 1};
        const int32_t H = int32_t(target.h);
        if (l > 0) ClearRect(true, black, false, 0, false, 0, {0, 0, int32_t(std::min(l, W)), H});
        if (r < W) ClearRect(true, black, false, 0, false, 0, {int32_t(std::max(r, 0.0f)), 0, int32_t(W), H});
    }
    // part of the targets wanted cleared: a triangle in the state of the clear (colour, depth and stencil each
    // by their flags), in the scissor area
    void ClearRect(bool color, const float* rgba, bool z, float depth, bool stencil, uint32_t stencil_value,
                   const Rect& area) {
        Encoder();
        Program* p = Link(clear_vs_, clear_ps_);
        if (!p) return;
        Raster r;
        r.mask = color ? 15 : 0;
        r.zen = z && want_depth_;
        r.zwrite = r.zen;
        r.zfunc = MTLCompareFunctionAlways;
        r.sten = stencil && want_depth_;
        r.sfunc = MTLCompareFunctionAlways;
        r.spass = MTLStencilOperationReplace;
        r.smask = r.swmask = 255;
        id<MTLRenderPipelineState> pso = Pipeline(*p, nullptr, r, want_color_ != nil, want_depth_ != nil,
                                                  MTLPrimitiveTopologyClassTriangle);
        if (!pso) return;
        SetPipeline(pso);
        ApplyRaster(r, stencil_value & 255, nullptr);
        SetViewport({0, 0, float(enc_w_), float(enc_h_)});
        SetScissor(area);
        const float constants[8] = {rgba[0], rgba[1], rgba[2], rgba[3], depth, 0, 0, 0};
        if (!Constants(0, constants, sizeof(constants))) return;
        Validate();
        if (!skip_draw_) [enc_ drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
               uint32_t stencil) override {
        Pool pool;
        PerfScope timing{g_perf.clear};
        if (!queue_) return;
        Begin();
        // the frame cleared whole: the depth kept of it is a picture's that's gone (TrackMfx keeps it again)
        if (hud_replay_ && !(flags & kClearTarget && s.rt.data == mfx_rs_.data)) return;  // the HUD drawn again
        if (!hud_replay_ && mfx_z_ && (flags & kClearZ) && (flags & kClearTarget) && !count &&
            s.zs.data == mfx_zs_.data && s.rt.data == mfx_rs_.data) {
            mfx_kept_ = false;
            mfx_late_ = false;
            mfx_hud_from_ = UINT32_MAX;
            mfx_dof_rekeep_ = false;
        }
        // the frame cleared whole: what its velocity holds is of the picture that's gone
        if (!hud_replay_ && (flags & kClearTarget) && !count && s.rt.data == mfx_vel_target_) mfx_vel_fresh_ = false;
        Image* rt = (flags & kClearTarget) ? Target(s.rt, false) : nullptr;
        Image* ds = (flags & (kClearZ | kClearStencil)) ? Target(s.zs, true) : nullptr;
        if (count && rects && rt && ds && (rt->w != ds->w || rt->h != ds->h)) {
            Clear(s, count, rects, flags & kClearTarget, color, z, stencil);
            Clear(s, count, rects, flags & (kClearZ | kClearStencil), color, z, stencil);
            return;
        }
        if (!rt && !ds) return;
        if (cap_) {
            CapStep(rt);
            std::fprintf(cap_, "%04u clear rt %08X ds %08X flags %X color %08X z %.3f stencil %02X\n", cap_i_++,
                         s.rt.data, s.zs.data, flags, color, z, stencil & 0xFF);
        }
        float c[4];
        Color(color, c);
        const bool multi = (!rt || rt->ms) && (!ds || ds->ms);
        const bool partial = count && rects;
        Image* color_target = rt && multi && !partial ? rt->ms.get() : Attachment(rt, multi);
        const bool both_depth = (flags & (kClearZ | kClearStencil)) == (kClearZ | kClearStencil);
        Image* depth_target = ds && multi && !partial && both_depth ? ds->ms.get() : Attachment(ds, multi);
        if ((rt && !color_target) || (ds && !depth_target)) return;
        SetTargets(color_target, depth_target);
        const bool do_z = ds && (flags & kClearZ), do_stencil = ds && (flags & kClearStencil);
        if (partial) {
            const Image& target = rt ? *rt : *ds;
            for (uint32_t i = 0; i < count; ++i) {
                int32_t r[4];
                std::memcpy(r, rects + size_t(i) * 16, 16);
                const auto area = RenderRect(target, {r[0], r[1], r[2], r[3]});
                if (Empty(area)) continue;
                ClearRect(rt != nullptr, c, do_z, z, do_stencil, stencil & 255, area);
            }
        } else {
            ClearTargets(rt != nullptr, c, do_z, z, do_stencil, stencil & 255);
            if (rt) rt->fur_frame = UINT64_MAX;
        }
        if (rt) MarkWritten(*rt, multi);
        if (ds) MarkWritten(*ds, multi);
    }
    // an autorelease pool drained every few draws instead of after each: the objects a draw makes are few, and a pool's
    // push and pop are paid per draw otherwise. Held by the thread that draws; any other thread draws under its own.
    struct DrawPool {
        void* pool = nullptr;
        uint32_t draws = 0;
        std::thread::id thread;
    } draw_pool_;
    bool BatchedPool() {
        const auto me = std::this_thread::get_id();
        if (draw_pool_.pool && draw_pool_.thread != me) return false;
        if (draw_pool_.pool && ++draw_pool_.draws >= 64) {
            objc_autoreleasePoolPop(draw_pool_.pool);
            draw_pool_.pool = nullptr;
        }
        if (!draw_pool_.pool) {
            draw_pool_.pool = objc_autoreleasePoolPush();
            draw_pool_.thread = me;
            draw_pool_.draws = 0;
        }
        return true;
    }
    void Draw(const State& original, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override {
        std::optional<Pool> own;
        // (the HUD drawn again runs inside Present's own pool: a batched one pushed or popped there would not nest)
        if (hud_replay_ || !BatchedPool()) own.emplace();
        PerfScope timing{g_perf.draw};
        g_perf.draws++;
        g_perf.verts += count;
        if (!queue_) return;
        Begin();
        draws_since_++;
        hud_.Reset();
        // where the draw was in the picture before, as DrawWas said (a draw it didn't say for is new to the picture): a
        // draw whose rows went past the interpolation's limit moves that far, unless the picture is a cut (they all
        // jump): taken once most of what it has drawn before was found without a jump
        static const Before kNoBefore;
        const Before* was_in = std::exchange(was_in_, nullptr);
        bool paired = std::exchange(was_paired_, false) && was_in;
        if (paired && was_in->jumped) {
            mfx_vel_jumped_++;
            if (mfx_vel_clean_ < 8 || mfx_vel_clean_ < 8 * mfx_vel_jumped_) paired = false;
        } else if (paired) {
            mfx_vel_clean_++;
        }
        const Before& was = was_in ? *was_in : kNoBefore;
        auto step_start = PerfClock::now();
        auto step = [&](unsigned part) {
            driver_timing_[part] += PerfMs(step_start);
            step_start = PerfClock::now();
        };
        const State& s = SpriteState(original, prim);
        const bool uncounted = std::exchange(uncounted_, false);
        if (!uncounted) serial_++;
        if (!hud_replay_ && !uncounted) {
            mfx_hud_at_ = mfx_hud_n_++;
            MfxKeepAfterDof(mfx_hud_at_);
        }
        const bool as_drawn = std::exchange(as_drawn_, false) && replaying_ && !uncounted;
        if (!reports_.empty() && (++poll_draws_ & 31) == 0) PollReports();
        if (!replaying_) WatchDraw(s, start, count, indices);
        auto assembly_start = PerfClock::now();
        Assembled& a = assembled_;
        const bool patches = TessellatedDraw(s, prim);
        if (!Assemble(s, prim, start, count, indices, a, patches)) return;
        g_perf.assemble += PerfMs(assembly_start);
        const uint32_t index_bytes = a.index_count * (a.index16 ? 2 : 4);
        uint32_t source_bytes[16]{};
        for (uint32_t i = 0; i < a.buffer_count && i < 16; i++) source_bytes[i] = a.buffers[i].bytes;
        // drawn again as the frame drew it: its geometry as the frame put it in the rings, repacked as it was (a left
        // as assembled, its vertices read through its own layout; the attributes take the kept one)
        const KeptGeometry* kept = as_drawn ? KeptFor(a, index_bytes) : nullptr;
        if (!kept && (!AlignStreams(a, color_buffers_, [](uint32_t format) { return Attrib(format).bytes; }) ||
                      !PadStreams(a)))
            return;
        step(0);
        Image* rt = nullptr;
        Image* ds = nullptr;
        bool hud = false;
        if (!DrawTargets(s, a, start, count, indices, rt, ds, hud)) return;
        const Image& target = rt ? *rt : *ds;
        step(1);
        ShaderChoice sh;
        ClassifyShaders(s, a, count, sh);
        if (sh.prog) EnsureProgramHash(s);
        TrackPost(s, a, sh.prog, rt, ds);
        // a temporal upscaler's: the 3D jittered, its depth kept for the motion pass (TrackMfx)
        bool jittered = false;
        if (hud_replay_) {
            // the HUD drawn again: only what goes onto the frame's own target (the passes into others keep the
            // pictures they made), at the output's size
            if (!rt || s.rt.data != mfx_rs_.data) return;
        } else if (MfxOn() && rt) {
            const bool flat = ScreenSpace(s, a, sh.prog ? PosW(s) : kPosWUnknown);
            TrackMfx(s, flat, rt, hud);
            if (!flat && mfx_hud_from_ != UINT32_MAX && s.rt.data == mfx_rs_.data && s.rs[kRsZEnable])
                mfx_hud_unsafe_ = true;
            jittered = !flat && !hud && rt->guest.w == guest_frame_.w && rt->guest.h == guest_frame_.h;
        }
        sh.shading = DrawShading(s, sh);
        const ProgramShading* shading = sh.shading ? &g_program_shading[sh.shading - 1] : nullptr;
        StartFurOcclusion(s, shading, rt);
        const bool multi = (!rt || rt->ms) && (!ds || ds->ms);
        // the alpha above which a blended draw puts its depth in with a pass of its own after the color (not a
        // tessellated draw's)
        const float depth_alpha = a.topology == Topology::Patches ? 0.0f : DepthPassAlpha(s, start, count, indices, ds, shading);
        // MotionInDraw: a 3D draw that writes depth writes its motion with it, a moving one its own, the rest the value
        // that leaves it to the camera; fur's shells (and what has a depth pass of its own) in that pass. Not points,
        // screen space draws, quads, nor into a multisampled target
        Image* vel = nullptr;
        bool vel_color = false, vel_depth = false, vel_moving = false;
        if (rt && !multi && !hud_replay_ && (jittered || (mfx_vel_live_ && mfx_vel_frame_ == frame_)) && MotionInDraw() &&
            rt->guest.w == guest_frame_.w && rt->guest.h == guest_frame_.h)
            vel = MfxVelocityFor(s, *rt);
        if (vel) {
            const bool zen = s.rs[kRsZEnable] != 0;
            if (jittered && zen && !sh.quad && a.topology != Topology::Points) {
                const Raster& own = RasterOf(s, a, 0, 1);
                vel_color = own.zen && own.zwrite && depth_alpha <= 0;
                vel_depth = depth_alpha > 0;
                // the vertex shader's second run needs its stage to hand it on: not tessellated, not screen space; and
                // the shells a shading draws between and beyond its draw (drawn with the vertex constants alone) are the
                // color pass's, which only a plain shading with none may make a moving draw
                const bool shells = shading && (shading->between > 0 || shading->between_live || shading->between_of ||
                                                shading->beyond_of);
                vel_moving = DrawMoves(paired, &was) && a.topology != Topology::Patches && !(!sh.prog && a.pretransformed) &&
                             (vel_depth || !shells);
                if (!vel_color && !vel_depth) vel_moving = false;
            }
            MfxNoteCamera(s, was);
        }
        sh.motion = vel_color && vel_moving;
        // a point's vertex shader writes its size, any other's must not (Metal rejects the pipeline)
        const bool point_draw = a.topology == Topology::Points;
        auto [vit, new_vs] = vertex_stages_.try_emplace(VertexKey(s, a, sh) ^ (point_draw ? 0x706F696E74ull : 0));
        if (new_vs) {
            const auto ve = MakeVertexEntry(s, a, sh);
            vit->second =
                CachedStage(VertexGlsl(ve, DrawProgram(s, sh)), "main", point_draw ? "vs_5_0p" : "vs_5_0");
            // recorded for the warm-up (not a point's: the records' are the Vulkan renderer's vs_5_0)
            if (vit->second && !point_draw) {
                record_.Add(shader_record::kVertex, &ve, sizeof(ve));
                record_ids_[vit->second] = shader_record::Id(shader_record::kVertex, &ve, sizeof(ve));
                if (sh.prog) {
                    record_.AddProgram(s.vs->hash, s.vs->program);
                    warm_programs_.emplace(s.vs->hash, s.vs->program);
                }
            }
        }
        Stage* vs = vit->second;
        if (!vs) return;
        Tess tess;
        if (a.topology == Topology::Patches && shading) SetUpTess(a, *vs, sh.shading, tess);
        step(2);
        const bool clamp = UnitTexcoords(s, a);
        StageTextures t;
        auto& info = t.info;
        View views[6]{};
        id<MTLSamplerState> samplers[6] = {};
        ReadStageTextures(s, rt, ds, target, t, views);
        const uint32_t sampled = SampledStages(s);
        for (int i = 0; i < 4; i++)
            if ((sampled >> i) & 1) samplers[i] = Sampler(s, i, info[i].shadow != 0, clamp, smooth_[i], lod_[i]);
        step(3);
        if (shading) {
            views[4] = GetField(shading->field);
            if (rt && shading->screen)
                if (Image* screen = Snapshot(*rt)) views[5] = screen->view();
            samplers[4] = samplers[5] = blit_sampler_;
        }
        PixelKey pk = MakePixelKey(s, info);
        pk.quad = sh.quad;
        pk.shading = sh.shading;
        if (vel_color) pk.proj |= vel_moving ? kProjVelMoves : kProjVelStill;
        // Metal has no geometry shaders: a point sprite's pixel shader reads the point coordinate instead
        if (a.topology == Topology::Points && s.rs[kRsPointSpriteEnable]) pk.proj |= kProjPointSprite;
        auto [pit, new_ps] = pixel_stages_.try_emplace(Hash(&pk, sizeof(pk)));
        if (new_ps) {
            pit->second = CachedStage(PixelGlsl(pk), "main", "ps_5_0");
            RecordPixel(pit->second, pk);
        }
        Stage* ps = pit->second;
        if (!ps) return;
        Image* color_target = Attachment(rt, multi);
        Image* depth_target = Attachment(ds, multi);
        if ((rt && !color_target) || (ds && !depth_target)) return;
        const uint32_t samples = (color_target ? color_target : depth_target)->samples;
        Program* program = tess.domain ? Link(tess.domain, ps) : Link(vs, ps);
        if (!program) return;
        Program* depth_program = nullptr;
        const Raster* depth_raster = nullptr;
        if (const float alpha = tess.domain ? 0.0f : depth_alpha; alpha > 0) {
            PixelKey key = pk;
            key.depth_pass = std::bit_cast<uint32_t>(alpha);
            if (vel_depth) key.proj |= vel_moving ? kProjVelMoves : kProjVelStill;
            auto [it, added] = pixel_stages_.try_emplace(Hash(&key, sizeof(key)));
            if (added) {
                it->second = CachedStage(PixelGlsl(key), "main", "ps_5_0");
                RecordPixel(it->second, key);
            }
            if (it->second) {
                // its own motion vertex stage where the draw moves (the color pass leaves the velocity to it)
                Stage* depth_vs = vs;
                if (vel_depth && vel_moving) {
                    ShaderChoice zsh = sh;
                    zsh.motion = true;
                    auto [zit, new_zvs] = vertex_stages_.try_emplace(VertexKey(s, a, zsh) ^ (point_draw ? 0x706F696E74ull : 0));
                    if (new_zvs) {
                        const auto ve = MakeVertexEntry(s, a, zsh);
                        zit->second = CachedStage(VertexGlsl(ve, DrawProgram(s, zsh)), "main", "vs_5_0");
                    }
                    depth_vs = zit->second;
                }
                depth_program = depth_vs ? Link(depth_vs, it->second) : nullptr;
                if (depth_program) depth_raster = &RasterOf(s, a, vs->hash, samples, DepthPass::Depth);
            }
        }
        const bool fur_mask = rt && shading && shading->unsharpened && (app::Get().fsr || app::Get().upscaler == "metalfx" || DepthOfFieldLately());
        const Raster& raster =
            RasterOf(s, a, vs->hash, samples, depth_program ? DepthPass::Color : DepthPass::Original, fur_mask);
        step(4);
        auto record_start = PerfClock::now();
        uint32_t base[16]{};
        if (kept) {
            std::copy(std::begin(kept->base), std::end(kept->base), base);
            if (index_bytes) {
                index_offset_ = kept->index_offset;
                index_type_ = kept->index_type;
            }
            g_perf.redrawn++;
        } else {
            uint32_t streams = 0;  // the draw's streams, each aligned: in one store (Reserve)
            for (uint32_t i = 0; i < a.buffer_count; i++) streams += (a.buffers[i].bytes + 15) & ~15u;
            Reserve(vertices_, streams + 16);
            for (uint32_t i = 0; i < a.buffer_count; i++) {
                if (!a.buffers[i].bytes) continue;
                if (!Put(vertices_, a.buffers[i].src, a.buffers[i].bytes, 16, base[i])) return;
            }
            if (index_bytes) {
                if (!Put(indices_, a.index_src, index_bytes, 16, index_offset_)) return;
                index_type_ = a.index16 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32;
            }
            if (!replaying_ && !uncounted && keep_geometry_) {
                KeptGeometry& k = kept_geometry_.emplace_back();
                k.serial = serial_;
                k.vertex_store = vertices_.generation;
                k.index_store = indices_.generation;
                k.buffer_count = a.buffer_count;
                k.index_bytes = index_bytes;
                k.index_offset = index_offset_;
                k.index_type = index_type_;
                for (uint32_t i = 0; i < a.buffer_count && i < 16; i++) {
                    k.base[i] = base[i];
                    k.bytes[i] = a.buffers[i].bytes;
                    k.source_bytes[i] = source_bytes[i];
                    k.stride[i] = a.buffers[i].stride;
                }
                for (int r = 0; r < 16; r++) k.offset[r] = a.elements[r].offset;
            }
        }
        // where the vertices come from: each register's format, its stream and offset, the stream's stride
        Layout layout;
        layout.regs = a.regs;
        {
            for (int r = 0; r < 16; r++) {
                if (!((a.regs >> r) & 1)) continue;
                VertexElement e = a.elements[r];
                if (e.buffer >= a.buffer_count) return;
                uint32_t stride = a.buffers[e.buffer].stride;
                if (kept) {
                    e.offset = kept->offset[r];
                    stride = kept->stride[e.buffer];
                }
                const AttribFormat f = Attrib(e.format);
                if (f.format == MTLVertexFormatInvalid) {
                    MLOG(8, "metal: vertex format %u unknown", unsigned(e.format));
                    return;
                }
                layout.e[r] = {f.format, stride, e.offset, e.buffer};
            }
            HashLayout(layout);
        }
        step(5);
        DrawConstants c{};
        const GuestExtent extent = target.guest;
        if (LeaveOutDepthOfField(s, sh, pk)) return;
        FillDrawConstants(s, a, sh, pk, t, target, &s == &sprite_, c);
        // the title's depth of field composite, drawn as a lens blur in its place
        if (rt && !sh.shading && SimpleState(s, kMBlendEnable) && (pk.tex[0].flags & kTexDepthBytes) && !hud_replay_) {
            PsoKey blend_key{};
            KeyBlend(s, blend_key);
            // part of the 3D for MetalFX frame generation: the hudless copy, kept at it, taken again after it
            if (blend_key.dst == 0x303 && mfx_hud_from_ != UINT32_MAX && mfx_hud_from_ == mfx_hud_at_ &&
                s.rt.data == mfx_rs_.data)
                mfx_dof_rekeep_ = true;
            if (app::Get().smooth_depth_of_field && NoteDepthOfField(pk, c.pc, blend_key.dst) &&
                SmoothDepthOfField(s, *rt))
                return;
        }
        // each stage's mip bias (the shaders' SampleBias): the game's own, and under a MetalFX scaler the textures (not
        // the targets) sharper as at the output's size
        {
            const float upscale = MfxBias();
            for (int i = 0; i < 4; i++) {
                float bias = Bits(s.tss[size_t(i)][kTssMipLodBias]);
                if (!t.is_rt[i]) bias += upscale;
                c.ext[i] = std::clamp(bias, -16.0f, 15.99f);
            }
        }
        // a moving draw's vertex shader reads b0 as the registers now, those the picture before had, and its transform
        id<MTLBuffer> mvc_buffer = nil;
        uint32_t mvc_offset = 0;
        if (vel_moving && !MfxMotionConstants(s, was, sh, c, extent, mvc_buffer, mvc_offset)) return;
        auto constants_start = PerfClock::now();
        if (!last_vsc_valid_ || vc_generation_ != uniforms_.generation ||
            std::memcmp(last_vsc_.data(), s.vsc.data(), sizeof(s.vsc.v))) {
            if (!PutConstants(s.vsc.data(), sizeof(s.vsc.v), vc_buffer_, vc_offset_, vc_generation_)) return;
            last_vsc_ = s.vsc.v;
            last_vsc_valid_ = true;
        }
        if (!last_dc_valid_ || dc_generation_ != uniforms_.generation || std::memcmp(&last_dc_, &c, sizeof(c))) {
            if (!PutConstants(&c, sizeof(c), dc_buffer_, dc_offset_, dc_generation_)) return;
            last_dc_ = c;
            last_dc_valid_ = true;
        }
        g_perf.d_consts += PerfMs(constants_start);
        step(6);
        mode_ = a.topology == Topology::Points  ? MTLPrimitiveTypePoint
                : a.topology == Topology::Lines ? (a.strip ? MTLPrimitiveTypeLineStrip : MTLPrimitiveTypeLine)
                                                : (a.strip ? MTLPrimitiveTypeTriangleStrip : MTLPrimitiveTypeTriangle);
        const MTLPrimitiveTopologyClass topology = a.topology == Topology::Points  ? MTLPrimitiveTopologyClassPoint
                                                   : a.topology == Topology::Lines ? MTLPrimitiveTopologyClassLine
                                                                                   : MTLPrimitiveTopologyClassTriangle;
        if (cap_) {
            CapStep(rt);
            CaptureDraw(s, prim, start, count, indices, a, *vs, *ps, pk, rt, ds, t, c, sh);
        }
        SetTargets(color_target, depth_target, vel);
        want_vel_write_ = vel_color;
        Encoder();
        if (pass_samples_) NotePassDraw(vs->hash, ps->hash);
        bool made = false;
        id<MTLRenderPipelineState> pso = Pipeline(*program, tess.domain ? nullptr : &layout, raster,
                                                  color_target != nullptr, depth_target != nullptr, topology, &made);
        if (!pso) return;
        // a pipeline new to this run recorded for the warm-up, as the Vulkan renderer keys it
        const auto record = [&](const Stage* ps_stage, DepthPass pass, bool mask) {
            if (tess.domain || point_draw || want_vel_ || (color_target && want_color_.pixelFormat != kColorFormat)) return;
            const auto v = record_ids_.find(vs), p = record_ids_.find(ps_stage);
            if (v == record_ids_.end() || p == record_ids_.end()) return;
            PsoKey k = RasterKey(s, a, samples, pass, mask);
            k.regs = a.regs;
            for (int r = 0; r < 16; r++)
                if ((a.regs >> r) & 1) {
                    const VertexElement& e = a.elements[size_t(r)];
                    k.elements[r] = e.format | uint32_t(e.buffer) << 8 | uint32_t(e.offset) << 16;
                }
            k.has_rt = color_target != nullptr;
            k.has_ds = depth_target != nullptr;
            k.rtfmt = DXGI_FORMAT_B8G8R8A8_UNORM;  // kColorFormat
            ShaderChoice ids;
            ids.vid = v->second;
            ids.pid = p->second;
            const PipelineEntry e = MakePipelineEntry(k, ids);
            record_.Add(shader_record::kPipeline, &e, sizeof(e));
        };
        if (made) record(ps, depth_program ? DepthPass::Color : DepthPass::Original, fur_mask);
        id<MTLRenderPipelineState> capture_pso = nil;
        if (tess.domain) {
            const Program capture{tess.capture, nullptr};
            capture_pso = Pipeline(capture, &layout, raster, color_target != nullptr, depth_target != nullptr, topology);
            if (!capture_pso) return;
        }
        id<MTLRenderPipelineState> depth_pso = nullptr;
        if (depth_program) {
            bool depth_made = false;
            want_vel_write_ = vel_depth;
            depth_pso = Pipeline(*depth_program, &layout, *depth_raster, color_target != nullptr,
                                 depth_target != nullptr, topology, &depth_made);
            want_vel_write_ = vel_color;
            if (!depth_pso) depth_program = nullptr;
            else if (depth_made) record(depth_program->ps, DepthPass::Depth, false);
        }
        SetPipeline(pso);
        if (vel_color && vel_moving) BindConstants(0, mvc_buffer, mvc_offset);
        else BindConstants(0, vc_buffer_, vc_offset_);
        BindConstants(1, dc_buffer_, dc_offset_);
        for (int r = 0; r < 16; r++)
            if ((a.regs >> r) & 1) BindVertexBuffer(layout.e[r].slot, vertices_.buffer, base[layout.e[r].slot], layout.e[r].stride);
        BindViews(*program, views, 6, samplers, 6);
        float blend[4];
        Color(SimpleState(s, kMBlendColor), blend);
        const uint32_t stencil_ref = SimpleState(s, kMStencilRef) & 255;
        ApplyRaster(raster, stencil_ref, blend);
        // Shared GLSL already applies the Xbox viewport; the host viewport covers the entire target.
        Viewport vp{0, 0, float(target.w), float(target.h)};
        // g_hud_split's remap: the target narrowed to the draw's place, the scissor with it
        const float hud_sc = float(target.w) / float(std::max<uint32_t>(target.guest.w, 1));
        if (hud) {
            vp.x = hud_.shift * hud_sc;
            vp.w = float(target.w) * hud_.scale;
            vp.y = hud_.shift_y * float(target.h) / float(std::max<uint32_t>(target.guest.h, 1));  // a slot's place (kHudSlot)
            vp.h = float(target.h) * hud_.scale_y;
        }
        if (jittered) {
            const auto jitter = MfxJitter();
            vp.x += jitter[0];
            vp.y += jitter[1];
        }
        SetViewport(vp);
        auto rect = RenderRect(target, DrawClip(s));
        FinishScissor(rect, target, hud);
        SetScissor(rect);
        Validate();
        step(7);
        DrawFurShells(s, a, sh.shading, false);
        Query q;
        if (!replaying_ && SimpleState(s, kMCountEnable) && visibility_ && !skip_draw_) {
            q = std::make_shared<SampleQuery>();
            q->guest_per_sample = (double(extent.w) * extent.h) / (double(target.w) * target.h * samples);
            q->slot = visibility_next_++ % kVisibilitySlots;
            q->serial = cmd_serial_;
            static_cast<uint64_t*>(visibility_.contents)[q->slot] = 0;
            [enc_ setVisibilityResultMode:MTLVisibilityResultModeCounting offset:NSUInteger(q->slot) * 8];
        }
        if (tess.domain) IssueTess(a, tess, capture_pso, pso);
        else IssueGeometry(a);
        if (q) {
            [enc_ setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
            counted_.push_back(std::move(q));
        }
        DrawFurShells(s, a, sh.shading, true);
        if (depth_program) {
            SetPipeline(depth_pso);
            if (vel_depth && vel_moving) BindConstants(0, mvc_buffer, mvc_offset);
            BindViews(*depth_program, views, 6, samplers, 6);
            ApplyRaster(*depth_raster, stencil_ref, blend);
            IssueGeometry(a);
        }
        step(8);
        g_perf.d_record += PerfMs(record_start);
        FinishDraw(s, shading, rt, ds, color_target, target, fur_mask, multi, depth_program != nullptr);
    }
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t rects, uint32_t points) override {
        Pool pool;
        PerfScope timing{g_perf.copy};
        if (!queue_) return;
        Begin();
        if (cap_) std::fprintf(cap_, "%04u copy %08X to %08X\n", cap_i_++, src.data, dst.data);
        CopySurfaces(src, dst, count, rects, points);
    }
    // XBE_TRACE_MEM: the renderer's caches, their textures' bytes, the rings and the device's own count
    void ReportMemory() {
        auto mb = [](double b) { return b / 1048576.0; };
        auto bytes = [](const Image& im) {
            double b = 0;
            if (im.tex) b += double(im.tex.allocatedSize);
            if (im.ms && im.ms->tex) b += double(im.ms->tex.allocatedSize);
            return b;
        };
        auto in = [&](const std::unordered_map<uint64_t, Image>& m) {
            double b = 0;
            for (const auto& [k, im] : m) b += bytes(im);
            return b;
        };
        size_t idle = 0;
        for (const auto& [k, im] : textures_) idle += im.frame + 600 < frame_;
        LOGR("mem: metal device allocated %.0f MB (working set %.0f MB); textures %zu %.1f MB (%zu unused 600 "
             "frames), replaced %zu, fonts %zu, lightmaps %zu, rasters %zu; targets %zu %.1f MB, feedback %zu %.1f MB, "
             "depth bytes %zu %.1f MB",
             mb(double(device_.currentAllocatedSize)), mb(double(device_.recommendedMaxWorkingSetSize)),
             textures_.size(), mb(in(textures_)), idle, replaced_.size(), fonts_.size(), lightmaps_.size(),
             rasters_.size(), targets_.size(), mb(in(targets_)), feedback_.size(), mb(in(feedback_)),
             depth_bytes_.size(), mb(in(depth_bytes_)));
        double gen = 0;
        for (const Image& im : generated_) gen += bytes(im);
        double side = bytes(hdr_frame_) + bytes(hdr_ui_) + bytes(hdr_3d_) + bytes(hdr_mask_) + bytes(mfx_out_) +
                      bytes(mfx_depth_) + bytes(mfx_depth_r32_) + bytes(mfx_velocity_) + bytes(mfx_t_out_);
        std::string rings;
        const std::pair<const char*, const Ring*> named[] = {
            {"vertices", &vertices_}, {"indices", &indices_}, {"uniforms", &uniforms_}, {"tess", &tess_ring_}};
        for (const auto& [name, r] : named) {
            char t[128];
            std::snprintf(t, sizeof t, "%s %s %.1f MB + %zu spare", rings.empty() ? "" : ",", name,
                          mb(double(r->capacity)), r->spare.size());
            rings += t;
        }
        LOGR("mem: metal rings%s; frame pictures %.1f MB, HDR/MetalFX images %.1f MB; kept geometry %zu, depth uses "
             "%zu, resolved %zu, reports %zu, counted %zu",
             rings.c_str(), mb(gen), mb(side), kept_geometry_.size(), depth_use_.size(), resolved_.size(),
             reports_.size(), counted_.size());
        LOGR("mem: metal stages %zu, programs %zu, pipelines %zu, depth states %zu, samplers %zu, pass stages %zu, "
             "shader cache %zu, record ids %zu, recorded %zu, frame %llu",
             stages_.size(), programs_.size(), pipelines_.size(), depth_states_.size(), samplers_.size(),
             pass_stages_.size(), shader_cache_.size(), record_ids_.size(), recorded_.size(),
             (unsigned long long)frame_);
    }
    void Present(const Surface& front) override {
        RollWorldFog();
        CheckWarmUp();
        Pool pool;
        if (g_mem_report.exchange(false)) ReportMemory();
        if (!queue_) return;
        Begin();
        Image* image = FrontPicture(front);
        // the frame before's pictures left over were shown just now (FrontPicture); the frame's own overwrite the
        // kept ones, and the HUD is drawn onto them after: none is due again until ShowFrame (the render thread's
        // ShowDue, between the HUD's batches, showed a picture without its HUD)
        next_picture_ = generated_count_;
        mfx_fg_shown_ = false;
        if (cap_) {
            static const char kAnchor[] = "-LMR";
            for (const auto& [id, e] : hud_.elements)
                if (!e.last.Empty())
                    std::fprintf(cap_, "hud element %08X edge %c box %.1f %.1f %.1f %.1f against %u\n", id,
                                 kAnchor[e.anchor], e.last.x0, e.last.y0, e.last.x1, e.last.y1, e.against);
            FinishCapture(image);
            // XBE_CAPTURE_FRAMES=N: one F3 captures N frames in a row
            if (cap_more_) {
                cap_more_--;
                cap_seq_++;
                StartCapture();
            }
        } else if (g_capture.exchange(false) && CaptureOn()) {
            const char* n = diag::Env("XBE_CAPTURE_FRAMES");
            cap_more_ = n ? uint32_t(std::max(1l, std::strtol(n, nullptr, 10)) - 1) : 0;
            cap_seq_ = 0;
            StartCapture();
        }
        if (image && last_picture_ < 0) {
            MfxKeepAfterDof(mfx_hud_n_);
            FinishPicture(*image);
            MfxFrameGenerate(*image);
        }
        mfx_dof_rekeep_ = false;
        mfx_hud_n_ = 0;
        mfx_hud_from_ = UINT32_MAX;
        mfx_hud_unsafe_ = false;
        if (g_record_dump.exchange(false)) SaveRecorded();
        if (interp::Recording()) {
            if (last_picture_ >= 0) {
                const uint32_t n = uint32_t(std::popcount(taken_));
                for (uint32_t i = 0, k = 0; i < generated_count_; i++)
                    if (taken_ >> i & 1)
                        Record(generated_[i], i + 1 < generated_count_ ? interp::Note(i) : "the frame's own", ++k, n);
            } else if (image) {
                Record(*image, "the frame's own, alone", 1, 1);
            }
        }
        if (last_picture_ >= 0) MfxScaleKept();
        CommitAhead();  // (before the pictures' times: their work is not held to them)
        PacePictures();
        {
            PerfScope timing{g_perf.present};
            ShowFrame(image);
            EndShadingFrame();
            PollReports();
            ApplyRenderScale();
        }
        if (diag::Perf()) {
            LogPerf();
            driver_frames_++;
            if (PerfMs(driver_start_) >= 1000) {
                const double n = driver_frames_;
                LOGR("metal mfx: upscaler %s, generator %s, %s scaler, %s interpolator, %.1f motion passes and %.1f pictures between made a frame, %u pictures a frame | frame_generation %u, fps cap %u, monitor %.2f Hz",
                     app::Get().upscaler.c_str(), app::Get().frame_generator.c_str(), mfx_temporal_ ? "temporal" : mfx_scaler_ ? "spatial" : "no",
                     mfx_fg_ ? "an" : "no", double(mfx_motion_count_) / n, double(mfx_fg_count_) / n, Pictures(),
                     app::Get().frame_generation, app::Get().fps_cap, app::MonitorHz());
                mfx_motion_count_ = mfx_fg_count_ = 0;
                if (diag::Perf())
                    LOGR("metal mfx gpu ms/frame: motion pass %.2f, upscaler %.2f, interpolator %.2f, showing %.2f, the rest %.2f",
                         double(gpu_buckets_->ns[1].exchange(0)) / 1e6 / n, double(gpu_buckets_->ns[2].exchange(0)) / 1e6 / n,
                         double(gpu_buckets_->ns[3].exchange(0)) / 1e6 / n, double(gpu_buckets_->ns[4].exchange(0)) / 1e6 / n,
                         double(gpu_buckets_->ns[0].exchange(0)) / 1e6 / n);
                if (diag::Perf())
                    LOGR("metal mfx gpu ms/frame (more): HUD drawn again %.2f, kept copies %.2f, EASU+RCAS (FSR) %.2f; "
                         "showing is the rest of the display (HDR encode, overlay, a blit)",
                         double(gpu_buckets_->ns[5].exchange(0)) / 1e6 / n, double(gpu_buckets_->ns[6].exchange(0)) / 1e6 / n,
                         double(gpu_buckets_->ns[7].exchange(0)) / 1e6 / n);
                LOGR("metal gpu: %.1f ms of GPU time a frame in %.1f command buffers, %.1f render passes of %.1f "
                     "megapixels in all",
                     double(gpu_ns_->exchange(0)) / 1e6 / n, perf_commands_ / n, perf_passes_ / n,
                     double(perf_pixels_) / 1e6 / n);
                if (perf_ms_passes_ || perf_resolves_alone_)
                    LOGR("metal msaa: %.1f multisampled colour passes a frame, %.1f of them loading the samples; "
                         "%.1f resolves made as a pass ended, %.1f alone",
                         perf_ms_passes_ / n, perf_ms_loads_ / n, perf_resolves_folded_ / n, perf_resolves_alone_ / n);
                perf_ms_passes_ = perf_ms_loads_ = perf_resolves_folded_ = perf_resolves_alone_ = 0;
                perf_commands_ = perf_passes_ = 0;
                perf_pixels_ = 0;
                if (pass_samples_) LogPassTimes(n);
                LOGR("metal timing ms/frame: prepare %.2f targets %.2f vs %.2f textures/samplers %.2f ps/program %.2f "
                     "stream %.2f constants %.2f bind %.2f submit/queries %.2f",
                     driver_timing_[0] / n, driver_timing_[1] / n, driver_timing_[2] / n, driver_timing_[3] / n,
                     driver_timing_[4] / n, driver_timing_[5] / n, driver_timing_[6] / n, driver_timing_[7] / n,
                     driver_timing_[8] / n);
                std::fill(std::begin(driver_timing_), std::end(driver_timing_), 0.0);
                driver_frames_ = 0;
                driver_start_ = PerfClock::now();
            }
        }
        kept_geometry_.clear();
        serial_ = 0;
        keep_geometry_ = Pictures() > 1;  // the next frame to be drawn again
        // a frame's geometry and its drawing again in one store, as far as it goes: one started over between them
        // leaves the frame's kept geometry behind (KeptFor), so a frame starts a store of its own when the one in use
        // hasn't room for the last frame's, the ring grown when a frame overfills it
        for (Ring* r : {&vertices_, &indices_}) {
            const uint64_t wanted = uint64_t(r->frame_bytes) * 5 / 4;
            if (r->capacity && wanted > r->capacity && r->capacity < (256u << 20))
                NewStore(*r, std::min(256u << 20, std::bit_ceil(uint32_t(wanted * 2))));
            else if (r->capacity && r->capacity - r->next < wanted)
                NewStore(*r, r->capacity);
            r->frame_bytes = 0;
        }
        mfx_z_ = mfx_kept_ = mfx_late_ = mfx_pass_ = false;
        frame_++;
        MfxNextJitter();
        if (frame_ % 120 == 0) {
            for (auto it = textures_.begin(); it != textures_.end();)
                if (it->second.frame + 120 < frame_) {
                    replaced_.erase(it->first);
                    redrawn_.erase(it->first);
                    fonts_.erase(it->first);
                    packed_.erase(it->first);
                    lightmaps_.erase(it->first);
                    it = textures_.erase(it);
                } else {
                    ++it;
                }
        }
    }
    void Redisplay(bool = true) override {
        Pool pool;
        if (!queue_) return;
        Begin();
        ShowAgain();
        ApplyRenderScale();
        PollReports();
    }
    void SetHudDraw(HudDraw draw, void* self) override {
        hud_draw_ = draw;
        hud_self_ = self;
    }
    uint32_t Pictures() override {
        if (!queue_ || g_capture.load() || (SDL_GetWindowFlags(window_) & SDL_WINDOW_MINIMIZED)) return 1;
        if (MfxFgWanted()) return 1;  // MetalFX makes the picture between: the game draws once
        return PicturesWanted();
    }
    // own is always true here: no frame is drawn light (Light) and the last picture time is the frame's own
    void Keep(const Surface& front, bool /*own*/) override {
        Pool pool;
        KeepFirst(front);  // (what was left of the frame before shown first, scaled as it was)
        mfx_scaled_mask_ = 0;
        mfx_multi_frame_ = frame_;
        // the frame's own picture is done: its velocity filled in and set aside for its slot (the last)
        if (MotionInDraw()) MfxEndPicture(std::max(Pictures(), 1u) - 1);
        CommitAhead();
    }
    void Between(const Surface& front, uint32_t pass) override {
        Pool pool;
        KeepBetween(front, pass);
        if (MotionInDraw()) MfxEndPicture(pass - 1);  // (a picture drawn again, its slot the one before its number)
        CommitAhead();
    }
    void AsDrawn(bool same) override { as_drawn_ = same; }
    void Uncounted() override { uncounted_ = true; }
    void Pass() override {
        if (replaying_) serial_++;
    }
    void Replaying(bool on) override {
        if (on) MfxNextJitter();  // each picture drawn again a jitter of its own
        serial_ = 0;
        kept_next_ = 0;
        as_drawn_ = uncounted_ = false;
        SetReplaying(on);
    }
    bool Due(std::chrono::steady_clock::time_point& at) override { return PictureDue(at); }
    void Show() override {
        Pool pool;
        ShowDue();
    }
    void Sync(uint32_t data, uint32_t) override {
        Pool pool;
        PerfScope timing{g_perf.sync};
        if (!queue_) return;
        auto it = targets_.find(ResourceKey(data, false));
        if (it == targets_.end() || !it->second.drawn) return;
        Image& im = it->second;
        if (!Resolve(im)) return;
        TextureDesc guest;
        if (!DescribeSurface(im.surface, guest) || Format(guest.format).host != Host::BGRA8 || !guest.linear) return;
        g_perf.syncs++;
        const Image* source = &im;
        if (im.w != im.guest.w || im.h != im.guest.h) {
            if (!NativeColor(im.guest)) return;
            BlitColor(im, WholeImage(im), native_color_, WholeImage(native_color_), copy_sampler_);
            source = &native_color_;
        }
        const uint32_t pitch = guest.pitch ? guest.pitch : GuestPitch(im.guest.w);
        auto* out = static_cast<uint8_t*>(kernel::HostPtr(guest.data));
        if (!ReadBack(*source, im.guest.w, im.guest.h, pitch, out)) return;
        im.drawn = false;
        im.epoch = DirtyEpoch(im.data);
        im.signature = MemSig(guest.data, TotalSize(guest));
    }
    void SyncLate(uint32_t data) override { Sync(data, 0); }
    void SyncAll() override {
        Pool pool;
        if (!queue_) return;
        std::vector<uint8_t> px;
        SyncDrawn([&](Image& im, const TextureDesc& d) {
            const Image* source = &im;
            if (im.w != im.guest.w || im.h != im.guest.h) {
                if (!NativeColor(im.guest)) return false;
                BlitColor(im, WholeImage(im), native_color_, WholeImage(native_color_), copy_sampler_);
                source = &native_color_;
            }
            px.resize(size_t(im.guest.w) * im.guest.h * 4);
            if (!ReadBack(*source, im.guest.w, im.guest.h, im.guest.w * 4, px.data())) return false;
            StoreBgra(d, px.data(), static_cast<uint8_t*>(kernel::HostPtr(d.data)));
            return true;
        });
    }
    // XBE_INTERP_RECORD: a picture shown, kept at the console's size with its note in the ring
    void Record(const Image& picture, const std::string& note, uint32_t k, uint32_t n) {
        if (!picture.tex || picture.depth || picture.samples != 1) return;
        recorded_.resize(interp::Recording());
        Recorded& r = recorded_[recorded_next_++ % recorded_.size()];
        if (!ScratchColor(r.im, guest_frame_.w, guest_frame_.h)) return;
        BlitColor(picture, WholeImage(picture), r.im, WholeImage(r.im), blit_sampler_);
        char b[96];
        std::snprintf(b, sizeof(b), "frame %llu, picture %u of %u: ", (unsigned long long)frame_, k, n);
        r.note = b + note;
    }
    // F4: the kept pictures, oldest first, as bitmaps beside notes.txt in a folder of their own
    void SaveRecorded() {
        if (recorded_.empty()) {
            LOGR("interp: no pictures kept to save (XBE_INTERP_RECORD)");
            return;
        }
        const std::time_t now = std::time(nullptr);
        const std::tm tm = *std::localtime(&now);
        char stamp[32];
        std::snprintf(stamp, sizeof(stamp), "interp_%02d%02d%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
        std::error_code ec;
        std::filesystem::path dir = app::StateDir() / diag::CaptureDir() / stamp;
        for (int n = 2; std::filesystem::exists(dir, ec); n++)
            dir = app::StateDir() / diag::CaptureDir() / (std::string(stamp) + "-" + std::to_string(n));
        std::filesystem::create_directories(dir, ec);
        FILE* notes = OpenFile(dir / "notes.txt", "w");
        uint32_t saved = 0;
        for (size_t k = 0; k < recorded_.size(); k++) {
            Recorded& r = recorded_[(recorded_next_ + k) % recorded_.size()];
            if (!r.im.tex) continue;
            std::vector<uint8_t> px(size_t(r.im.w) * r.im.h * 4);
            if (!ReadBack(r.im, r.im.w, r.im.h, r.im.w * 4, px.data())) continue;
            char name[16];
            std::snprintf(name, sizeof(name), "%04u", saved++);
            WriteBmp(dir / (std::string(name) + ".bmp"), px, r.im.w, r.im.h);
            if (notes) std::fprintf(notes, "%s: %s\n", name, r.note.c_str());
        }
        if (notes) std::fclose(notes);
        LOGR("interp: %u pictures saved to %s", saved, dir.string().c_str());
    }
    void Flush() override {
        Pool pool;
        if (!queue_) return;
        Commit();
        PollReports(true);
    }
    void SetGamma(const uint8_t*) override {}  // Presentation gamma comes from app::Settings.
    void Note(const char* text) override {
        if (cap_) std::fprintf(cap_, "     note %s\n", text);
    }
    void ClearReport() override { counted_.clear(); }
    void GetReport(uint32_t report) override {
        Pool pool;
        if (!queue_) return;
        reports_.push_back({report, counted_});
        PollReports();
    }
};
}  // namespace

std::unique_ptr<Backend> CreateMetalBackend() { return std::make_unique<MetalBackend>(); }

}  // namespace gpu
