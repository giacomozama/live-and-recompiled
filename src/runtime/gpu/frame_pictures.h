#pragma once
// Frame generation as the OpenGL renderer does it (gpu/opengl.cpp): the frame's pictures kept
// as they are drawn, shown on a schedule spread over the frame, and counted for the frame rate. Vulkan has its own.
//
// Self, the backend deriving from this (a friend of it) and from Targets, has hud_, FinishPicture(image, slot),
// CopyPicture(source, destination) and Display: DisplayKept(slot, count), a kept picture, and
// DisplayAlone(image, count), a frame shown by itself (null: the last one presented)
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <utility>

#include "app/app.h"
#include "gpu/draw.h"
#include "gpu/hud_split.h"
#include "gpu/targets.h"

namespace gpu {

template <class Self, class Image>
class FramePictures {
protected:
    std::array<Image, 4> generated_;
    uint32_t taken_ = 0, generated_count_ = 0, next_picture_ = 0;
    int last_picture_ = -1;
    bool replaying_ = false, keeping_pictures_ = false;
    bool frame_shown_ = false;  // a picture of the frame being shown has gone up (ShowDue)
    std::chrono::steady_clock::time_point schedule_{};
    std::chrono::steady_clock::duration picture_interval_{};
    // the frame's pictures paced: the frame time smoothed (period_) and the time a frame's first picture is planned for
    // on a steady beat (anchor_), PacePictures
    std::chrono::steady_clock::duration period_{};
    std::chrono::steady_clock::time_point anchor_{}, first_at_{};
    uint64_t shown_ = 0;  // the target last presented
    std::chrono::steady_clock::time_point last_{};
    std::chrono::steady_clock::time_point fps_since_{};
    uint32_t fps_pictures_ = 0;
    float fps_ = 0;

    // Backend::Pictures, where there is a window to show them in
    static uint32_t PicturesWanted() {
        const auto& set = app::Get();
        const uint32_t wanted = std::clamp(set.frame_generation, 1u, 4u);
        if (!app::Vsync(set) || wanted == 1) return wanted;
        // A 60 Hz display with VSync can present one picture per 60 Hz game frame.
        return std::min(wanted, std::max(1u, (app::MonitorRefresh() + 1) / 60));
    }
    // the pictures a frame is drawn as at most: the setting's, and with vsync (PicturesInStep) as many as it asks
    // however often the display refreshes, the ones shown in step with it (InStepRate)
    static uint32_t PicturesInStep() {
        const auto& set = app::Get();
        const uint32_t wanted = std::clamp(set.frame_generation, 1u, 4u);
        if (app::Vsync(set) && !set.fps_cap) return PicturesWanted();  // (no rate to step by)
        return wanted;
    }
    // the pictures a second the display shows per frame the game draws, when the setting asks for more than it
    // shows (180 on 165 Hz, vsync): the game stays at its rate and the pictures go a refresh apart (2.75 a frame: 3,
    // 3, 3, 2), each drawn at its own time (StepTimes), as Vulkan's. 0 where every picture fits, or without vsync
    static double InStepRate() {
        const auto& set = app::Get();
        const uint32_t most = std::clamp(set.frame_generation, 1u, 4u);
        if (!app::Vsync(set) || most <= 1 || !set.fps_cap) return 0;
        const double hz = app::MonitorHz();
        if (double(most * set.fps_cap) <= hz + 0.5) return 0;
        return std::clamp(hz / double(set.fps_cap), 1.0, double(most));
    }
    // Backend::Keep: what is left of the frame before shown, and this one's own picture kept as its last (count: the
    // pictures' places, the frame's own the last of them; own false: only started, not shown). Without count the
    // setting's, and with vsync as many as the display shows in a frame
    void KeepFirst(const Surface& front, bool own = true, uint32_t count = 0) {
        if (next_picture_ < generated_count_ && last_picture_ >= 0) Backend().DisplayKept(last_picture_, true);
        if (count) {
            generated_count_ = std::clamp(count, 2u, 4u);
        } else {
            generated_count_ = std::clamp(app::Get().frame_generation, 2u, 4u);
            if (app::Vsync(app::Get())) generated_count_ = std::clamp((app::MonitorRefresh() + 1) / 60, 2u, generated_count_);
        }
        next_picture_ = generated_count_;
        taken_ = 0;
        keeping_pictures_ = true;
        if (own) {
            KeepPicture(front, generated_count_ - 1);
        } else if (Image* picture = Backend().Target(front, false)) {
            // the frame's own isn't shown: finished all the same, its post work and motion done, nothing kept
            Backend().CpuWrite(*picture);
            Backend().FinishPicture(*picture, generated_count_ - 1);
            if constexpr (requires { Backend().UpscaledPicture(*picture); }) (void)Backend().UpscaledPicture(*picture);
        }
    }
    // Backend::Between: a picture drawn again, before the frame's own
    void KeepBetween(const Surface& front, uint32_t pass) {
        if (pass < generated_count_) KeepPicture(front, pass - 1);
    }
    void SetReplaying(bool on) {
        Self& self = Backend();
        if (on && !self.hud_.rolled) {  // the frame's draws again take its own boxes
            self.hud_.Roll(self.guest_frame_.w);
            self.hud_.rolled = true;
        }
        replaying_ = on;
    }
    bool PictureDue(std::chrono::steady_clock::time_point& at) const {
        if (next_picture_ >= generated_count_) return false;
        at = schedule_;
        return true;
    }
    // the kept pictures due by now: the latest of them shown
    void ShowDue() {
        const auto now = std::chrono::steady_clock::now();
        while (next_picture_ < generated_count_ && schedule_ <= now) {
            // a picture after the frame's first goes up once the GPU is done with the one before it (SwapDone), and
            // those after it keep their spacing from then: timed from the CPU alone, a GPU behind (the frame's
            // redraws queued ahead of the first) had the pictures come out together, a short gap and a long one.
            // Polled every half a millisecond until then, as Vulkan's TimeHeld does
            if (frame_shown_ && !Backend().SwapDone()) {
                schedule_ = now + std::chrono::microseconds(500);
                return;
            }
            const uint32_t slot = next_picture_++;
            schedule_ += picture_interval_;
            if ((taken_ & (1u << slot)) && (schedule_ > now || int(slot) == last_picture_)) {
                Backend().DisplayKept(int(slot), true);
                frame_shown_ = true;
                break;
            }
        }
    }
    // Backend::Present's start: the front buffer's target (null: none), noted as the one shown
    Image* FrontPicture(const Surface& front) {
        Self& self = Backend();
        if (!std::exchange(self.hud_.rolled, false)) self.hud_.Roll(self.guest_frame_.w);
        Image* image = self.Target(front, false);
        if (image) {
            self.CpuWrite(*image);
            shown_ = ResourceKey(front.data, false);
        }
        // what is left of the frame before, if this one kept no pictures
        if (!keeping_pictures_ && next_picture_ < generated_count_ && last_picture_ >= 0)
            self.DisplayKept(last_picture_, true);
        // the last of the pictures kept (the frame's own, unless it isn't shown)
        last_picture_ = keeping_pictures_ && taken_ ? int(std::bit_width(taken_)) - 1 : -1;
        keeping_pictures_ = false;
        return image;
    }
    // the time between this frame's pictures, and when the first goes up. A frame's pictures were timed from the moment
    // the renderer reached its Present, which moves with what the frame cost to draw, and spaced by the last frame's
    // own time over their number, a slow frame's hitch in the next one's spacing too: pictures unevenly apart.
    // Now the frame time is smoothed, and the first picture is planned on a steady beat of it: one that comes early is
    // held to the beat (by up to half the spacing of its pictures), one that comes late goes up at once and the beat stays, to catch up
    void PacePictures() {
        using Duration = std::chrono::steady_clock::duration;
        const auto now = std::chrono::steady_clock::now();
        const auto pictures = last_picture_ < 0 ? 1 : std::popcount(taken_);
        const auto elapsed = last_ == decltype(last_){} ? Duration(std::chrono::milliseconds(16)) : now - last_;
        const Duration measured = std::clamp(elapsed, Duration(std::chrono::milliseconds(4)), Duration(std::chrono::milliseconds(50)));
        // a change of rate (a cap changed, a hold, a loading screen) is taken at once, the rest averaged
        if (period_ == Duration{} || measured > period_ + period_ / 4 || measured < period_ - period_ / 4) period_ = measured;
        else period_ += (measured - period_) / 8;
        picture_interval_ = period_ / pictures;
        if (anchor_ == decltype(anchor_){}) anchor_ = now;
        else anchor_ += period_;
        // held by no more than half the spacing of the pictures: the last of them is that far from the next frame's
        // Present, which takes up whatever of the frame is still unshown (held longer, the last picture was lost)
        if (anchor_ + period_ / 2 < now || anchor_ > now + picture_interval_ / 2) anchor_ = now;
        first_at_ = std::max(anchor_, now);
        last_ = now;
    }
    // the frame by itself, or the first of its pictures at its time and the others on the schedule
    void ShowFrame(Image* image) {
        if (last_picture_ < 0) {
            next_picture_ = generated_count_;
            Backend().DisplayAlone(image, true);
        } else {
            next_picture_ = 0;
            frame_shown_ = false;
            schedule_ = first_at_;
            ShowDue();
        }
    }
    // Backend::Redisplay: what is on screen again, with this moment's overlay
    void ShowAgain() {
        next_picture_ = generated_count_;
        if (last_picture_ < 0) Backend().DisplayAlone(nullptr, true);
        else Backend().DisplayKept(last_picture_, true);
    }
    // a picture shown, in the frame rate
    void CountPicture() {
        const auto now = std::chrono::steady_clock::now();
        if (fps_since_ == decltype(fps_since_){} || now - fps_since_ > std::chrono::seconds(2)) {
            fps_since_ = now;
            fps_pictures_ = 0;
        } else if (++fps_pictures_; now - fps_since_ >= std::chrono::milliseconds(500)) {
            fps_ = fps_pictures_ / std::chrono::duration<float>(now - fps_since_).count();
            fps_since_ = now;
            fps_pictures_ = 0;
        }
    }

private:
    void KeepPicture(const Surface& front, uint32_t slot) {
        Self& self = Backend();
        Image* picture = self.Target(front, false);
        if (!picture) return;
        self.CpuWrite(*picture);
        self.FinishPicture(*picture, slot);
        auto& copy = generated_[slot];
        // a backend with a temporal upscaler keeps the picture it made, at the output's size
        Image* kept = picture;
        if constexpr (requires { self.UpscaledPicture(*picture); }) kept = &self.UpscaledPicture(*picture);
        if (!self.ScratchColor(copy, kept->w, kept->h)) return;
        self.CopyPicture(*kept, copy);
        copy.fur_frame = picture->fur_frame;
        taken_ |= 1u << slot;
    }
    Self& Backend() { return static_cast<Self&>(*this); }
};

}  // namespace gpu
