    // ---- FSR 3's frame generation (gpu/fsr3_fg_passes.h: AMD's frame interpolation and optical flow shaders, its dispatch
    // as fsr3_fg.cpp redoes it for Vulkan, with its comments there), run as GL 4.3 compute shaders. Included inside
    // OpenGLBackend (opengl.cpp) after the upscaler's, in its public part.
    //
    // With the setting on the game draws each frame once (Pictures is 1) and the picture between this frame's and the
    // frame before's is made at the frame's Present (FgFrame), from the two pictures as they are shown and this
    // frame's 3D depth and motion (PostDone kept them: FgNote). The pictures are then the frame's kept ones
    // (generated_), shown on the schedule the redrawn pictures are (frame_pictures.h): the ones made first, the frame's
    // own last. A frame with no 3D, or the first after one, shows its own picture over again.

    // the setting asks for it, on a context that can run it
    bool FgAsked() const { return fg_want_; }
    // each picture shown: whether the settings ask for it
    void FgSettings() {
        const app::Settings& set = app::Get();
        const bool want = fsr_gl_ok_ && !fg_failed_ && set.frame_generator == "fsr3" && set.frame_generation >= 2 &&
                          set.frame_generation <= 1 + fsr3::kFgMaxBetween;
        if (want != fg_want_) {
            fg_want_ = want;
            fg_reset_ = true;
            fg_noted_ = false;
            LOGR("opengl: frame generation: %s", want ? "FSR 3" : "the game's");
        }
    }

    // the passes made: compiled the first time it is asked for (about a second), false when they can't be
    bool FgPrepare() {
        if (fg_prepared_) return true;
        const auto t0 = std::chrono::steady_clock::now();
        GLint units = 8;
        gl::GetIntegerv(GL_MAX_IMAGE_UNITS, &units);
        for (int p = 0; p < fsr3::kFgPassCount; p++) {
            std::vector<uint32_t> spv;
            std::string err, source;
            if (!fsr3::CompileFgPass(p, true, spv, err, kGlEs) ||
                !ComputeToDriverGlsl(spv, kGlEs ? 320 : 430, source, fg_samplers_[p], fg_images_[p], err, kGlEs)) {
                LOGR("opengl: FSR 3's frame generation, %s: %s", fsr3::FgPassName(p), err.c_str());
                return false;
            }
            if (GLint(fg_images_[p].size()) > units) {
                LOGR("opengl: FSR 3's frame generation, %s: %zu storage images, the context's %d units", fsr3::FgPassName(p),
                     fg_images_[p].size(), int(units));
                return false;
            }
            const GLuint shader = gl::CreateShader(GL_COMPUTE_SHADER);
            const char* text = source.c_str();
            gl::ShaderSource(shader, 1, &text, nullptr);
            gl::CompileShader(shader);
            GLint ok = 0;
            gl::GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
            if (!ok) {
                char log[2048] = {};
                gl::GetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
                LOGR("opengl: FSR 3's frame generation, %s doesn't compile: %s", fsr3::FgPassName(p), log);
                gl::DeleteShader(shader);
                return false;
            }
            fg_program_[p] = gl::CreateProgram();
            gl::AttachShader(fg_program_[p], shader);
            gl::LinkProgram(fg_program_[p]);
            gl::DeleteShader(shader);
            gl::GetProgramiv(fg_program_[p], GL_LINK_STATUS, &ok);
            if (!ok) {
                char log[2048] = {};
                gl::GetProgramInfoLog(fg_program_[p], sizeof(log) - 1, nullptr, log);
                LOGR("opengl: FSR 3's frame generation, %s doesn't link: %s", fsr3::FgPassName(p), log);
                return false;
            }
        }
        gl::GenSamplers(2, fg_sampler_);
        for (int i = 0; i < 2; i++) {
            gl::SamplerParameteri(fg_sampler_[i], GL_TEXTURE_MIN_FILTER, i ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
            gl::SamplerParameteri(fg_sampler_[i], GL_TEXTURE_MAG_FILTER, i ? GL_LINEAR : GL_NEAREST);
            for (GLenum axis : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R})
                gl::SamplerParameteri(fg_sampler_[i], axis, GL_CLAMP_TO_EDGE);
        }
        gl::GenBuffers(kFgBuffers, fg_cb_);
        gl::GenBuffers(1, &fg_counters_);
        gl::GenFramebuffers(1, &fg_fbo_);
        fg_prepared_ = true;
        LOGR("opengl: FSR 3's frame generation shaders compiled in %.0f ms",
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return true;
    }

    // one image of the generator: its format, kept as FsrImage keeps the upscaler's
    struct FgFormat {
        GLenum internal, format, type;
    };
    static constexpr FgFormat kFgR32ui{GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT};
    static constexpr FgFormat kFgR8ui{GL_R8UI, GL_RED_INTEGER, GL_UNSIGNED_BYTE};
    static constexpr FgFormat kFgRg16i{GL_RG16I, GL_RG_INTEGER, GL_SHORT};
    static constexpr FgFormat kFgRgba16f{GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT};
    static constexpr FgFormat kFgRg8{GL_RG8, GL_RG, GL_UNSIGNED_BYTE};
    static constexpr FgFormat kFgR32f{GL_R32F, GL_RED, GL_FLOAT};
    static constexpr FgFormat kFgRg16f{GL_RG16F, GL_RG, GL_HALF_FLOAT};
    bool FgMake(FsrImage& im, const FgFormat& f, uint32_t w, uint32_t h, uint32_t levels = 1) {
        return FsrMake(im, f.internal, f.format, f.type, w, h, levels);
    }
    // every level of an image set to zero (the value of an integer one for its first word: u)
    void FgClear(FsrImage& im, uint32_t u = 0) {
        SetDrawFbo(fg_fbo_);
        Neutral();
        const GLuint uvalue[4] = {u, 0, 0, 0};
        const GLint ivalue[4] = {};
        const float fvalue[4] = {};
        for (uint32_t l = 0; l < im.levels; l++) {
            gl::FramebufferTexture(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, im.id(), GLint(l));
            if (im.internal == GL_R32UI || im.internal == GL_R8UI) gl::ClearBufferuiv(GL_COLOR, 0, uvalue);
            else if (im.internal == GL_RG16I || im.internal == GL_RGBA16I) gl::ClearBufferiv(GL_COLOR, 0, ivalue);
            else gl::ClearBufferfv(GL_COLOR, 0, fvalue);
        }
    }
    // its images for these sizes (any made before released), cleared (frameinterpolationCreate, opticalflowCreate)
    bool FgCreate(uint32_t rw, uint32_t rh, uint32_t dw, uint32_t dh) {
        FgRelease();
        if (rw > dw || rh > dh) {
            LOGR("opengl: FSR 3's frame generation: a render size %ux%u past the picture's %ux%u", rw, rh, dw, dh);
            return false;
        }
        const uint32_t py_w = std::max(dw / 2, 1u), py_h = std::max(dh / 2, 1u);
        const uint32_t py_levels = std::min(uint32_t(std::floor(std::log2(float(std::max(py_w, py_h))))) + 1, fsr3::kPyramidMips);
        std::array<std::pair<uint32_t, uint32_t>, fsr3::kOfLevels> flow_size;
        flow_size[0] = {(dw + 7) / 8, (dh + 7) / 8};
        for (uint32_t l = 1; l < fsr3::kOfLevels; l++)
            flow_size[l] = {(flow_size[l - 1].first + 1) / 2, (flow_size[l - 1].second + 1) / 2};
        const uint32_t hist_width = fsr3::kHistogramBins * fsr3::kHistogramsPerDim * fsr3::kHistogramsPerDim;
        bool ok = FgMake(fg_recon_prev_, kFgR32ui, rw, rh) && FgMake(fg_recon_interp_, kFgR32ui, rw, rh) &&
                  FgMake(fg_game_x_, kFgR32ui, rw, rh) && FgMake(fg_game_y_, kFgR32ui, rw, rh) &&
                  FgMake(fg_flow_x_, kFgR32ui, rw, rh) && FgMake(fg_flow_y_, kFgR32ui, rw, rh) &&
                  FgMake(fg_pyramid_, kFgRgba16f, py_w, py_h, py_levels) && FgMake(fg_disocclusion_, kFgRg8, rw, rh) &&
                  FgMake(fg_dilated_depth_, kFgR32f, rw, rh) && FgMake(fg_dilated_motion_, kFgRg16f, rw, rh) &&
                  FgMake(fg_dummy_, kFgRg8, 1, 1) && FgMake(fg_scd_histogram_, kFgR32ui, hist_width, 1) &&
                  FgMake(fg_scd_previous_, kFgR32f, hist_width, 1) && FgMake(fg_scd_temp_, kFgR32ui, 3, 1) &&
                  FgMake(fg_scd_output_, kFgR32ui, 3, 1) &&
                  FgMake(fg_flow_vector_, kFgRg16i, flow_size[0].first, flow_size[0].second);
        for (uint32_t i = 0; i < 2 && ok; i++)
            for (uint32_t l = 0; l < fsr3::kOfLevels && ok; l++)
                ok = FgMake(fg_of_input_[i][l], kFgR8ui, std::max(dw >> l, 1u), std::max(dh >> l, 1u)) &&
                     FgMake(fg_of_flow_[i][l], kFgRg16i, flow_size[l].first, flow_size[l].second);
        if (!ok) {
            LOGR("opengl: FSR 3's frame generation: its images couldn't be made for %ux%u to %ux%u", rw, rh, dw, dh);
            FgRelease();
            return false;
        }
        for (FsrImage* im : FgAllImages()) FgClear(*im);
        const GLuint zero[2] = {};
        gl::BindBuffer(GL_SHADER_STORAGE_BUFFER, fg_counters_);
        gl::BufferData(GL_SHADER_STORAGE_BUFFER, sizeof zero, zero, GL_DYNAMIC_DRAW);
        // defaults (frameinterpolationCreate)
        fg_fi_ = {};
        fg_fi_.max_render_size[0] = int32_t(rw);
        fg_fi_.max_render_size[1] = int32_t(rh);
        fg_fi_.interpolation_rect_size[0] = int32_t(dw);
        fg_fi_.interpolation_rect_size[1] = int32_t(dh);
        fg_of_ = {};
        fg_of_.input_luma_resolution[0] = int32_t(dw);
        fg_of_.input_luma_resolution[1] = int32_t(dh);
        fg_frame_index_ = 0;
        fg_dispatches_ = 0;
        fg_size_ = {rw, rh, dw, dh};
        LOGR("opengl: FSR 3's frame generation: %ux%u render, %ux%u picture", rw, rh, dw, dh);
        return true;
    }
    std::vector<FsrImage*> FgAllImages() {
        std::vector<FsrImage*> all{&fg_recon_prev_,  &fg_recon_interp_,  &fg_game_x_,       &fg_game_y_,      &fg_flow_x_,
                                   &fg_flow_y_,      &fg_pyramid_,       &fg_disocclusion_, &fg_dilated_depth_, &fg_dilated_motion_,
                                   &fg_dummy_,       &fg_scd_histogram_, &fg_scd_previous_, &fg_scd_temp_,    &fg_scd_output_,
                                   &fg_flow_vector_};
        for (auto* set : {&fg_of_input_, &fg_of_flow_})
            for (auto& chain : *set)
                for (FsrImage& t : chain) all.push_back(&t);
        return all;
    }
    void FgRelease() {
        for (FsrImage* im : FgAllImages()) *im = FsrImage{};
        fg_size_ = {};
    }
    // everything it made, with the context still there
    void FgDestroy() {
        FgRelease();
        for (GLuint& p : fg_program_)
            if (p) gl::DeleteProgram(p), p = 0;
        if (fg_sampler_[0]) gl::DeleteSamplers(2, fg_sampler_), fg_sampler_[0] = fg_sampler_[1] = 0;
        if (fg_cb_[0]) gl::DeleteBuffers(kFgBuffers, fg_cb_), fg_cb_[0] = 0;
        if (fg_counters_) gl::DeleteBuffers(1, &fg_counters_), fg_counters_ = 0;
        if (fg_fbo_) {
            gl::DeleteFramebuffers(1, &fg_fbo_);
            bound_.valid = false;
            fg_fbo_ = 0;
        }
        fg_prepared_ = false;
        for (Image* im : {&fg_prev_, &fg_depth_, &fg_3d_, &fg_out_[0], &fg_out_[1], &fg_out_[2]}) *im = Image{};
    }

    // what a pass binds: a texture (a level of it, as a storage image in its format), or a constant buffer
    struct FgSlot {
        GLuint tex = 0, buffer = 0;
        GLint level = 0;
        GLenum internal = 0;
    };
    using FgSlots = std::map<std::string, FgSlot>;  // "S:NAME", "U:NAME", "C:NAME"
    static FgSlot FgOf(const FsrImage& im, GLint level = 0) { return {im.id(), 0, std::min<GLint>(level, GLint(im.levels) - 1), im.internal}; }
    static FgSlot FgOf(const Image& im) { return {im.tex.get(), 0, 0, GL_RGBA8}; }
    // a constant buffer holding these bytes (a ring of them: each dispatch's stay until it is made)
    FgSlot FgStage(const void* data, size_t bytes) {
        uint8_t block[256] = {};
        std::memcpy(block, data, std::min(bytes, sizeof block));
        const GLuint buffer = fg_cb_[fg_cb_next_++ % kFgBuffers];
        gl::BindBuffer(GL_UNIFORM_BUFFER, buffer);
        gl::BufferData(GL_UNIFORM_BUFFER, sizeof block, block, GL_STREAM_DRAW);
        FgSlot s;
        s.buffer = buffer;
        return s;
    }
    // a pass recorded with these bindings: what it declares by name, what slots lack left to the dummy (a sampled one)
    bool FgDispatch(int pass, const FgSlots& slots, uint32_t x, uint32_t y, uint32_t z = 1) {
        const std::vector<fsr3::FgBinding>& binds = fsr3::FgBindings(pass);
        auto slot = [&](char kind, uint32_t binding) -> const FgSlot* {
            for (const fsr3::FgBinding& b : binds)
                if (b.kind == kind && b.binding == binding) {
                    const auto it = slots.find(std::string(1, kind) + ":" + b.name);
                    return it == slots.end() ? nullptr : &it->second;
                }
            return nullptr;
        };
        gl::UseProgram(fg_program_[pass]);
        for (const fsr3::FgBinding& b : binds) {
            if (b.kind != 'C' && !b.buffer) continue;
            const FgSlot* s = slot(b.kind, b.binding);
            if (!s) {
                LOGR("opengl: FSR 3's frame generation: %s has nothing for %c:%s", fsr3::FgPassName(pass), b.kind, b.name.c_str());
                return false;
            }
            if (b.kind == 'C') gl::BindBufferRange(GL_UNIFORM_BUFFER, b.binding, s->buffer, 0, 256);
            else gl::BindBufferRange(GL_SHADER_STORAGE_BUFFER, b.binding, fg_counters_, 0, 2 * sizeof(GLuint));
        }
        for (const ComputeSampler& s : fg_samplers_[pass]) {
            const FgSlot* slotted = slot('S', s.t);
            gl::ActiveTexture(GL_TEXTURE0 + s.unit);
            gl::BindTexture(GL_TEXTURE_2D, slotted ? slotted->tex : fg_dummy_.id());
            gl::BindSampler(s.unit, fg_sampler_[s.linear]);
        }
        for (const ComputeImage& im : fg_images_[pass]) {
            const FgSlot* s = slot('U', im.binding);
            if (!s) {
                LOGR("opengl: FSR 3's frame generation: %s has nothing for the storage image at %u", fsr3::FgPassName(pass), im.binding);
                return false;
            }
            gl::BindImageTexture(im.unit, s->tex, s->level, GL_FALSE, 0, GL_READ_WRITE, s->internal);
        }
        gl::DispatchCompute(std::max(x, 1u), std::max(y, 1u), std::max(z, 1u));
        gl::MemoryBarrier(GL_ALL_BARRIER_BITS);
        return true;
    }
    // the pictures between made (ffxFrameInterpolationPrepare, ffxOpticalflowContextDispatch and
    // ffxFrameInterpolationDispatch, in the order ffxFsr3DispatchFrameGeneration runs them; fsr3_fg.cpp's Run): from the
    // picture before and the one now, both at the picture's size, with this one's depth and motion at the render size.
    // out[k]: the picture k + 1 of count + 1 of the way from the first to the second
    bool FgRun(const Image& previous, const Image& current, const Image& depth, const Image& motion, Image* const* out,
               uint32_t count, const std::array<float, 2>& jitter, const float* depth_to_view, float meters_per_unit,
               float frame_ms, bool reset) {
        const uint32_t rw = fg_size_.rw, rh = fg_size_.rh, dw = fg_size_.dw, dh = fg_size_.dh;
        if (!rw || depth.w != rw || depth.h != rh || current.w != dw || current.h != dh || previous.w != dw ||
            previous.h != dh || count < 1 || count > fsr3::kFgMaxBetween)
            return false;
        for (uint32_t k = 0; k < count; k++)
            if (out[k]->w != dw || out[k]->h != dh) return false;
        reset = reset || fg_dispatches_ == 0;
        fg_dispatches_++;
        const GLuint far_depth = 0x3F800000u;  // 1.0f's bits: the depth kept as a uint, nearest by atomics

        // constants (ffxFrameInterpolationPrepare's, then Dispatch's)
        fsr3::FiConstants& fi = fg_fi_;
        fi.render_size[0] = int32_t(rw);
        fi.render_size[1] = int32_t(rh);
        fi.jitter[0] = jitter[0];
        fi.jitter[1] = jitter[1];
        fi.motion_vector_scale[0] = 1.0f;  // the motion is in UV units, as the upscaler's (and Vulkan's: its size over the size)
        fi.motion_vector_scale[1] = 1.0f;
        fi.display_size[0] = int32_t(dw);
        fi.display_size[1] = int32_t(dh);
        fi.display_size_rcp[0] = 1.0f / float(dw);
        fi.display_size_rcp[1] = 1.0f / float(dh);
        fi.upscaler_target_size[0] = int32_t(dw);
        fi.upscaler_target_size[1] = int32_t(dh);
        fi.mode = 0;
        fi.reset = reset ? 1 : 0;
        fi.delta_time = frame_ms;
        fi.hud_less_attached_factor = 0;
        fi.optical_flow_scale[0] = 1.0f / float(dw);
        fi.optical_flow_scale[1] = 1.0f / float(dh);
        fi.optical_flow_block_size = 8;
        fi.dispatch_flags = 0;
        fi.interpolation_factor = 0.5f;
        fi.camera_near = 0.1f;
        fi.camera_far = 1000.0f;
        fi.interpolation_rect_base[0] = fi.interpolation_rect_base[1] = 0;
        fi.interpolation_rect_size[0] = int32_t(dw);
        fi.interpolation_rect_size[1] = int32_t(dh);
        fi.back_buffer_transfer_function = 0;  // sRGB: SDR
        fi.min_max_luminance[0] = fi.min_max_luminance[1] = 0;
        fi.tan_half_fov = depth_to_view[2];  // the horizontal's: ndc x 1 across the distance
        std::copy_n(depth_to_view, 4, fi.device_to_view_depth);
        fi.device_to_view_depth[1] *= meters_per_unit > 0 ? meters_per_unit : 1.0f;
        fi.distortion_field_size[0] = fi.distortion_field_size[1] = 1;

        // the images every pass of the frame interpolation shares
        FgSlots fi_slots;
        fi_slots["C:FRAMEINTERPOLATION"] = FgStage(&fi, sizeof fi);
        fi_slots["S:INPUT_DEPTH"] = FgOf(depth);
        fi_slots["S:INPUT_MOTION_VECTORS"] = FgOf(motion);
        fi_slots["S:DILATED_DEPTH"] = fi_slots["U:DILATED_DEPTH"] = FgOf(fg_dilated_depth_);
        fi_slots["S:DILATED_MOTION_VECTORS"] = fi_slots["U:DILATED_MOTION_VECTORS"] = FgOf(fg_dilated_motion_);
        fi_slots["S:RECONSTRUCTED_DEPTH_PREVIOUS_FRAME"] = fi_slots["U:RECONSTRUCTED_DEPTH_PREVIOUS_FRAME"] = FgOf(fg_recon_prev_);
        fi_slots["S:RECONSTRUCTED_DEPTH_INTERPOLATED_FRAME"] = fi_slots["U:RECONSTRUCTED_DEPTH_INTERPOLATED_FRAME"] =
            FgOf(fg_recon_interp_);
        fi_slots["S:PREVIOUS_INTERPOLATION_SOURCE"] = FgOf(previous);
        fi_slots["S:CURRENT_INTERPOLATION_SOURCE"] = fi_slots["S:PRESENT_BACKBUFFER"] = FgOf(current);
        fi_slots["S:DISOCCLUSION_MASK"] = fi_slots["U:DISOCCLUSION_MASK"] = FgOf(fg_disocclusion_);
        fi_slots["S:GAME_MOTION_VECTOR_FIELD_X"] = fi_slots["U:GAME_MOTION_VECTOR_FIELD_X"] = FgOf(fg_game_x_);
        fi_slots["S:GAME_MOTION_VECTOR_FIELD_Y"] = fi_slots["U:GAME_MOTION_VECTOR_FIELD_Y"] = FgOf(fg_game_y_);
        fi_slots["S:OPTICAL_FLOW_MOTION_VECTOR_FIELD_X"] = fi_slots["U:OPTICAL_FLOW_MOTION_VECTOR_FIELD_X"] = FgOf(fg_flow_x_);
        fi_slots["S:OPTICAL_FLOW_MOTION_VECTOR_FIELD_Y"] = fi_slots["U:OPTICAL_FLOW_MOTION_VECTOR_FIELD_Y"] = FgOf(fg_flow_y_);
        fi_slots["S:OPTICAL_FLOW"] = FgOf(fg_flow_vector_);
        fi_slots["S:OPTICAL_FLOW_SCENE_CHANGE_DETECTION"] = FgOf(fg_scd_output_);
        fi_slots["S:INPAINTING_PYRAMID"] = FgOf(fg_pyramid_);
        for (uint32_t m = 0; m < fsr3::kPyramidMips; m++)
            fi_slots["U:INPAINTING_PYRAMID_MIPMAP_" + std::to_string(m)] = FgOf(fg_pyramid_, GLint(m));
        FgSlot counters;
        counters.buffer = fg_counters_;
        fi_slots["S:COUNTERS"] = fi_slots["U:COUNTERS"] = counters;

        const uint32_t render_x = (rw + 7) / 8, render_y = (rh + 7) / 8;
        const uint32_t display_x = (dw + 7) / 8, display_y = (dh + 7) / 8;
        const uint32_t flow_x = uint32_t(float(dw) / 8.0f + 7) / 8, flow_y = uint32_t(float(dh) / 8.0f + 7) / 8;
        bool ok = true;

        // ffxFrameInterpolationPrepare: the depth and motion dilated, the depth carried to the frame before
        FgClear(fg_recon_prev_, far_depth);
        gl::MemoryBarrier(GL_ALL_BARRIER_BITS);
        ok = ok && FgDispatch(fsr3::kFgReconstructAndDilate, fi_slots, render_x, render_y);

        // ffxOpticalflowContextDispatch over the current picture
        fg_of_.back_buffer_transfer_function = 0;
        fg_of_.min_max_luminance[0] = fg_of_.min_max_luminance[1] = 0;
        fg_of_.frame_index = reset ? 0 : fg_of_.frame_index + 1;
        if (reset) {
            for (FsrImage* im : {&fg_scd_temp_, &fg_scd_output_, &fg_scd_histogram_, &fg_scd_previous_}) FgClear(*im);
            for (auto& chain : fg_of_input_)
                for (FsrImage& t : chain) FgClear(t);
            gl::MemoryBarrier(GL_ALL_BARRIER_BITS);
        }
        const bool odd_frame = fg_frame_index_ & 1;
        auto& input_a = fg_of_input_[odd_frame ? 1 : 0];  // OPTICAL_FLOW_INPUT_1 or _2 and their levels
        auto& input_b = fg_of_input_[odd_frame ? 0 : 1];
        const FgSpd luma_spd = FgSpdOf(dw, dh, 4);
        fsr3::OfSpdConstants of_spd{};
        of_spd.num_work_groups = luma_spd.groups;
        of_spd.mips = luma_spd.mips;
        of_spd.num_work_group_optical_flow_input_pyramid = luma_spd.groups;
        FgSlots of_slots;
        of_slots["C:SPD"] = FgStage(&of_spd, sizeof of_spd);
        of_slots["S:INPUT_COLOR"] = FgOf(current);
        of_slots["U:OPTICAL_FLOW_SCD_HISTOGRAM"] = FgOf(fg_scd_histogram_);
        of_slots["U:OPTICAL_FLOW_SCD_PREVIOUS_HISTOGRAM"] = FgOf(fg_scd_previous_);
        of_slots["U:OPTICAL_FLOW_SCD_TEMP"] = FgOf(fg_scd_temp_);
        of_slots["U:OPTICAL_FLOW_SCD_OUTPUT"] = FgOf(fg_scd_output_);
        {
            fsr3::OfConstants c = fg_of_;
            c.pyramid_level = 0;
            c.pyramid_level_count = 0;
            of_slots["C:COMMON"] = FgStage(&c, sizeof c);
        }
        of_slots["U:OPTICAL_FLOW_INPUT"] = of_slots["S:OPTICAL_FLOW_INPUT"] = FgOf(input_a[0]);
        for (uint32_t l = 1; l < fsr3::kOfLevels; l++)
            of_slots["U:OPTICAL_FLOW_INPUT_LEVEL_" + std::to_string(l)] = FgOf(input_a[l]);
        of_slots["S:OPTICAL_FLOW_PREVIOUS_INPUT"] = FgOf(input_b[0]);
        {  // OF PrepareLuma, over two pixels a thread in 16x16 groups
            const uint32_t x = (((dw + 1) / 2) + 15) / 16, y = (((dh + 1) / 2) + 15) / 16;
            ok = ok && FgDispatch(fsr3::kFgOfPrepareLuma, of_slots, x, y);
        }
        ok = ok && FgDispatch(fsr3::kFgOfLumaPyramid, of_slots, luma_spd.groups_x, luma_spd.groups_y);
        {  // the scene change detection: a histogram of the luma, then how far it is from the one before
            const uint32_t strata_w = (dw / 4) / fsr3::kHistogramsPerDim;
            ok = ok && FgDispatch(fsr3::kFgOfScdHistogram, of_slots, (strata_w + 31) / 32, 16,
                                  fsr3::kHistogramsPerDim * fsr3::kHistogramsPerDim);
            ok = ok && FgDispatch(fsr3::kFgOfScdDivergence, of_slots, fsr3::kHistogramsPerDim * fsr3::kHistogramsPerDim,
                                  fsr3::kHistogramShifts);
        }
        {  // the search from the coarsest level down
            std::array<std::pair<uint32_t, uint32_t>, fsr3::kOfLevels> sizes;
            sizes[0] = {(dw + 7) / 8, (dh + 7) / 8};
            for (uint32_t l = 1; l < fsr3::kOfLevels; l++)
                sizes[l] = {(sizes[l - 1].first + 1) / 2, (sizes[l - 1].second + 1) / 2};
            for (int level = int(fsr3::kOfLevels) - 1; level >= 0; level--) {
                const bool odd_level = level & 1;
                auto& flow_a = fg_of_flow_[(odd_frame != odd_level) ? 1 : 0];  // OPTICAL_FLOW_2 or _1 and their levels
                auto& flow_b = fg_of_flow_[(odd_frame != odd_level) ? 0 : 1];
                fsr3::OfConstants c = fg_of_;
                c.pyramid_level = uint32_t(level);
                c.pyramid_level_count = fsr3::kOfLevels;
                FgSlots level_slots = of_slots;
                level_slots["C:COMMON"] = FgStage(&c, sizeof c);
                level_slots["S:OPTICAL_FLOW_INPUT"] = FgOf(input_a[level]);
                level_slots["S:OPTICAL_FLOW_PREVIOUS_INPUT"] = FgOf(input_b[level]);
                level_slots["U:OPTICAL_FLOW"] = FgOf(flow_a[level]);
                level_slots["S:OPTICAL_FLOW_PREVIOUS"] = FgOf(flow_b[level]);
                {  // the search
                    const uint32_t lw = std::max(dw >> level, 1u), lh = std::max(dh >> level, 1u);
                    const uint32_t x = (((lw + 3) / 4) * 16 + 63) / 64, y = (lh + 15) / 16;
                    ok = ok && FgDispatch(fsr3::kFgOfCompute, level_slots, x, y);
                }
                {  // the filter: its result at the last level the one the interpolation reads
                    level_slots["S:OPTICAL_FLOW_PREVIOUS"] = FgOf(flow_a[level]);
                    level_slots["U:OPTICAL_FLOW"] = level == 0 ? FgOf(fg_flow_vector_) : FgOf(flow_b[level]);
                    ok = ok && FgDispatch(fsr3::kFgOfFilter, level_slots, (sizes[level].first + 15) / 16,
                                          (sizes[level].second + 3) / 4);
                }
                if (level > 0) {  // scaled up into the next level
                    level_slots["S:OPTICAL_FLOW"] = FgOf(flow_b[level]);
                    level_slots["U:OPTICAL_FLOW_NEXT_LEVEL"] = FgOf(flow_b[level - 1]);
                    ok = ok && FgDispatch(fsr3::kFgOfScale, level_slots, (sizes[level - 1].first + 3) / 4,
                                          (sizes[level - 1].second + 3) / 4);
                }
            }
        }
        fg_frame_index_ = (fg_frame_index_ + 1) % 16;

        // ffxFrameInterpolationDispatch, once for each picture between: the same two pictures, their flow and the
        // dilated depth and motion, the interpolation at k/(count+1) of the way from the previous to the current. A
        // pyramid is two dispatches here (fsr3_fg_passes.h): the levels 0 to 5 of every group, then the one group that
        // goes on to the levels above
        auto pyramid = [&](const FgSlots& base, uint32_t w, uint32_t h, int lower, int upper) {
            const FgSpd spd = FgSpdOf(w, h);
            fsr3::PyramidConstants pc{};
            pc.num_work_groups = spd.groups;
            FgSlots slots = base;
            pc.mips = std::min(spd.mips, 6u);
            slots["C:INPAINTING_PYRAMID"] = FgStage(&pc, sizeof pc);
            bool made = FgDispatch(lower, slots, spd.groups_x, spd.groups_y);
            if (made && spd.mips > 6) {
                pc.mips = spd.mips;
                slots["C:INPAINTING_PYRAMID"] = FgStage(&pc, sizeof pc);
                made = FgDispatch(upper, slots, 1, 1);
            }
            return made;
        };
        for (uint32_t k = 0; k < count; k++) {
            fi.interpolation_factor = float(k + 1) / float(count + 1);
            fi.dispatch_flags = k ? 0x80000000u : 0;
            FgSlots pic_slots = fi_slots;
            pic_slots["C:FRAMEINTERPOLATION"] = FgStage(&fi, sizeof fi);
            pic_slots["S:OUTPUT"] = pic_slots["U:OUTPUT"] = FgOf(*out[k]);
            if (!reset) {
                FgClear(fg_recon_interp_, far_depth);
                gl::MemoryBarrier(GL_ALL_BARRIER_BITS);
            }
            ok = ok && FgDispatch(fsr3::kFgSetup, pic_slots, render_x, render_y);
            if (!reset) {
                ok = ok && FgDispatch(fsr3::kFgReconstructPreviousDepth, pic_slots, render_x, render_y);
                ok = ok && FgDispatch(fsr3::kFgGameMotionVectorField, pic_slots, render_x, render_y);
                ok = ok && pyramid(pic_slots, rw, rh, fsr3::kFgGameVectorFieldPyramid, fsr3::kFgGamePyramidUpper);
                ok = ok && FgDispatch(fsr3::kFgOpticalFlowVectorField, pic_slots, flow_x, flow_y);
                ok = ok && FgDispatch(fsr3::kFgDisocclusionMask, pic_slots, render_x, render_y);
            }
            ok = ok && FgDispatch(fsr3::kFgInterpolate, pic_slots, display_x, display_y);
            ok = ok && pyramid(pic_slots, dw, dh, fsr3::kFgInpaintingPyramid, fsr3::kFgInpaintingPyramidUpper);
            ok = ok && FgDispatch(fsr3::kFgInpainting, pic_slots, display_x, display_y);
        }
        gl::UseProgram(0);  // the draws' program pipeline is the one in use again
        Invalidate();       // the units, images and buffers the passes bound are the draws' to set again
        return ok;
    }
    // ffxSpdSetup over a rectangle from 0,0: the groups across and down, their count and the mips
    struct FgSpd {
        uint32_t groups_x, groups_y, groups, mips;
    };
    static FgSpd FgSpdOf(uint32_t w, uint32_t h, int mips = -1) {
        FgSpd s;
        s.groups_x = (w - 1) / 64 + 1;
        s.groups_y = (h - 1) / 64 + 1;
        s.groups = s.groups_x * s.groups_y;
        s.mips = mips >= 0 ? uint32_t(mips) : uint32_t(std::min(std::floor(std::log2(float(std::max(w, h)))), 12.0f));
        return s;
    }

#ifndef XBE_FG_WITHOUT_FRAMES  // (tools/test/opengl-fsr3-fg-test.cpp runs the passes without the renderer's frames)
    // the end of a picture's 3D and its effects (PostDone, after the upscaler): its depth and motion kept for the
    // pictures between, as ResolveMotion left them
    void FgNote(Image& target) {
        fg_noted_ = false;
        if (!fg_want_ || !inputs_.valid || !vel_resolved_ || target.depth || target.data != vel_target_ || !inputs_.depth ||
            !inputs_.motion || !inputs_.motion->tex || inputs_.motion->w != inputs_.depth->w || inputs_.motion->h != inputs_.depth->h)
            return;
        // (the 3D's depth as it stands now, kept as the HUD drawn again keeps it)
        if (!HudDepthKept(fg_depth_, *inputs_.depth, inputs_.depth->w, inputs_.depth->h)) return;
        fg_in_ = inputs_;
        fg_in_.depth = &fg_depth_;
        fg_target_ = target.data;
        fg_noted_ = true;
        // the 3D alone, as the picture will be (the upscaler's output, else the target): the pictures are made from it
        // and the HUD drawn over them, so the HUD is never in the motion the generator follows
        // (the HUD drawn again is the render thread's, handed over at Present: asked of it there, not here)
        // XBE_FG_APART=0: the whole pictures, as before (HUD and all)
        static const bool apart_off = [] {
            const char* e = diag::Env("XBE_FG_APART");
            return e && *e == '0';
        }();
        if (HudWanted() && !apart_off) {
            const Image& source = fsr_composed_ ? fsr_out_ : target;
            fg_base_ok_ = source.tex && ScratchColor(fg_3d_, source.w, source.h);
            if (fg_base_ok_) {
                CopyPicture(source, fg_3d_);
                fg_3d_.fur_frame = source.fur_frame;
                // (an upscaled picture's HUD was kept by the upscaler; else it is kept for the pictures made alone)
                if (!fsr_composed_) HudKeep(target, target.w, target.h);
            }
        }
    }
    // PostEffects::TrackPost: the draw is a screen overlay that samples the frame's grab (the vignette): 2D, it ends the 3D
    // for the pictures frame generation makes, instead of staying in what it moves
    bool FgScreen2D() const { return fg_want_ && interp::g_run_tag.screen_2d; }
    // Compose, for a picture the upscaler didn't make: the HUD's draws kept for the pictures made from the 3D alone
    void FgComposeHud() {
        if (!fg_noted_ || !fg_base_ok_ || !hud_pending_) return;
        const uint32_t total = std::exchange(hud_total_set_, false) ? hud_total_ : serial_;
        if (hud_unsafe_ || hud_from_ == ~0u || hud_from_ >= total) return;
        HudSlot& hs = hud_slot_[vel_slot_ % 4];
        hs.pending = false;  // (the picture itself is whole already: nothing for HudPass)
        hs.from = hud_from_;
        hs.total = total;
        hs.frame = hud_frame_;
        hs.depth_key = hud_depth_key_;
        fg_hud_keep_ = true;
        fg_hud_slot_ = vel_slot_ % 4;
    }
    // the picture made from the 3D alone given the frame's HUD: drawn again over it at the output's size, else the
    // frame's own 2D laid over it where it differs from the 3D (as the upscaler's Compose)
    bool FgWithHud(Image& made, const Image& cur, const Image& base, Image& destination) {
        // XBE_FG_REPLAY=0: the frame's own HUD laid over (where it differs from the 3D), the HUD not drawn again
        static const bool replay_off = [] {
            const char* e = diag::Env("XBE_FG_REPLAY");
            return e && *e == '0';
        }();
        if (fg_hud_keep_ && hud_draw_ && base.tex && !replay_off) {
            HudSlot& hs = hud_slot_[fg_hud_slot_];
            if (HudReplay(hs, 0, made, base) && ScratchColor(destination, cur.w, cur.h)) {
                CopyPicture(fsr_hud_, destination);
                return true;
            }
        }
        HudTrace("frame generation: HUD laid over (kept %d, draw callback %d)", int(fg_hud_keep_), int(hud_draw_ != nullptr));
        if (!ScratchColor(destination, cur.w, cur.h)) return false;
        const float px[4] = {};
        return FullScreenPass(kUpscaleMixGlsl, "mix", destination, ViewportOf(destination.w, destination.h),
                              {made.view(), cur.view(), base.view()}, px);
    }
    // the picture between this frame's and the last's made, the frame's kept pictures set for the schedule: those
    // made, the frame's own last (Present, after the HUD at the output's size and before the frame is shown)
    void FgFrame(Image* image) {
        const bool noted = std::exchange(fg_noted_, false);
        const bool base_ok = std::exchange(fg_base_ok_, false);
        const bool hud_kept = std::exchange(fg_hud_keep_, false);
        if (!fg_want_ || !image || last_picture_ >= 0 || image->depth || image->samples != 1 || !image->tex) return;
        Image& cur = fsr_final_ready_ ? fsr_final_ : *image;
        if (!cur.tex || cur.depth) return;
        // the pictures this frame shows: the setting's, in step with the refresh with vsync (InStepRate)
        const uint32_t most = std::clamp(app::Get().frame_generation, 2u, 1 + fsr3::kFgMaxBetween);
        uint32_t count = most;
        if (const double r = InStepRate(); r > 0) {
            float times[kMostPictures];
            count = std::min(StepTimes(fg_step_next_, 1.0 / r, most, times), most);
        }
        const uint32_t between = count > 1 ? count - 1 : 0;
        // the 3D alone when it was kept at the picture's size (HUD drawn over what is made), else the whole picture
        // (its HUD ghosts)
        const bool apart = noted && base_ok && fg_3d_.tex && fg_3d_.w == cur.w && fg_3d_.h == cur.h;
        {  // XBE_HUD_NATIVE_TRACE=1: what the picture's HUD got, each time it changes
            static uint32_t last = ~0u;
            const uint32_t key = uint32_t(noted) | uint32_t(base_ok) << 1 | uint32_t(apart) << 2 | uint32_t(hud_kept) << 3 |
                                 uint32_t(hud_draw_ != nullptr) << 4;
            if (key != last) {
                last = key;
                HudTrace("frame generation: noted %d, 3D alone kept %d, used %d (%ux%u, picture %ux%u), HUD kept %d, draw callback %d",
                         int(noted), int(base_ok), int(apart), fg_3d_.w, fg_3d_.h, cur.w, cur.h, int(hud_kept), int(hud_draw_ != nullptr));
            }
        }
        Image& base = apart ? fg_3d_ : cur;
        fg_hud_keep_ = hud_kept;
        const bool had = fg_prev_.tex && fg_prev_.w == cur.w && fg_prev_.h == cur.h;
        bool made = false;
        if (between && had && noted && fg_target_ == image->data && fg_depth_.tex && fg_depth_.w <= cur.w && fg_depth_.h <= cur.h)
            made = FgGenerate(base, between);
        // the frame's picture kept for the next, whether or not this one made a picture
        const bool kept = ScratchColor(fg_prev_, cur.w, cur.h);
        if (kept) CopyPicture(base, fg_prev_);
        fg_reset_ = !made || !kept;
        if (!between) {  // one picture this frame: its own, alone
            fg_hud_keep_ = false;
            return;
        }
        for (uint32_t k = 0; k < between; k++) {
            if (made && apart) {
                if (!FgWithHud(fg_out_[k], cur, base, generated_[k])) return;
            } else if (made) {
                std::swap(generated_[k], fg_out_[k]);
            } else if (ScratchColor(generated_[k], cur.w, cur.h)) {
                CopyPicture(cur, generated_[k]);  // its own again
            } else {
                return;
            }
        }
        if (!ScratchColor(generated_[between], cur.w, cur.h)) return;
        CopyPicture(cur, generated_[between]);
        for (uint32_t k = 0; k < count; k++) generated_[k].fur_frame = image->fur_frame;
        generated_count_ = count;
        taken_ = (1u << count) - 1;
        last_picture_ = int(between);
        fsr_final_ready_ = false;
        fg_hud_keep_ = false;
    }
    bool FgGenerate(Image& cur, uint32_t between) {
        if (!fg_prepared_ && !FgPrepare()) {
            fg_failed_ = true;
            fg_want_ = false;
            g_fsr3_fg_state = 2;
            return false;
        }
        const uint32_t rw = fg_depth_.w, rh = fg_depth_.h;
        if (fg_size_.rw != rw || fg_size_.rh != rh || fg_size_.dw != cur.w || fg_size_.dh != cur.h) {
            if (!FgCreate(rw, rh, cur.w, cur.h)) return false;
            fg_reset_ = true;
        }
        Image* out[fsr3::kFgMaxBetween] = {};
        for (uint32_t k = 0; k < between; k++) {
            if (!ScratchColor(fg_out_[k], cur.w, cur.h)) return false;
            out[k] = &fg_out_[k];
        }
        return FgRun(fg_prev_, cur, fg_depth_, *fg_in_.motion, out, between, fg_in_.jitter, fg_in_.depth_to_view,
                     fg_in_.meters_per_unit, fsr_picture_ms_, fg_reset_);
    }

#endif
    struct FgSizes {
        uint32_t rw = 0, rh = 0, dw = 0, dh = 0;
    } fg_size_;
    static constexpr uint32_t kFgBuffers = 64;
    bool fg_want_ = false;           // FgSettings: asked for, and not failed
    bool fg_prepared_ = false, fg_failed_ = false;
    double fg_step_next_ = 1.0;      // StepTimes' next time
    bool fg_reset_ = true;           // no picture before this one
    bool fg_noted_ = false;          // the picture's depth and motion kept (FgNote)
    bool fg_base_ok_ = false;        // and its 3D alone (fg_3d_)
    bool fg_hud_keep_ = false;       // and the HUD's draws, in hud_slot_[fg_hud_slot_] (FgComposeHud, Compose)
    uint32_t fg_hud_slot_ = 0;
    uint32_t fg_target_ = 0, fg_frame_index_ = 0;
    uint64_t fg_dispatches_ = 0;
    uint32_t fg_cb_next_ = 0;
    UpscalerInputs fg_in_;
    fsr3::FiConstants fg_fi_{};
    fsr3::OfConstants fg_of_{};
    Image fg_prev_, fg_depth_, fg_3d_;
    Image fg_out_[fsr3::kFgMaxBetween];
    GLuint fg_program_[fsr3::kFgPassCount] = {};
    std::vector<ComputeSampler> fg_samplers_[fsr3::kFgPassCount];
    std::vector<ComputeImage> fg_images_[fsr3::kFgPassCount];
    GLuint fg_sampler_[2] = {}, fg_cb_[kFgBuffers] = {}, fg_counters_ = 0, fg_fbo_ = 0;
    FsrImage fg_recon_prev_, fg_recon_interp_, fg_game_x_, fg_game_y_, fg_flow_x_, fg_flow_y_, fg_pyramid_, fg_disocclusion_,
        fg_dilated_depth_, fg_dilated_motion_, fg_dummy_, fg_scd_histogram_, fg_scd_previous_, fg_scd_temp_, fg_scd_output_,
        fg_flow_vector_;
    std::array<std::array<FsrImage, fsr3::kOfLevels>, 2> fg_of_input_, fg_of_flow_;
