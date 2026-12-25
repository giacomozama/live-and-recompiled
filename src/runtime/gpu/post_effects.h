#pragma once
// The post effects the OpenGL renderer keeps (gpu/opengl.cpp): which target and view they
// are for, their order and their pass constants. Vulkan has its own.
//
// Self, the backend deriving from it (a friend of this) and from Targets (gpu/targets.h), has Targets' and:
//   PictureViewport and RenderSize
//   FullScreenPass(source, entry, destination, viewport, {Input...}, constants), into an Image or the screen
//   In and StencilIn: an image's color or depth, and its stencil, as a pass reads them
//   ViewportOf(width, height) and ViewportSize(viewport)
//   SmaaLookups(area, search), ClearColor(image), StencilSnapshot(depth) and OutlineSource()
//   HdrHighlights and KeepHdrWorld
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>

#include "app/app.h"
#include "gpu/backend.h"
#include "gpu/draw.h"
#include "gpu/interp.h"
#include "gpu/fsr_glsl.h"
#include "gpu/post_glsl.h"
#include "gpu/targets.h"

namespace gpu {

template <class Self, class Image, class Input>
class PostEffects {
protected:
    Image post_edges_, post_weights_, post_blend_, fsr_easu_;
    Image occlusion_, occlusion_blur_, motion_blur_, outline_;
    std::unordered_map<uint64_t, int> position_w_;
    uint64_t post_target_ = 0;
    uint64_t post_depth_ = 0;
    bool post_done_ = false, occlusion_done_ = false, view_ok_ = false, many_views_ = false;
    float post_zscale_ = 1;
    std::array<float, 4> view_viewport_[2], view_projection_[4];
    std::array<float, 4> camera_[3], previous_camera_[3];
    uint32_t camera_frame_ = 0, previous_camera_frame_ = 0;
    bool camera_seen_ = false, previous_camera_seen_ = false;

    bool Smaa(Image& source, Image& destination) {
        Self& self = Backend();
        Input area{}, search{};
        if (!self.SmaaLookups(area, search) || !self.ScratchColor(post_edges_, source.w, source.h) ||
            !self.ScratchColor(post_weights_, source.w, source.h))
            return false;
        const float params[8] = {1.0f / source.w, 1.0f / source.h, float(source.w), float(source.h)};
        const auto viewport = self.ViewportOf(source.w, source.h);
        self.ClearColor(post_edges_);
        return self.FullScreenPass(SmaaGlsl(0), "edges", post_edges_, viewport, {self.In(source)}, params) &&
               self.FullScreenPass(SmaaGlsl(1), "weights", post_weights_, viewport,
                                   {self.In(post_edges_), area, search}, params) &&
               self.FullScreenPass(SmaaGlsl(2), "blend", destination, viewport,
                                   {self.In(source), self.In(post_weights_)}, params);
    }
    // SMAA, unless a temporal upscaler anti-aliases the picture itself (Backend::UpscalerOwnsAa, where there is one)
    bool SmaaOn() { return app::Get().smaa && !BackendOwnsAa(Backend()); }
    // a backend that keeps the pause screen's picture (PausePicture) has the 3D's effects run before the first 2D
    bool PauseKeeping() {
        if constexpr (requires { Backend().pause_keep_; }) return Backend().pause_keep_;
        else return false;
    }
    void KeepPauseAfterPost(Image& target) {
        Self& self = Backend();
        if constexpr (requires { self.KeepPause(target); }) self.KeepPause(target);
    }
    // (named apart from the backend's own MotionKept and ResolveMotion: a base member of the same name satisfied the
    // requires checks below and called itself, and the trap that compiles to crashed Metal at its first draw)
    // a backend that writes the motion as it draws (MotionInDraw) needs the frame's view and depth, to fill in the
    // pixels no draw wrote by the camera's motion (ResolveMotion)
    bool KeptForMotion() {
        if constexpr (requires { Backend().MotionKept(); }) return Backend().MotionKept();
        else return false;
    }
    void FillMotion(Image& target) {
        if constexpr (requires { Backend().ResolveMotion(target); }) Backend().ResolveMotion(target);
    }
    bool PostWanted() {
        const auto& set = app::Get();
        return PauseKeeping() || KeptForMotion() || SmaaOn() || set.film_grain || set.chromatic_aberration ||
               (set.ambient_occlusion && g_view_constants.viewport >= 0) ||
               (set.motion_blur && g_view_constants.camera >= 0) || g_outlines.load(std::memory_order_relaxed);
    }
    void TrackView(const State& s, const Image* depth) {
        const auto& set = app::Get();
        const auto& vc = g_view_constants;
        if ((!set.ambient_occlusion && !set.motion_blur && !g_outlines.load(std::memory_order_relaxed) && !KeptForMotion()) ||
            !depth ||
            vc.viewport < 0 || vc.projection < 0 || !(s.vs_handle & 1) || !s.rs[kRsZEnable] || !s.zscale)
            return;
        const std::array<float, 4> vp[] = {s.vsc[size_t(vc.viewport)], s.vsc[size_t(vc.viewport + 1)]};
        std::array<float, 4> pr[4];
        for (int i = 0; i < 4; ++i) pr[i] = s.vsc[size_t(vc.projection + i)];
        // the off-diagonal zeros too, as Vulkan's TrackView: a program keeping other things in the first row (Frankie's
        // line draw in BarnInside) leaves the other three rows a projection's
        const bool perspective = pr[0][0] && !pr[0][1] && !pr[1][0] && pr[1][1] && !pr[2][0] && !pr[2][1] &&
                                 pr[2][3] && pr[3][0] == 0 && pr[3][1] == 0 && pr[3][2] == -1 && pr[3][3] == 0 &&
                                 vp[0][0] && vp[0][1] && vp[0][2];
        if (!perspective) return;
        if (view_ok_ && (vp[0] != view_viewport_[0] || vp[1] != view_viewport_[1])) many_views_ = true;
        std::copy(std::begin(vp), std::end(vp), view_viewport_);
        std::copy(std::begin(pr), std::end(pr), view_projection_);
        post_depth_ = ResourceKey(depth->data, true);
        post_zscale_ = s.zscale;
        view_ok_ = true;
        // the camera for a temporal upscaler: depth = A + B / distance (as the occlusion takes it), across: ndc = x row .
        // p / distance, so view x / distance = ndc / x[0] (the rows' offsets left out)
        if constexpr (requires { Backend().NoteViewCamera(std::declval<const float (&)[4]>()); }) {
            const float d[4] = {(vp[1][2] - vp[0][2] * pr[2][2]) / s.zscale, vp[0][2] * pr[2][3] / s.zscale,
                                1.0f / std::fabs(pr[0][0]), 1.0f / std::fabs(pr[1][1])};
            Backend().NoteViewCamera(d);
        }

        if (vc.camera < 0) return;
        const auto& tag = s.vsc[size_t(vc.camera + 3)];
        if (tag[3] != 1 || tag[1] != 0 || tag[2] != 0) return;
        const uint32_t frame = uint32_t(tag[0]);
        if (!camera_seen_ || frame != camera_frame_) {
            std::copy(std::begin(camera_), std::end(camera_), previous_camera_);
            previous_camera_frame_ = camera_frame_;
            previous_camera_seen_ = camera_seen_;
        }
        for (int i = 0; i < 3; ++i) camera_[i] = s.vsc[size_t(vc.camera + i)];
        camera_frame_ = frame;
        camera_seen_ = true;
    }
    Image* PostDepth(const Image& target) {
        if (!view_ok_ || many_views_) return nullptr;
        Self& self = Backend();
        auto it = self.targets_.find(post_depth_);
        if (it == self.targets_.end() || it->second.w != target.w || it->second.h != target.h) return nullptr;
        return self.Snapshot(it->second);
    }
    std::array<float, 20> ViewParams(const Image& target, float strength, float reach) const {
        const auto& s = view_viewport_[0];
        const auto& o = view_viewport_[1];
        const auto& x = view_projection_[0];
        const auto& y = view_projection_[1];
        const auto& z = view_projection_[2];
        return {1.0f / target.w,
                1.0f / target.h,
                strength,
                reach,
                float(target.guest.w),
                float(target.guest.h),
                (o[2] - s[2] * z[2]) / post_zscale_,
                s[2] * z[3] / post_zscale_,
                s[0],
                s[1],
                o[0],
                o[1],
                x[0],
                x[2],
                x[3],
                0,
                y[1],
                y[2],
                y[3],
                0};
    }
    void ApplyOcclusion(Image& target) {
        occlusion_done_ = true;
        const auto& set = app::Get();
        if (!set.ambient_occlusion) return;
        Self& self = Backend();
        Image* depth = PostDepth(target);
        if (!depth) return;
        Image* source = self.Snapshot(target);
        if (!source) return;
        const uint32_t w = (target.w + 1) / 2, h = (target.h + 1) / 2;
        if (!self.ScratchColor(occlusion_, w, h) || !self.ScratchColor(occlusion_blur_, w, h)) return;
        const auto params = ViewParams(target, float(set.ambient_occlusion_radius), set.ambient_occlusion / 100.0f);
        const auto small = self.ViewportOf(w, h);
        const auto full = self.ViewportOf(target.w, target.h);
        const Input z = self.In(*depth), ao = self.In(occlusion_);
        if (self.FullScreenPass(kOcclusionGlsl, "occlusion", occlusion_, small, {z, z}, params) &&
            self.FullScreenPass(kOcclusionGlsl, "blurx", occlusion_blur_, small, {ao, z}, params) &&
            self.FullScreenPass(kOcclusionGlsl, "blury", occlusion_, small, {self.In(occlusion_blur_), z}, params) &&
            self.FullScreenPass(kOcclusionGlsl, "apply", target, full, {self.In(*source), ao}, params))
            self.MarkWritten(target);
    }
    bool ApplyMotion(Image& source, Image& destination, const Image& target) {
        const auto& set = app::Get();
        if (!set.motion_blur || !camera_seen_ || !previous_camera_seen_ ||
            ((camera_frame_ - previous_camera_frame_) & 0xFFFFFF) != 1)
            return false;
        float path[12];
        if (!CameraMotion(camera_, previous_camera_, path)) return false;
        Image* depth = PostDepth(target);
        if (!depth) return false;
        const auto view = ViewParams(target, set.motion_blur / 100.0f, 0.06f);
        float params[32];
        std::copy(view.begin(), view.end(), params);
        std::copy(std::begin(path), std::end(path), params + view.size());
        Self& self = Backend();
        return self.FullScreenPass(kMotionBlurGlsl, "blur", destination, self.ViewportOf(target.w, target.h),
                                   {self.In(source), self.In(*depth)}, params);
    }
    // g_outlines: the stencil holding the marks (d3d::OutlineMark), the frame's depth buffer (TrackView) at the
    // picture's size, as Vulkan's ApplyPost finds it
    Image* OutlineMarks(const Image& target) {
        if (!g_outlines.load(std::memory_order_relaxed) || !post_depth_) return nullptr;
        Self& self = Backend();
        auto it = self.targets_.find(post_depth_);
        if (it == self.targets_.end() || it->second.w != target.w || it->second.h != target.h) return nullptr;
        return self.StencilSnapshot(it->second);
    }
    // the outlines round the marked players (kOutlineGlsl): the line one of the console's pixels wide, at least one
    // of the picture's, thinner past 600 units (6 m) where the frame's view is known
    bool ApplyOutline(Image& source, Image& destination, Image& marks, const Image& target) {
        const float width = std::max(1.0f, float(target.w) / float(std::max<uint32_t>(target.guest.w, 1)));
        const auto &vs = view_viewport_[0], &vo = view_viewport_[1], &vz = view_projection_[2];
        const bool known = view_ok_ && post_zscale_ != 0;
        const float params[] = {1.0f / target.w,
                                1.0f / target.h,
                                width,
                                600.0f,
                                known ? (vo[2] - vs[2] * vz[2]) / post_zscale_ : 0.0f,
                                known ? vs[2] * vz[3] / post_zscale_ : 0.0f,
                                known ? 1.0f : 0.0f,
                                g_silhouette.load(std::memory_order_relaxed) ? 2.0f : float(g_team_colors.load(std::memory_order_relaxed))};
        Self& self = Backend();
        const Input stencil = self.StencilIn(marks);
        return self.FullScreenPass(Self::OutlineSource(), "outline", destination,
                                   self.ViewportOf(target.w, target.h), {self.In(source), stencil, self.In(marks)},
                                   params);
    }
    // the draw's program's PositionWSource, kPosWUnknown without one
    int PosW(const State& s) {
        if (!(s.vs_handle & 1) || !s.vs || s.vs->program.empty()) return kPosWUnknown;
        EnsureProgramHash(s);
        auto [it, inserted] = position_w_.try_emplace(s.vs->hash, kPosWUnknown);
        if (inserted) it->second = PositionWSource(s.vs->program);
        return it->second;
    }
    // the effects, then the upscaler over the picture's 3D with them (a backend that has one)
    void ApplyPost(Image& target) {
        ApplyEffects(target);
        if constexpr (requires { Backend().PostDone(target); }) Backend().PostDone(target);
    }
    void ApplyEffects(Image& target) {
        post_done_ = true;
        Self& self = Backend();
        FillMotion(target);
        const auto& set = app::Get();
        const bool grade = set.film_grain || set.chromatic_aberration;
        const bool smaa = SmaaOn();
        if (!occlusion_done_) ApplyOcclusion(target);
        Image* marks = OutlineMarks(target);
        if (!smaa && !grade && !set.motion_blur && !marks) return;
        Image* source = self.Snapshot(target);
        if (!source) return;
        // each effect reads what the one before wrote, the last writes the target
        if (set.motion_blur) {
            if (!smaa && !grade && !marks) {
                if (ApplyMotion(*source, target, target)) self.MarkWritten(target);
                return;
            }
            if (self.ScratchColor(motion_blur_, target.w, target.h) && ApplyMotion(*source, motion_blur_, target))
                source = &motion_blur_;
        }
        if (marks) {
            if (!smaa && !grade) {
                if (ApplyOutline(*source, target, *marks, target)) self.MarkWritten(target);
                return;
            }
            if (self.ScratchColor(outline_, target.w, target.h) && ApplyOutline(*source, outline_, *marks, target))
                source = &outline_;
        }
        if (smaa) {
            if (!grade) {
                if (Smaa(*source, target)) self.MarkWritten(target);
                return;
            }
            if (self.ScratchColor(post_blend_, target.w, target.h) && Smaa(*source, post_blend_))
                source = &post_blend_;
        }
        if (!grade) return;
        const float params[] = {1.0f / target.w,
                                1.0f / target.h,
                                float(target.w),
                                float(target.h),
                                set.chromatic_aberration / 100.0f,
                                set.film_grain / 100.0f,
                                float(self.frame_ % 1024),
                                0.0f};
        if (self.FullScreenPass(kPostGlsl, "grade", target, self.ViewportOf(target.w, target.h), {self.In(*source)},
                                params))
            self.MarkWritten(target);
    }
    // a picture about to be shown: the effects run over it, if no 2D drawn over the frame had them run
    void FinishPost(Image& image) {
        FillMotion(image);
        if (post_done_ || post_target_ != ResourceKey(image.data, false)) return;
        if (PostWanted()) ApplyPost(image);
        KeepPauseAfterPost(image);
        Backend().KeepHdrWorld(image);
    }
    // the next picture's view and effects start over
    void ResetView() {
        post_target_ = 0;
        post_done_ = occlusion_done_ = view_ok_ = many_views_ = false;
    }
    // each draw: the 3D's target and view noted, the effects applied before the first 2D drawn over it
    void TrackPost(const State& state, const Assembled& assembled, bool program, Image* target, Image* depth) {
        Self& self = Backend();
        if (!target || post_done_ || (!PostWanted() && !self.HdrHighlights())) return;
        // the HUD drawn again at the output's size is over a picture whose effects are done
        if constexpr (requires { self.hud_replay_; })
            if (self.hud_replay_) return;
        const int w_source = program ? PosW(state) : kPosWUnknown;
        const auto key = ResourceKey(target->data, false);
        const bool flat = ScreenSpace(state, assembled, w_source);
        if (flat && !occlusion_done_ && post_target_ && app::Get().ambient_occlusion) {
            bool uses_frame = key == post_target_;
            for (uint32_t header : state.textures) {
                if (uses_frame) break;
                TextureDesc texture;
                uses_frame = header && Describe(header, texture) && ResourceKey(texture.data, false) == post_target_;
            }
            // not the shrink into the screen grab (g_grab_texture): 3D is drawn after it
            if (uses_frame && key != post_target_) {
                TextureDesc grab;
                const uint32_t tex = g_grab_texture.load(std::memory_order_relaxed);
                if (tex && Describe(tex, grab) && ResourceKey(grab.data, false) == key) uses_frame = false;
            }
            auto it = self.targets_.find(post_target_);
            if (uses_frame && it != self.targets_.end()) ApplyOcclusion(it->second);
        }
        if (target->guest.w != self.guest_frame_.w || target->guest.h != self.guest_frame_.h) return;
        // a draw of the game's HUD or menus onto the 3D's target (d3d::HudSpan) starts the 2D as a screen-space one does:
        // some are drawn as models, and the frame's 3D never ended before them (a backend that draws the HUD again at
        // the output's size, HudAtSpan)
        bool hud_span = false;
        if constexpr (requires { self.HudAtSpan(); })
            hud_span = !flat && post_target_ == key && interp::g_run_tag.hud_span;
        if (!flat && !hud_span) {
            post_target_ = key;
            TrackView(state, depth);
            return;
        }
        if (post_target_ != key) return;
        TextureDesc texture;
        // (the vignette samples the screen grab but is 2D: with frame generation it starts the HUD, d3d::Screen2D)
        bool screen_2d = false;
        if constexpr (requires { self.FgScreen2D(); }) screen_2d = self.FgScreen2D();
        if (!hud_span && !screen_2d && state.textures[0] && Describe(state.textures[0], texture) &&
            self.targets_.count(ResourceKey(texture.data, Format(texture.format).depth)))
            return;
        ApplyPost(*target);
        KeepPauseAfterPost(*target);
        self.KeepHdrWorld(*target);
    }
    // FSR 1: the picture upscaled to the output (EASU, or SGSR 1 in its place with the upscaler setting "sgsr1") where
    // it is smaller, then sharpened onto the screen (RCAS; not over SGSR 1's upscale, which takes the sharpness itself).
    // already_scaled: the picture came out of an upscaler (MetalFX's) and is only a little smaller than the output:
    // no second upscale pass, RCAS reads it through the linear sampler at the output's pixels (a bilinear step up,
    // sharpened, in one pass)
    template <class Screen, class Viewport>
    bool DrawFsr(Image& picture, Screen&& screen, const Viewport& viewport, bool already_scaled = false,
                 float upscaled_sharpness = -1.0f) {
        Self& self = Backend();
        const auto& set = app::Get();
        const auto [screen_w, screen_h] = Self::ViewportSize(viewport);
        const uint32_t width = self.RenderSize(screen_w), height = self.RenderSize(screen_h);
        // upscaled_sharpness: the picture came out of a temporal upscaler: that sharpness (its alpha the fur mark)
        const float fur_sharpening = picture.fur_frame != UINT64_MAX ? set.fur_sharpness / 100.0f : 1.0f;
        const bool sgsr = set.upscaler == "sgsr1";
        Image* source = &picture;
        float sharpening = upscaled_sharpness >= 0 ? upscaled_sharpness : set.fsr_sharpness / 100.0f;
        // (an upscaler's picture only a little smaller than the screen goes straight to RCAS, which reads it at the
        // screen's pixels; one much smaller, a temporal output kept at half the screen, is upscaled first as any other)
        const bool close = picture.w * 10 >= width * 9 && picture.h * 10 >= height * 9;
        if (!(already_scaled && close) && (picture.w < width || picture.h < height)) {
            const float ratio_x = float(picture.w) / width, ratio_y = float(picture.h) / height;
            const float inv_w = 1.0f / picture.w, inv_h = 1.0f / picture.h;
            float constants[] = {ratio_x,       ratio_y,        0.5f * ratio_x - 0.5f, 0.5f * ratio_y - 0.5f,
                                 inv_w,         inv_h,          inv_w,                 -inv_h,
                                 -inv_w,        2 * inv_h,      inv_w,                 2 * inv_h,
                                 0.0f,          4 * inv_h,      float(width),          float(height),
                                 fur_sharpening, 0.0f,          0.0f,                  0.0f};
            if (sgsr) {
                // con0 the input's texel size and size; con4 the edge threshold, the sharpness and the edge direction
                constants[0] = inv_w;
                constants[1] = inv_h;
                constants[2] = float(picture.w);
                constants[3] = float(picture.h);
                constants[17] = 8.0f / 255.0f;
                constants[18] = set.fsr_sharpness / 100.0f;
                constants[19] = 1.0f;
            }
            if (!self.ScratchColor(fsr_easu_, width, height) ||
                !self.FullScreenPass(kFsrGlsl, sgsr ? "sgsr" : "easu", fsr_easu_, self.ViewportOf(width, height), {self.In(picture)},
                                     constants))
                return false;
            source = &fsr_easu_;
            if (sgsr) sharpening = 0.0f;
        }
        // con1.w the colour vision simulation (none here); con2.x no separate fur mark, con2.y the fade
        const float constants[] = {1.0f / width,
                                   1.0f / height,
                                   sharpening,
                                   0.0f,
                                   fur_sharpening,
                                   float(set.gamma) / 220.0f,
                                   float(set.brightness) / 100.0f,
                                   0.0f,
                                   0.0f,
                                   g_fade.load(),
                                   0.0f,
                                   0.0f};
        return self.FullScreenPass(kFsrGlsl, "rcas", screen, viewport, {self.In(*source)}, constants);
    }

private:
    Self& Backend() { return static_cast<Self&>(*this); }
};

}  // namespace gpu
