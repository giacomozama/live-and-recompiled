    // ---- FSR 3.1's temporal upscaler (gpu/fsr3_passes.h: AMD's SDK shaders, its dispatch as fsr3.cpp redoes it for
    // Vulkan), run as GL 4.3 compute shaders. Included inside OpenGLBackend (opengl.cpp), in its public part.
    //
    // A picture's 3D is upscaled where it is done and has its effects (PostDone, the end of ApplyPost): its colour
    // copied, its depth, its motion (ResolveMotion), jitter and camera (UpscalerInputs) the inputs. The 2D drawn
    // over it afterwards is at the render size; where it changed the picture (against the copy) the final picture
    // takes it, elsewhere the upscaled 3D (kUpscaleMixGlsl, Compose). Whatever has no 3D is not upscaled
    // (the size it was made at is stretched, as without one).

    // the upscaler as the settings ask for it, on a context that can run it (GL 4.3 or ES 3.1, eight image units)
    bool FsrAsked() const { return fsr_want_; }
    // each picture shown: whether the settings ask for it, and the texture LOD bias the render size takes (a mip level
    // per halving of the pixels and one more for the jitter, as FSR's docs and fsr3.cpp's have it)
    void FsrSettings() {
        const bool want = fsr_gl_ok_ && gl::ViewportIndexedf && !fsr_failed_ && app::Get().upscaler == "fsr3";  // the jitter needs float viewports; frame generation doesn't
        if (want != fsr_want_) fsr_want_ = want;
        const float percent = want ? UpscalePercent() : 0.0f;
        fsr_bias_ = percent > 0 ? -std::log2(std::max(100.0f / percent, 1.0f)) - 1.0f : 0.0f;
    }
    // Targets: the render size as a share of the picture's, its quality setting's (fsr3.cpp's ratios), from the
    // settings alone (so the targets aren't remade by a frame drawn light or a minimised window)
    float UpscalePercent() const {
        if (!FsrAsked()) return 0.0f;
        const app::Settings& set = app::Get();
        if (set.upscaler_quality >= 5) return float(std::clamp<uint32_t>(set.upscaler_percent, 10, 100));
        constexpr float kRatios[] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f};
        return 100.0f / kRatios[set.upscaler_quality];
    }
    // the upscaler anti-aliases the picture itself: no MSAA or SMAA (Targets, PostEffects)
    bool UpscalerOwnsAa() const { return FsrAsked(); }

    static constexpr GLenum kR16Snorm = 0x8F98;  // GL_R16_SNORM: ES headers lack it
    // one of the upscaler's images
    struct FsrImage {
        Tex tex;
        GLenum internal = 0;
        uint32_t w = 0, h = 0, levels = 1;
        GLuint id() const { return tex.get(); }
    };
    static constexpr const char* kUpscaleMixGlsl = R"(#version 450
layout(CBUF(1)) uniform B { vec4 px; };
layout(TEXB(0)) uniform texture2D up;
layout(TEXB(1)) uniform texture2D now;
layout(TEXB(2)) uniform texture2D was;
layout(SMPB(0)) uniform sampler ls;
layout(SMPB(1)) uniform sampler ps;
)" GPU_FS_BEGIN R"(
// the upscaled 3D (up) where the picture (now) is as the 3D left it (was), the picture where 2D was drawn over it
vec4 mixed() {
    vec3 u = SAMPLE_LOD(up, ls, uv, 0.0).rgb;
    vec3 a = SAMPLE_LOD(now, ls, uv, 0.0).rgb;
    vec3 b = SAMPLE_LOD(was, ls, uv, 0.0).rgb;
    // alpha: the fur mark the picture drew (RCAS leaves what it marks soft)
    return vec4(mix(u, a, saturate(length(a - b) * 16.0)), SAMPLE_LOD(now, ls, uv, 0.0).a);
}
// the upscaled 3D alone, the fur mark of the 3D before the 2D in its alpha: what the HUD is drawn again over
vec4 seed() { return vec4(SAMPLE_LOD(up, ls, uv, 0.0).rgb, SAMPLE_LOD(was, ls, uv, 0.0).a); }
#if defined(XBE_ENTRY_mix)
void main() { frag = mixed(); }

#elif defined(XBE_ENTRY_seed)
void main() { frag = seed(); }
#endif
)" GPU_FS_END R"(
)";

    // the passes made: compiled the first time the upscaler is asked for (about a second), false when they can't be
    bool FsrPrepare() {
        if (fsr_prepared_) return true;
        const auto t0 = std::chrono::steady_clock::now();
        for (int p = 0; p < fsr3::kPassCount; p++) {
            std::vector<uint32_t> spv;
            std::string err, source;
            if (!fsr3::CompilePass(p, true, spv, err) ||
                !ComputeToDriverGlsl(spv, kGlEs ? 320 : 430, source, fsr_samplers_[p], fsr_images_[p], err, kGlEs)) {
                LOGE("opengl: FSR 3.1's %s: %s", fsr3::Desc(p).name, err.c_str());
                return false;
            }
            {
                GLint units = 8, used = 0;
                gl::GetIntegerv(GL_MAX_IMAGE_UNITS, &units);
                for (const ComputeImage& im : fsr_images_[p]) used += im.unit != kImageIsBuffer;
                if (used > units) {
                    LOGR("opengl: FSR 3.1's %s: %d storage images, the context's %d units", fsr3::Desc(p).name, int(used), int(units));
                    return false;
                }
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
                LOGE("opengl: FSR 3.1's %s doesn't compile: %s", fsr3::Desc(p).name, log);
                gl::DeleteShader(shader);
                return false;
            }
            fsr_program_[p] = gl::CreateProgram();
            gl::AttachShader(fsr_program_[p], shader);
            gl::LinkProgram(fsr_program_[p]);
            gl::DeleteShader(shader);
            gl::GetProgramiv(fsr_program_[p], GL_LINK_STATUS, &ok);
            if (!ok) {
                char log[2048] = {};
                gl::GetProgramInfoLog(fsr_program_[p], sizeof(log) - 1, nullptr, log);
                LOGE("opengl: FSR 3.1's %s doesn't link: %s", fsr3::Desc(p).name, log);
                return false;
            }
        }
        gl::GenSamplers(2, fsr_sampler_);
        for (int i = 0; i < 2; i++) {
            const GLenum filter = i ? GL_LINEAR : GL_NEAREST;
            gl::SamplerParameteri(fsr_sampler_[i], GL_TEXTURE_MIN_FILTER, i ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
            gl::SamplerParameteri(fsr_sampler_[i], GL_TEXTURE_MAG_FILTER, filter);
            for (GLenum axis : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R})
                gl::SamplerParameteri(fsr_sampler_[i], axis, GL_CLAMP_TO_EDGE);
        }
        gl::GenBuffers(3, fsr_buffer_);
        gl::GenBuffers(1, &fsr_frame_buffer_);
        gl::GenFramebuffers(1, &fsr_fbo_);
        fsr_prepared_ = true;
        LOGI("opengl: FSR 3.1's shaders compiled in %.0f ms",
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        return true;
    }
    bool FsrMake(FsrImage& im, GLenum internal, GLenum format, GLenum type, uint32_t w, uint32_t h, uint32_t levels = 1,
                 const void* pixels = nullptr) {
        std::vector<float> floats;
        std::vector<uint8_t> bytes;
        if (kGlEs) {  // the formats ES can store to (EsStorageFormat), and no 16-bit normalised one
            if (internal == kR16Snorm) {
                if (pixels) {
                    const int16_t* s = static_cast<const int16_t*>(pixels);
                    for (uint32_t i = 0; i < w * h; i++) floats.push_back(std::max(float(s[i]) / 32767.0f, -1.0f));
                    pixels = floats.data();
                }
                internal = GL_R16F, type = GL_FLOAT;
            } else if (const GLenum mapped = EsStorageFormat(internal); mapped != internal) {
                const uint32_t channels = internal == GL_RG8 || internal == GL_RG16F ? 2 : 1;
                if (pixels && type == GL_UNSIGNED_BYTE && mapped == GL_RGBA8) {  // a texel's channels, then zeros
                    const uint8_t* s = static_cast<const uint8_t*>(pixels);
                    for (uint32_t i = 0; i < w * h; i++)
                        for (uint32_t c = 0; c < 4; c++) bytes.push_back(c < channels ? s[i * channels + c] : 0);
                    pixels = bytes.data();
                }
                if (mapped == GL_R32UI) format = GL_RED_INTEGER, type = GL_UNSIGNED_INT;
                else format = format == GL_RG_INTEGER ? GL_RGBA_INTEGER : GL_RGBA;
                internal = mapped;
            }
        }
        im.internal = internal;
        im.w = std::max(w, 1u);
        im.h = std::max(h, 1u);
        im.levels = levels;
        im.tex = Tex(NewTexture(GL_TEXTURE_2D));
        gl::PixelStorei(GL_UNPACK_ALIGNMENT, 1);
        if (kGlEs && gl::TexStorage2D) {  // a storage image must be immutable on ES
            gl::TexStorage2D(GL_TEXTURE_2D, GLsizei(levels), internal, GLsizei(im.w), GLsizei(im.h));
            if (pixels) gl::TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GLsizei(im.w), GLsizei(im.h), format, type, pixels);
        } else {
            for (uint32_t l = 0; l < levels; l++)
                gl::TexImage2D(GL_TEXTURE_2D, GLint(l), GLint(internal), GLsizei(std::max(im.w >> l, 1u)),
                               GLsizei(std::max(im.h >> l, 1u)), 0, format, type, l ? nullptr : pixels);
        }
        Complete(GL_TEXTURE_2D, levels);
        return true;
    }
    // the frame info as the luma pyramid keeps it on ES, in a buffer (opengl_glsl.h's kImageIsBuffer): set with its image's
    // value, and copied into the image after the pass that wrote it, for the passes that read it as a texture
    void FsrSetFrameInfo(const float (&v)[4]) {
        if (!kGlEs) return;
        gl::BindBuffer(GL_SHADER_STORAGE_BUFFER, fsr_frame_buffer_);
        gl::BufferData(GL_SHADER_STORAGE_BUFFER, sizeof v, v, GL_DYNAMIC_COPY);
    }
    void FsrFrameInfoToImage() {
        gl::BindBuffer(GL_PIXEL_UNPACK_BUFFER, fsr_frame_buffer_);
        gl::BindTexture(GL_TEXTURE_2D, fsr_frame_info_.id());
        gl::TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, nullptr);
        gl::BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    // every level of an image set to a value (integer: the first word of u)
    void FsrClear(FsrImage& im, const float (&v)[4], bool integer = false, uint32_t u = 0) {
        if (&im == &fsr_frame_info_) FsrSetFrameInfo(v);
        SetDrawFbo(fsr_fbo_);
        Neutral();
        for (uint32_t l = 0; l < im.levels; l++) {
            gl::FramebufferTexture(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, im.id(), GLint(l));
            if (integer) {
                const GLuint value[4] = {u, 0, 0, 0};
                gl::ClearBufferuiv(GL_COLOR, 0, value);
            } else {
                gl::ClearBufferfv(GL_COLOR, 0, v);
            }
        }
    }
    // the images for these sizes (any made before released), cleared as AMD's create does
    bool FsrCreate(uint32_t w, uint32_t h, uint32_t out_w, uint32_t out_h) {
        FsrRelease();
        const uint32_t w2 = std::max(w / 2, 1u), h2 = std::max(h / 2, 1u);
        const uint32_t spd_levels = uint32_t(std::floor(std::log2(float(std::max(w2, h2))))) + 1;
        bool ok = true;
        for (int i = 0; i < 2; i++) {
            ok = ok && FsrMake(fsr_accum_[i], GL_R8, GL_RED, GL_UNSIGNED_BYTE, w, h) &&
                 FsrMake(fsr_luma_[i], GL_R16F, GL_RED, GL_HALF_FLOAT, w, h) &&
                 FsrMake(fsr_upscaled_[i], GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, out_w, out_h) &&
                 FsrMake(fsr_history_[i], GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, w, h);
        }
        std::array<int16_t, 128> lut{};
        for (uint32_t i = 0; i < 128; i++)
            lut[i] = int16_t(std::lround(fsr3::Lanczos2(2.0f * float(i) / 127.0f) * 32767.0f));
        const uint8_t one = 0;
        ok = ok && FsrMake(fsr_intermediate_, GL_R16F, GL_RED, GL_HALF_FLOAT, w, h) &&
             FsrMake(fsr_shading_change_, GL_R8, GL_RED, GL_UNSIGNED_BYTE, w2, h2) &&
             FsrMake(fsr_new_locks_, GL_R8, GL_RED, GL_UNSIGNED_BYTE, out_w, out_h) &&
             FsrMake(fsr_spd_mips_, GL_RG16F, GL_RG, GL_HALF_FLOAT, w2, h2, spd_levels) &&
             FsrMake(fsr_farthest_mip1_, GL_R16F, GL_RED, GL_HALF_FLOAT, w2, h2) &&
             FsrMake(fsr_dilated_reactive_, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, w, h) &&
             FsrMake(fsr_lanczos_, kR16Snorm, GL_RED, GL_SHORT, 128, 1, 1, lut.data()) &&
             FsrMake(fsr_default_reactive_, GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1, 1, 1, &one) &&
             FsrMake(fsr_exposure_, GL_RG32F, GL_RG, GL_FLOAT, 1, 1) &&
             FsrMake(fsr_frame_info_, GL_RGBA32F, GL_RGBA, GL_FLOAT, 1, 1) &&
             FsrMake(fsr_dilated_depth_, GL_R32F, GL_RED, GL_FLOAT, w, h) &&
             FsrMake(fsr_dilated_motion_, GL_RG16F, GL_RG, GL_HALF_FLOAT, w, h) &&
             FsrMake(fsr_recon_depth_, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, w, h);
        if (!ok) {
            LOGE("opengl: FSR 3.1's images couldn't be made for %ux%u to %ux%u", w, h, out_w, out_h);
            FsrRelease();
            return false;
        }
        const float zero[4] = {};
        for (FsrImage* im : {&fsr_accum_[0], &fsr_accum_[1], &fsr_luma_[0], &fsr_luma_[1], &fsr_upscaled_[0],
                             &fsr_upscaled_[1], &fsr_history_[0], &fsr_history_[1], &fsr_intermediate_,
                             &fsr_shading_change_, &fsr_new_locks_, &fsr_spd_mips_, &fsr_farthest_mip1_,
                             &fsr_dilated_reactive_, &fsr_frame_info_, &fsr_dilated_depth_, &fsr_dilated_motion_})
            FsrClear(*im, zero);
        FsrClear(fsr_exposure_, zero);
        fsr_c_ = {};
        fsr_c_.max_upscale_size[0] = int32_t(out_w);
        fsr_c_.max_upscale_size[1] = int32_t(out_h);
        fsr_c_.velocity_factor = 1.0f;
        fsr_c_.reactiveness_scale = 1.0f;
        fsr_c_.shading_change_scale = 1.0f;
        fsr_c_.accumulation_added_per_frame = 1.0f / 3.0f;
        fsr_c_.min_disocclusion_accumulation = -1.0f / 3.0f;
        fsr_first_ = true;
        fsr_frame_index_ = 0;
        fsr_size_ = {w, h, out_w, out_h};
        LOGI("opengl: FSR 3.1 upscaling %ux%u to %ux%u", w, h, out_w, out_h);
        return true;
    }
    void FsrRelease() {
        for (FsrImage* im : {&fsr_accum_[0], &fsr_accum_[1], &fsr_luma_[0], &fsr_luma_[1], &fsr_upscaled_[0],
                             &fsr_upscaled_[1], &fsr_history_[0], &fsr_history_[1], &fsr_intermediate_,
                             &fsr_shading_change_, &fsr_new_locks_, &fsr_spd_mips_, &fsr_farthest_mip1_,
                             &fsr_dilated_reactive_, &fsr_lanczos_, &fsr_default_reactive_, &fsr_exposure_,
                             &fsr_frame_info_, &fsr_dilated_depth_, &fsr_dilated_motion_, &fsr_recon_depth_})
            *im = FsrImage{};
        fsr_size_ = {};
    }
    // everything the upscaler made, with the context still there
    void FsrDestroy() {
        FsrRelease();
        for (GLuint& p : fsr_program_)
            if (p) gl::DeleteProgram(p), p = 0;
        if (fsr_sampler_[0]) gl::DeleteSamplers(2, fsr_sampler_), fsr_sampler_[0] = fsr_sampler_[1] = 0;
        if (fsr_buffer_[0]) gl::DeleteBuffers(3, fsr_buffer_), fsr_buffer_[0] = 0;
        if (fsr_frame_buffer_) gl::DeleteBuffers(1, &fsr_frame_buffer_), fsr_frame_buffer_ = 0;
        if (fsr_fbo_) {
            gl::DeleteFramebuffers(1, &fsr_fbo_);
            bound_.valid = false;
            fsr_fbo_ = 0;
        }
        fsr_prepared_ = false;
    }
    // fsr3upscalerDispatch: a picture upscaled (fsr3.cpp's Run, with its comments there). color is the 3D's picture
    // at the render size, out RGBA8 at the output's
    bool FsrRun(const Image& color, const Image& depth, const UpscalerInputs& in, Image& out, bool reset, float frame_ms) {
        if (!fsr_size_.w || color.w != fsr_size_.w || color.h != fsr_size_.h || out.w != fsr_size_.out_w ||
            out.h != fsr_size_.out_h)
            return false;
        const bool odd = fsr_frame_index_ & 1;
        FsrImage& accum_read = fsr_accum_[odd ? 1 : 0];
        FsrImage& accum_write = fsr_accum_[odd ? 0 : 1];
        FsrImage& upscaled_read = fsr_upscaled_[odd ? 1 : 0];
        FsrImage& upscaled_write = fsr_upscaled_[odd ? 0 : 1];
        FsrImage& history_read = fsr_history_[odd ? 1 : 0];
        FsrImage& history_write = fsr_history_[odd ? 0 : 1];
        FsrImage& luma_current = fsr_luma_[odd ? 1 : 0];
        FsrImage& luma_previous = fsr_luma_[odd ? 0 : 1];
        reset = reset || fsr_first_;
        const float zero[4] = {};
        if (fsr_first_) {
            for (FsrImage* im : {&fsr_accum_[0], &fsr_accum_[1], &fsr_luma_[0], &fsr_luma_[1]}) FsrClear(*im, zero);
        }
        fsr_first_ = false;

        fsr3::Constants& c = fsr_c_;
        const float rw = float(color.w), rh = float(color.h);
        c.previous_jitter[0] = c.jitter[0];
        c.previous_jitter[1] = c.jitter[1];
        c.jitter[0] = in.jitter[0];
        c.jitter[1] = in.jitter[1];
        c.previous_render_size[0] = c.render_size[0];
        c.previous_render_size[1] = c.render_size[1];
        c.render_size[0] = int32_t(color.w);
        c.render_size[1] = int32_t(color.h);
        c.max_render_size[0] = int32_t(fsr_size_.w);
        c.max_render_size[1] = int32_t(fsr_size_.h);
        std::copy_n(in.depth_to_view, 4, c.device_to_view_depth);
        c.tan_half_fov = in.depth_to_view[2];
        c.view_space_to_meters = in.meters_per_unit > 0 ? in.meters_per_unit : 1.0f;
        c.previous_upscale_size[0] = c.upscale_size[0];
        c.previous_upscale_size[1] = c.upscale_size[1];
        c.upscale_size[0] = int32_t(out.w);
        c.upscale_size[1] = int32_t(out.h);
        c.downscale_factor[0] = rw / float(out.w);
        c.downscale_factor[1] = rh / float(out.h);
        c.delta_pre_exposure = 1.0f;
        c.motion_vector_scale[0] = 1.0f;  // the motion is in UV units, as the Vulkan renderer's (motion_scale = the size)
        c.motion_vector_scale[1] = 1.0f;
        c.motion_vector_jitter_cancellation[0] = c.motion_vector_jitter_cancellation[1] = 0;
        const float ratio = float(out.w) / rw;
        const int32_t phases = int32_t(8.0f * ratio * ratio);
        if (reset || c.jitter_phase_count == 0) c.jitter_phase_count = float(phases);
        else if (phases > int32_t(c.jitter_phase_count)) c.jitter_phase_count += 1;
        else if (phases < int32_t(c.jitter_phase_count)) c.jitter_phase_count -= 1;
        c.delta_time = std::clamp(frame_ms / 1000.0f, 0.0f, 1.0f);
        c.frame_index = reset ? 0.0f : c.frame_index + 1.0f;

        const uint32_t spd_x = (color.w - 1) / 64 + 1, spd_y = (color.h - 1) / 64 + 1;
        fsr3::SpdConstants spd{};
        spd.num_work_groups = spd_x * spd_y;
        spd.mips = uint32_t(std::min(std::floor(std::log2(float(std::max(color.w, color.h)))), 12.0f));
        spd.render_size[0] = color.w;
        spd.render_size[1] = color.h;

        if (reset) {
            FsrClear(accum_read, zero);
            FsrClear(fsr_spd_mips_, zero);
            const float info[4] = {-1.0f, 1.0f, 0.0f, 0.0f};
            FsrClear(fsr_frame_info_, info);
        }
        FsrClear(fsr_recon_depth_, zero, true, 0x3F800000u);  // 1.0f's bits: the depth kept as a uint, nearest by atomics
        FsrClear(fsr_spd_mips_, zero);
        // the constants, padded to what a block of them may be
        uint8_t block[2][256] = {};
        std::memcpy(block[0], &c, sizeof c);
        std::memcpy(block[1], &spd, sizeof spd);
        for (int i = 0; i < 2; i++) {
            gl::BindBuffer(GL_UNIFORM_BUFFER, fsr_buffer_[i]);
            gl::BufferData(GL_UNIFORM_BUFFER, sizeof(block[i]), block[i], GL_STREAM_DRAW);
        }
        const GLuint counter_zero = 0;
        gl::BindBuffer(GL_SHADER_STORAGE_BUFFER, fsr_buffer_[2]);
        gl::BufferData(GL_SHADER_STORAGE_BUFFER, sizeof counter_zero, &counter_zero, GL_STREAM_DRAW);
        gl::MemoryBarrier(GL_ALL_BARRIER_BITS);

        // what a binding reads or writes
        using fsr3::Res;
        auto sampled = [&](Res r) -> GLuint {
            switch (r) {
                case Res::kInColor: return color.tex.get();
                case Res::kInDepth: return depth.tex.get();
                case Res::kInMotion: return in.motion->tex.get();
                case Res::kAccumRead: return accum_read.id();
                case Res::kLumaCurrent: return luma_current.id();
                case Res::kLumaPrevious: return luma_previous.id();
                case Res::kUpscaledRead: return upscaled_read.id();
                case Res::kHistoryRead: return history_read.id();
                case Res::kIntermediate: return fsr_intermediate_.id();
                case Res::kShadingChange: return fsr_shading_change_.id();
                case Res::kSpdMips: return fsr_spd_mips_.id();
                case Res::kFarthestMip1: return fsr_farthest_mip1_.id();
                case Res::kDilatedReactive: return fsr_dilated_reactive_.id();
                case Res::kLanczos: return fsr_lanczos_.id();
                case Res::kDefaultReactive: return fsr_default_reactive_.id();
                case Res::kInReactive: return fsr_default_reactive_.id();
                case Res::kExposure: return fsr_exposure_.id();
                case Res::kFrameInfo: return fsr_frame_info_.id();
                case Res::kDilatedDepth: return fsr_dilated_depth_.id();
                case Res::kDilatedMotion: return fsr_dilated_motion_.id();
                case Res::kReconDepth: return fsr_recon_depth_.id();
                case Res::kNewLocks: return fsr_new_locks_.id();
                default: return 0;
            }
        };
        struct Store {
            GLuint tex = 0;
            GLint level = 0;
            GLenum internal = 0;
        };
        auto stored = [&](Res r) -> Store {
            const auto of = [](const FsrImage& im, GLint level = 0) { return Store{im.id(), level, im.internal}; };
            switch (r) {
                case Res::kOutput: return {out.tex.get(), 0, GL_RGBA8};
                case Res::kAccumWrite: return of(accum_write);
                case Res::kLumaCurrent: return of(luma_current);
                case Res::kUpscaledWrite: return of(upscaled_write);
                case Res::kHistoryWrite: return of(history_write);
                case Res::kIntermediate: return of(fsr_intermediate_);
                case Res::kShadingChange: return of(fsr_shading_change_);
                case Res::kNewLocks: return of(fsr_new_locks_);
                case Res::kFarthestMip1: return of(fsr_farthest_mip1_);
                case Res::kDilatedReactive: return of(fsr_dilated_reactive_);
                case Res::kFrameInfo: return of(fsr_frame_info_);
                case Res::kDilatedDepth: return of(fsr_dilated_depth_);
                case Res::kDilatedMotion: return of(fsr_dilated_motion_);
                case Res::kReconDepth: return of(fsr_recon_depth_);
                default:
                    if (r >= Res::kSpdMip0 && r <= Res::kSpdMip5) return of(fsr_spd_mips_, GLint(r) - GLint(Res::kSpdMip0));
                    return {};
            }
        };
        auto dispatch = [&](int pass, uint32_t x, uint32_t y) {
            gl::UseProgram(fsr_program_[pass]);
            for (const fsr3::Bind& b : fsr3::Desc(pass).binds) {
                if (b.kind == fsr3::Kind::kCb) {
                    gl::BindBufferRange(GL_UNIFORM_BUFFER, b.binding, fsr_buffer_[b.res == Res::kCbSpd ? 1 : 0], 0, 256);
                } else if (b.kind == fsr3::Kind::kSrv) {
                    for (const ComputeSampler& s : fsr_samplers_[pass])
                        if (s.t == b.binding) {
                            gl::ActiveTexture(GL_TEXTURE0 + s.unit);
                            gl::BindTexture(GL_TEXTURE_2D, sampled(b.res));
                            gl::BindSampler(s.unit, fsr_sampler_[s.linear]);
                        }
                } else if (b.res == Res::kSpdAtomic) {
                    gl::BindBufferRange(GL_SHADER_STORAGE_BUFFER, b.binding, fsr_buffer_[2], 0, sizeof counter_zero);
                } else {
                    for (const ComputeImage& im : fsr_images_[pass])
                        if (im.binding == b.binding) {
                            if (im.unit == kImageIsBuffer) {
                                gl::BindBufferRange(GL_SHADER_STORAGE_BUFFER, im.binding, fsr_frame_buffer_, 0, 16);
                                continue;
                            }
                            const Store st = stored(b.res);
                            gl::BindImageTexture(im.unit, st.tex, st.level, GL_FALSE, 0, GL_READ_WRITE, st.internal);
                        }
                }
            }
            gl::DispatchCompute(std::max(x, 1u), std::max(y, 1u), 1);
            gl::MemoryBarrier(GL_ALL_BARRIER_BITS);
            if (kGlEs && pass == fsr3::kLumaPyramid) FsrFrameInfoToImage();
        };
        const uint32_t src_x = (color.w + 7) / 8, src_y = (color.h + 7) / 8;
        const uint32_t dst_x = (out.w + 7) / 8, dst_y = (out.h + 7) / 8;
        const uint32_t sc_x = (uint32_t(rw * 0.5f) + 7) / 8, sc_y = (uint32_t(rh * 0.5f) + 7) / 8;
        dispatch(fsr3::kPrepareInputs, src_x, src_y);
        dispatch(fsr3::kLumaPyramid, spd_x, spd_y);
        dispatch(fsr3::kShadingChangePyramid, spd_x, spd_y);
        dispatch(fsr3::kShadingChangePass, sc_x, sc_y);
        dispatch(fsr3::kPrepareReactivity, src_x, src_y);
        dispatch(fsr3::kLumaInstability, src_x, src_y);
        dispatch(fsr3::kAccumulate, dst_x, dst_y);
        gl::UseProgram(0);  // the draws' program pipeline is the one in use again
        Invalidate();       // the units, images and buffers the passes bound are the draws' to set again
        fsr_frame_index_ = (fsr_frame_index_ + 1) % 16;
        return true;
    }

    // the end of a picture's 3D and its effects (PostEffects::ApplyPost): the upscaler runs over it
    void PostDone(Image& target) {
        fsr_composed_ = false;
        UpscalePost(target);
        FgNote(target);  // after the upscaler: the 3D alone as the picture is at, for frame generation
    }
    void UpscalePost(Image& target) {
        if (!FsrAsked() || !inputs_.valid || !vel_resolved_ || target.depth || target.data != vel_target_ || !inputs_.depth) return;
        if (!fsr_prepared_ && !FsrPrepare()) {
            fsr_failed_ = true;
            g_fsr3_state = 2;
            return;
        }
        // the picture's size: the window's picture at the render scale's share (ApplyRenderScale's)
        const uint32_t ow = RenderSize(float(guest_frame_.w) * output_scale_.x);
        const uint32_t oh = RenderSize(float(guest_frame_.h) * output_scale_.y);
        if (ow < 32 || oh < 32 || target.w > ow || target.h > oh) return;
        bool reset = false;
        if (fsr_size_.w != target.w || fsr_size_.h != target.h || fsr_size_.out_w != ow || fsr_size_.out_h != oh) {
            if (!FsrCreate(target.w, target.h, ow, oh)) {
                fsr_failed_ = true;
                g_fsr3_state = 2;
                return;
            }
            reset = true;
        }
        if (!ScratchColor(fsr_color_, target.w, target.h) || !ScratchColor(fsr_out_, ow, oh)) return;
        Blit(target, WholeImage(target), fsr_color_, WholeImage(fsr_color_), GL_COLOR_BUFFER_BIT, GL_NEAREST);
        const float ms = fsr_picture_ms_;
        fsr_composed_ = FsrRun(fsr_color_, *inputs_.depth, inputs_, fsr_out_, reset || fsr_reset_, ms);
        fsr_reset_ = false;
        // the HUD drawn again at the output's size (HudPass, at the frame's Present): the draws from the first one after
        // the 3D, over the upscaled picture, the 3D's depth as it stands now scaled up for them to test against
        hud_pending_ = false;
        if (fsr_composed_) HudKeep(target, ow, oh);
        HudTrace("hud native: picture upscaled, slot %u: %s, from draw %d (%s)", pic_slot_ % 4,
                 hud_pending_ ? "HUD kept" : "no HUD kept (depth or upscale)", in_draw_ ? int(serial_) - 1 : -1,
                 in_draw_ ? "in a draw" : "not in a draw: a copy, clear or present ended the 3D");
    }
    // the HUD's draws from here on kept to be drawn again at w x h over a picture made from the 3D (Compose keeps what
    // is needed of them)
    void HudKeep(const Image& target, uint32_t w, uint32_t h) {
        hud_pending_ = false;
        if (!HudWanted() || !HudDepthKept(hud_slot_[pic_slot_ % 4].depth, *inputs_.depth, w, h)) return;
        hud_pending_ = true;
        hud_unsafe_ = false;
        hud_from_ = in_draw_ ? serial_ - 1 : ~0u;
        hud_frame_ = target.data;
        hud_depth_key_ = post_depth_;
        HudRecordStart();
    }
    // XBE_HUD_NATIVE_TRACE=1: why a picture's HUD was or wasn't drawn again at the output's size (the first lines)
    template <class... A>
    static void HudTrace(const char* fmt, A... a) {
        static const bool on = [] {
            const char* e = diag::Env("XBE_HUD_NATIVE_TRACE");
            return e && *e == '1';
        }();
        static uint32_t told = 0;
        if (on && told++ < 200) LOGR(fmt, a...);
    }
    // PostEffects::TrackPost: a draw of the game's HUD or menus ends the 3D too
    bool HudAtSpan() const { return HudWanted(); }
    // XBE_HUD_NATIVE=0 leaves the HUD to the picture's own size
    static bool HudWanted() {
        static const bool off = [] {
            const char* e = diag::Env("XBE_HUD_NATIVE");
            return e && *e == '0';
        }();
        return !off;
    }
    // the 3D's depth scaled up to the output's size, for the HUD drawn again to test against
    bool HudDepthKept(Image& out, const Image& depth, uint32_t w, uint32_t h) {
        if (!depth.depth || depth.samples != 1 || depth.w == 0) return false;
        if (!out.tex || out.w != w || out.h != h) {
            Image next;
            next.w = w;
            next.h = h;
            next.depth = true;
            if (!CreateTargetImage(next)) return false;
            out = std::move(next);
        }
        Blit(depth, WholeImage(depth), out, WholeImage(out), GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
        return true;
    }
    // The HUD drawn again leaves out the draws into targets other than the frame's (the title's glow passes after the
    // vignette) and the draws it keeps read those targets as the picture's own draw read them: the glow reuses its
    // targets, so at the frame's Present they hold the last pass's, not what an earlier draw read. A draw of the HUD's
    // that writes the frame or a depth, from the first on, takes a copy of each other target it reads, once for each
    // time the target was written (as Vulkan's HudRecordDraw); the picture's copies go to its slot (HudKeepSnaps) and
    // the draws drawn again read them (HudReads). XBE_HUD_REUSE=0: they read the targets as they stand
    struct HudSnap {
        uint32_t key = 0, idx = 0, ver = 0;  // the target's data, the first draw that read it so, its last write then
        Image image;
    };
    struct HudKeepSet {
        std::vector<HudSnap> snaps;
        bool ok = false;
    };
    HudKeepSet hud_keep_[4];
    const HudKeepSet* hud_keep_cur_ = nullptr;  // the slot HudReplay draws
    std::vector<HudSnap> hud_snaps_;            // the picture's, so far
    std::vector<Image> hud_pool_;               // copies free for the next pictures
    std::unordered_map<uint32_t, uint32_t> hud_writes_;  // each other target's last write (a count), since the HUD began
    uint32_t hud_wseq_ = 0, hud_draw_at_ = 0;
    bool hud_recording_ = false, hud_snap_failed_ = false;
    void HudDrawAt(uint32_t draw) override { hud_draw_at_ = draw; }
    static bool HudReuseWanted() {
        static const bool on = [] {
            const char* e = diag::Env("XBE_HUD_REUSE");
            return !(e && *e == '0');
        }();
        return on;
    }
    void HudPoolPut(std::vector<HudSnap>& from) {
        for (HudSnap& sn : from) hud_pool_.push_back(std::move(sn.image));
        from.clear();
        while (hud_pool_.size() > 32) hud_pool_.erase(hud_pool_.begin());
    }
    // the picture's HUD starts (HudKeep): its copies start over
    void HudRecordStart() {
        HudPoolPut(hud_snaps_);
        hud_writes_.clear();
        hud_snap_failed_ = false;
        hud_recording_ = HudReuseWanted();
    }
    // the picture done: its copies to its slot, the slot's last ones free again
    void HudKeepSnaps(size_t slot) {
        HudKeepSet& keep = hud_keep_[slot % 4];
        HudPoolPut(keep.snaps);
        keep.snaps = std::move(hud_snaps_);
        hud_snaps_.clear();
        keep.ok = hud_recording_ && !hud_snap_failed_;
        if (!keep.ok) HudPoolPut(keep.snaps);
        hud_recording_ = false;
    }
    // a draw of the picture from the HUD's first on, before it is made: the other targets it reads copied
    // (kept: the draws drawn again make it, as they write the frame or a depth or nothing)
    void HudReads(const State& s, Image* rt, Image* ds, StageTextures& t, View* views) {
        if (hud_replay_) {
            if (!hud_keep_cur_ || !hud_keep_cur_->ok) return;
            for (int i = 0; i < 4; i++) {
                Image* tx = t.images[i];
                if (!tx || !t.is_rt[i] || tx->depth || tx->data == hud_rt_ || tx->data == hud_frame_) continue;
                const HudSnap* best = nullptr;
                for (const HudSnap& sn : hud_keep_cur_->snaps)
                    if (sn.key == tx->data && sn.idx <= hud_draw_at_ && (!best || sn.idx > best->idx)) best = &sn;
                if (!best) continue;
                t.images[i] = const_cast<Image*>(&best->image);
                views[i] = In(best->image);
            }
            return;
        }
        if (!hud_recording_ || !hud_pending_ || hud_from_ == ~0u || serial_ == 0 || serial_ - 1 < hud_from_) return;
        const uint32_t idx = serial_ - 1;
        const bool kept = rt ? rt->data == hud_frame_ : true;
        if (kept && !hud_snap_failed_) {
            const uint32_t sampled = SampledStages(s);
            for (int i = 0; i < 4; i++) {
                Image* tx = t.images[i];
                if (!((sampled >> i) & 1) || !tx || !t.is_rt[i] || tx->depth || tx->data == hud_frame_ || tx == rt) continue;
                auto wit = hud_writes_.find(tx->data);
                const uint32_t ver = wit != hud_writes_.end() ? wit->second : ~0u;
                bool have = false;
                for (auto sit = hud_snaps_.rbegin(); sit != hud_snaps_.rend() && !have; ++sit)
                    have = sit->key == tx->data && sit->ver == ver;
                if (have) continue;
                if (!Resolve(*tx)) {
                    hud_snap_failed_ = true;
                    break;
                }
                HudSnap sn;
                sn.key = tx->data;
                sn.idx = idx;
                sn.ver = ver;
                for (auto pit = hud_pool_.begin(); pit != hud_pool_.end(); ++pit)
                    if (pit->w == tx->w && pit->h == tx->h) {
                        sn.image = std::move(*pit);
                        hud_pool_.erase(pit);
                        break;
                    }
                if (!sn.image.tex) {
                    sn.image.w = tx->w;
                    sn.image.h = tx->h;
                    sn.image.guest = tx->guest;
                    sn.image.data = tx->data;
                    if (!CreateTargetImage(sn.image)) {
                        hud_snap_failed_ = true;
                        break;
                    }
                }
                Blit(*tx, WholeImage(*tx), sn.image, WholeImage(sn.image), GL_COLOR_BUFFER_BIT, GL_NEAREST);
                hud_snaps_.push_back(std::move(sn));
            }
        }
        if (rt && rt->data != hud_frame_) hud_writes_[rt->data] = ++hud_wseq_;
    }
    // a picture's HUD to draw again
    struct HudSlot {
        bool pending = false;
        uint32_t from = 0, total = 0, frame = 0;
        uint64_t depth_key = 0;
        Image out, color, depth;  // the upscaled 3D, the 3D at the render size, its depth at the output's
    };
    HudSlot hud_slot_[4];
    Image fsr_hud_;
    // a picture seeded with seed (the 3D alone, at the output's size; before: the 3D as the picture's draws saw it, its
    // alpha the fur mark) with the HUD's draws from hs.from drawn over it, in fsr_hud_; false when they can't be
    bool HudReplay(HudSlot& hs, uint32_t slot, const Image& seed, const Image& before) {
        auto fi = targets_.find(ResourceKey(hs.frame, false));
        auto zi = targets_.find(hs.depth_key);
        if (fi == targets_.end() || zi == targets_.end() || !seed.tex || !hs.depth.tex || fi->second.samples != 1 ||
            zi->second.samples != 1) {
            HudTrace("hud native: slot %u frame/depth target lost (frame %d depth %d)", slot, int(fi != targets_.end()),
                     int(zi != targets_.end()));
            return false;
        }
        Image& frame = fi->second;
        Image& z = zi->second;
        if (!ScratchColor(fsr_hud_, seed.w, seed.h)) return false;
        const float px[4] = {};
        if (!FullScreenPass(kUpscaleMixGlsl, "seed", fsr_hud_, ViewportOf(fsr_hud_.w, fsr_hud_.h),
                            {seed.view(), before.view(), before.view()}, px))
            return false;
        const auto stand = [](Image& real, Image& in) {
            std::swap(real.tex, in.tex);
            std::swap(real.w, in.w);
            std::swap(real.h, in.h);
        };
        stand(frame, fsr_hud_);
        stand(z, hs.depth);
        hud_rt_ = frame.data;
        hud_zs_ = z.data;
        const uint32_t serial = serial_;
        hud_keep_cur_ = &hud_keep_[size_t(&hs - hud_slot_) % 4];
        hud_replay_ = true;
        std::fill(std::begin(hud_count_), std::end(hud_count_), 0u);
        const bool drawn = hud_draw_(hud_self_, slot, hs.from, hs.total, false);
        hud_replay_ = false;
        hud_keep_cur_ = nullptr;
        serial_ = serial;
        stand(z, hs.depth);
        stand(frame, fsr_hud_);
        HudTrace("hud native: slot %u from %u of %u: %s; draws %u, left by DrawTargets %u, other target %u, drawn %u (%u as HUD) at %u wide (frame %ux%u)",
                 slot, hs.from, hs.total, drawn ? "drawn" : "refused by the render thread", hud_count_[0], hud_count_[1],
                 hud_count_[2], hud_count_[3], hud_count_[4], hud_size_, fsr_hud_.w, fsr_hud_.h);
        if (drawn) fsr_hud_.fur_frame = frame.fur_frame;
        return drawn;
    }
    // the HUD drawn again at the output's size over each picture that kept its parts, at the frame's Present (when the
    // render thread can draw the frame's draws again, Backend::SetHudDraw): into fsr_hud_ from the upscaled 3D, the
    // frame's colour target and its depth standing in at that size, the draws into other targets and the clears of the
    // frame left out; the picture then replaces the one kept (its slot's, or the frame's alone). A frame whose draws
    // number other than the backend counted keeps the picture laid over
    void HudPass() {
        for (uint32_t slot = 0; slot < 4; slot++) {
            HudSlot& hs = hud_slot_[slot];
            if (!hs.pending) continue;
            hs.pending = false;
            const bool kept = last_picture_ >= 0;
            if (!hud_draw_ || (kept ? !(taken_ >> slot & 1) : slot != 0)) {
                HudTrace("hud native: slot %u not shown (draw callback %d, kept %d)", slot, int(hud_draw_ != nullptr), int(kept));
                continue;
            }
            if (!hs.out.tex) continue;
            if (!HudReplay(hs, slot, hs.out, hs.color)) continue;
            if (kept) {
                CopyPicture(fsr_hud_, generated_[slot]);
                generated_[slot].fur_frame = fsr_hud_.fur_frame;
            } else if (fsr_final_ready_ && ScratchColor(fsr_final_, fsr_hud_.w, fsr_hud_.h)) {
                CopyPicture(fsr_hud_, fsr_final_);
            }
        }
    }
    // a frame presented: the time each of the pictures it showed takes (a rate of frames, over their number)
    void FsrFrameEnd() {
        const auto now = std::chrono::steady_clock::now();
        float ms = fsr_last_ == decltype(fsr_last_){} ? 16.7f : std::chrono::duration<float, std::milli>(now - fsr_last_).count();
        ms /= float(std::max(Pictures(), 1u));
        fsr_picture_ms_ = ms > 0 && ms < 1000 ? ms : 16.7f;
        fsr_last_ = now;
    }
    // the finished picture (its 2D drawn): the upscaled 3D with the 2D laid over it, at the output's size
    void Compose(Image& picture) {
        HudKeepSnaps(vel_slot_ % 4);
        fg_hud_keep_ = false;
        if (!fsr_composed_) {
            FgComposeHud();
            return;
        }
        fsr_composed_ = false;
        if (!ScratchColor(fsr_final_, fsr_out_.w, fsr_out_.h)) return;
        const float px[4] = {};
        // the HUD's draws, kept with the upscaled picture for the frame's Present (HudPass)
        const uint32_t total = std::exchange(hud_total_set_, false) ? hud_total_ : serial_;
        if (hud_pending_)
            HudTrace("hud native: composed slot %u: unsafe %d from %d total %u -> %s", vel_slot_ % 4, int(hud_unsafe_),
                     int(hud_from_), total, !hud_unsafe_ && hud_from_ != ~0u && hud_from_ < total ? "kept" : "laid over");
        HudSlot& hs = hud_slot_[vel_slot_ % 4];
        hs.pending = false;
        if (hud_pending_ && !hud_unsafe_ && hud_from_ != ~0u && hud_from_ < total) {
            std::swap(hs.out, fsr_out_);
            std::swap(hs.color, fsr_color_);
            hs.pending = true;
            hs.from = hud_from_;
            hs.total = total;
            hs.frame = hud_frame_;
            hs.depth_key = hud_depth_key_;
            fg_hud_keep_ = true;
            fg_hud_slot_ = vel_slot_ % 4;
        }
        const Image& up = hs.pending ? hs.out : fsr_out_;
        const Image& before = hs.pending ? hs.color : fsr_color_;
        if (FullScreenPass(kUpscaleMixGlsl, "mix", fsr_final_, ViewportOf(fsr_final_.w, fsr_final_.h),
                           {up.view(), picture.view(), before.view()}, px)) {
            fsr_final_.fur_frame = picture.fur_frame;
            fsr_final_ready_ = true;
        }
    }
    // the picture to show or keep: the composed one when the picture was upscaled, else its own
    Image& UpscaledPicture(Image& picture) {
        if (!fsr_final_ready_) return picture;
        fsr_final_ready_ = false;
        return fsr_final_;
    }

    struct FsrSize {
        uint32_t w = 0, h = 0, out_w = 0, out_h = 0;
    } fsr_size_;
    // the HUD drawn again at the output's size (HudAgain)
    HudDraw hud_draw_ = nullptr;
    void* hud_self_ = nullptr;
    void SetHudDraw(HudDraw draw, void* self) override {
        hud_draw_ = draw;
        hud_self_ = self;
    }
    uint32_t hud_count_[5] = {}, hud_size_ = 0;  // HudPass's draws: made, left by DrawTargets, into another target, drawn, as HUD
    bool hud_replay_ = false;   // the draws being made again at the output's size
    bool hud_pending_ = false;  // the picture's 3D was upscaled and its draws from hud_from_ can be drawn again
    bool hud_unsafe_ = false;   // a copy, a clear of the frame or a CPU write came after the 3D: not drawn again
    bool in_draw_ = false;      // inside Draw
    bool hud_total_set_ = false;
    uint32_t hud_from_ = 0, hud_total_ = 0, hud_frame_ = 0, hud_rt_ = 0, hud_zs_ = 0;
    uint64_t hud_depth_key_ = 0;
    bool fsr_want_ = false;         // FsrSettings: asked for, and not failed
    float fsr_bias_ = 0;            // the textures' LOD bias for it
    bool fsr_gl_ok_ = false;        // the context can run it (Init)
    bool fsr_prepared_ = false, fsr_failed_ = false;
    bool fsr_composed_ = false;     // the picture's 3D upscaled into fsr_out_, its 2D to be laid over it (Compose)
    bool fsr_final_ready_ = false;  // fsr_final_ is the finished picture's
    bool fsr_first_ = true, fsr_reset_ = false;
    uint32_t fsr_frame_index_ = 0;
    fsr3::Constants fsr_c_{};
    std::chrono::steady_clock::time_point fsr_last_{};
    float fsr_picture_ms_ = 16.7f;
    Image fsr_color_, fsr_out_, fsr_final_;
    GLuint fsr_program_[fsr3::kPassCount] = {};
    std::vector<ComputeSampler> fsr_samplers_[fsr3::kPassCount];
    std::vector<ComputeImage> fsr_images_[fsr3::kPassCount];
    GLuint fsr_sampler_[2] = {}, fsr_buffer_[3] = {}, fsr_frame_buffer_ = 0, fsr_fbo_ = 0;
    std::array<FsrImage, 2> fsr_accum_, fsr_luma_, fsr_upscaled_, fsr_history_;
    FsrImage fsr_intermediate_, fsr_shading_change_, fsr_new_locks_, fsr_spd_mips_, fsr_farthest_mip1_, fsr_spd_atomic_,
        fsr_dilated_reactive_, fsr_lanczos_, fsr_default_reactive_, fsr_exposure_, fsr_frame_info_, fsr_dilated_depth_,
        fsr_dilated_motion_, fsr_recon_depth_;
