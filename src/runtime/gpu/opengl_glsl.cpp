// The OpenGL renderer's GLSL: the source every renderer shares through glslang to SPIR-V, then SPIRV-Cross (opengl_glsl.h)
#include "gpu/opengl_glsl.h"

#include "gpu/glsl.h"
#include "gpu/post_glsl.h"

#include <glslang/Public/ShaderLang.h>
#include <spirv_glsl.hpp>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <utility>

namespace gpu {
namespace {

EShLanguage LanguageOf(char profile) {
    switch (profile) {
        case 'v': return EShLangVertex;
        case 'g': return EShLangGeometry;
        case 'h': return EShLangTessControl;
        case 'd': return EShLangTessEvaluation;
        default: return EShLangFragment;
    }
}

}  // namespace

void GlslInit() {
    static std::once_flag once;
    std::call_once(once, [] { glslang::InitializeProcess(); });
    glsl::Init();
}

// A pixel shader whose alpha test never passes ends in a discard with its return (dead code) removed: SPIRV-Cross prints
// "discard;" last in a function that returns a value, which NVIDIA's compiler rejects ("has no return statement").
// A return of zero is put after it, in each function at the left margin whose header line starts with a float or
// vector type and whose last statement is the discard
void ReturnAfterDiscard(std::string& glsl) {
    static const char kEnd[] = "discard;\n}\n";
    for (size_t at = glsl.find(kEnd); at != std::string::npos; at = glsl.find(kEnd, at + 1)) {
        // the body's opening brace at the left margin, and the header line before it
        const size_t brace = glsl.rfind("\n{\n", at);
        if (brace == std::string::npos) continue;
        const size_t line = glsl.rfind('\n', brace - 1);
        const size_t start = line == std::string::npos ? 0 : line + 1;
        // a function's end is at the left margin: no other function's brace lies between
        if (glsl.find("\n}\n", brace) < at) continue;
        const std::string header = glsl.substr(start, brace - start);
        size_t space = header.find(' ');
        if (space == std::string::npos) continue;
        const std::string type = header.substr(0, space);
        if (type != "float" && type.rfind("vec", 0) != 0) continue;
        glsl.insert(at + 9, "    return " + type + "(0.0);\n");
    }
}

bool SourceToDriverGlsl(const std::string& src, const char* entry, const char* profile, uint32_t version, std::string& glsl,
                std::vector<Bind>& binds, std::string& err, bool flip, bool pack420) {
    const EShLanguage stage = LanguageOf(profile[0]);
    std::vector<uint32_t> spirv;
    if (!glsl::IsGlsl(src)) {
        err = "not a GLSL source";
        return false;
    }
    glsl::Target cross;
    cross.cb = glsl::kCrossCb, cross.tex = glsl::kCrossTex, cross.smp = glsl::kCrossSmp;
    if (!glsl::Compile(src, entry, profile, cross, spirv, err)) return false;
    try {
        spirv_cross::CompilerGLSL c(std::move(spirv));
        auto o = c.get_common_options();
        o.version = version;
        #ifdef __ANDROID__
        o.es = true;
        o.fragment.default_float_precision = spirv_cross::CompilerGLSL::Options::Highp;
        o.fragment.default_int_precision = spirv_cross::CompilerGLSL::Options::Highp;
#else
        o.es = false;
#endif
        o.vulkan_semantics = false;
        o.enable_420pack_extension = pack420;
        // each stage is a program of its own: gl_PerVertex redeclared, and GLSL before 4.10 names stage inputs and
        // outputs by location only with the extension
        o.separate_shader_objects = !o.es;
        // depth 0 to 1 and the rows are glClipControl's, without it the last vertex stage's (a geometry shader's
        // below: SPIRV-Cross fixes up at the entry point's end only, past its vertices)
        o.vertex.fixup_clipspace = flip && (stage == EShLangVertex || stage == EShLangTessEvaluation);
        o.vertex.flip_vert_y = o.vertex.fixup_clipspace;
        c.set_common_options(o);
        const std::string suffix = std::string("_") + profile[0];
        const auto resources = c.get_shader_resources();
        // what one stage hands the next named by its location, the same on both sides: a driver that links stages by
        // name rather than by location (macOS's) otherwise finds the vertex stage's _entryPointOutput_uv apart from
        // the pixel stage's i_uv. The vertex inputs and the pixel outputs keep theirs
        auto by_location = [&](const spirv_cross::SmallVector<spirv_cross::Resource>& list) {
            for (const auto& r : list)
                if (c.has_decoration(r.id, spv::DecorationLocation) && !c.has_decoration(r.id, spv::DecorationPatch))
                    c.set_name(r.id, "xbe_io" + std::to_string(c.get_decoration(r.id, spv::DecorationLocation)) +
                                         (c.has_decoration(r.id, spv::DecorationComponent)
                                              ? "_" + std::to_string(c.get_decoration(r.id, spv::DecorationComponent))
                                              : std::string()));
        };
        if (stage != EShLangVertex) by_location(resources.stage_inputs);
        if (stage != EShLangFragment) by_location(resources.stage_outputs);
        for (const auto& ub : resources.uniform_buffers) {
            std::string name = c.get_name(ub.base_type_id) + suffix;
            if (!pack420) name = "B" + std::to_string(c.get_decoration(ub.id, spv::DecorationBinding)) + "_" + name;
            c.set_name(ub.base_type_id, name);
        }
        const uint32_t dummy = c.build_dummy_sampler_for_combined_images();
        c.build_combined_image_samplers();
        binds.clear();
        for (const auto& r : c.get_combined_image_samplers()) {
            const uint32_t t = c.get_decoration(r.image_id, spv::DecorationBinding) - glsl::kCrossTex;
            const uint32_t s = dummy && r.sampler_id == dummy
                                   ? kNoSampler
                                   : c.get_decoration(r.sampler_id, spv::DecorationBinding) - glsl::kCrossSmp;
            const int unit = Unit(t, s);
            if (unit < 0) {
                err = "texture t" + std::to_string(t) + " with sampler s" + std::to_string(s) + " has no unit";
                return false;
            }
            const auto& type = c.get_type_from_variable(r.combined_id);
            uint32_t target = kGlTexture2D;
            if (type.image.dim == spv::DimCube) target = kGlTextureCube;
            else if (type.image.dim == spv::Dim3D) target = kGlTexture3D;
            else if (type.image.ms) target = kGlTexture2DMs;
            c.set_decoration(r.combined_id, spv::DecorationBinding, uint32_t(unit));
            c.set_name(r.combined_id, "u" + std::to_string(unit) + "_" + std::to_string(r.combined_id) + suffix);
            binds.push_back({uint8_t(unit), uint8_t(t), uint8_t(s), 0, target});
        }
        glsl = c.compile();
        ReturnAfterDiscard(glsl);
        // gl_CullDistance is GLSL 4.5 (or ARB_cull_distance): the redeclared gl_PerVertex lists it though nothing writes
        // it, and macOS's 4.1 compiler refuses the field. It is dropped where the version lacks it
        if (!o.es && version < 450) {
            const std::string field = "    float gl_CullDistance[";
            for (size_t at = 0; (at = glsl.find(field)) != std::string::npos;) {
                const size_t end = glsl.find('\n', at);
                glsl.erase(at, end == std::string::npos ? std::string::npos : end + 1 - at);
            }
        }
        // ES has no noperspective but by NVIDIA's extension, which Mali lacks: the quads' positions (QuadGlsl) are
        // interpolated with perspective there, the same for 2D draws, whose w is one across a quad
        if (o.es) {
            for (const char* word : {"#extension GL_NV_shader_noperspective_interpolation : require\n", "noperspective "})
                for (size_t at; (at = glsl.find(word)) != std::string::npos;) glsl.erase(at, std::strlen(word));
        }
        // ES converts no int to uint by itself: SPIRV-Cross's tessellation control shader takes its point's number
        // (gl_InvocationID, an int) into a uint, which Mali refuses
        if (o.es && stage == EShLangTessControl) {
            const std::string from = "= gl_InvocationID;", to = "= uint(gl_InvocationID);";
            for (size_t at = 0; (at = glsl.find(from, at)) != std::string::npos; at += to.size())
                glsl.replace(at, from.size(), to);
        }
        // a pixel shader that discards every pixel (its alpha test folded to false) ends its value function in
        // discard alone; NVIDIA's compiler wants a return there
        if (stage == EShLangFragment) {
            const size_t at = glsl.find("\nvec4 _main(");
            const size_t end = at == std::string::npos ? at : glsl.find("\n}\n", at);
            const std::string tail = "\n    discard;";
            if (end != std::string::npos && end >= tail.size() && glsl.compare(end - tail.size() + 0, tail.size(), tail) == 0)
                glsl.insert(end, "\n    return vec4(0.0);");
        }
        if (flip && stage == EShLangGeometry) {
            const std::string emit = "EmitVertex();";
            const std::string fixup = "gl_Position.z = 2.0 * gl_Position.z - gl_Position.w; "
                                      "gl_Position.y = -gl_Position.y; ";
            for (size_t at = 0; (at = glsl.find(emit, at)) != std::string::npos; at += fixup.size() + emit.size())
                glsl.insert(at, fixup);
        }
    } catch (const std::exception& e) {
        err = std::string("SPIRV-Cross: ") + e.what();
        return false;
    }
    return true;
}

// the pyramids' callbacks load any level by number, but the shaders only ever load level 5 (the one the last group
// reads back): the loads of the others are dropped, so those images are only written, and need no second unit on ES
static void DropDeadLoads(std::string& glsl) {
    for (const char* prefix : {"imageLoad(rw_spd_mip", "imageLoad(rw_inpainting_pyramid"}) {
        const size_t n = std::strlen(prefix);
        for (size_t at = 0; (at = glsl.find(prefix, at)) != std::string::npos;) {
            size_t p = at + n;
            while (p < glsl.size() && glsl[p] >= '0' && glsl[p] <= '9') p++;
            const std::string level = glsl.substr(at + n, p - at - n);
            if (level == "5" || level.empty()) {
                at = p;
                continue;
            }
            int depth = 1;
            size_t q = at + 10;  // past "imageLoad("
            for (; q < glsl.size() && depth; q++) depth += glsl[q] == '(' ? 1 : glsl[q] == ')' ? -1 : 0;
            glsl.replace(at, q - at, "vec4(0.0)");
            at += 9;
        }
    }
}

// the upscaler's frame info (one RGBA32F texel its luma pyramid reads and writes, a thread alone) as a storage buffer
// of one vec4 at the image's binding
static bool FrameInfoToBuffer(std::string& glsl, uint32_t binding) {
    const size_t decl = glsl.find("uniform highp image2D rw_frame_info;");
    const size_t line = decl == std::string::npos ? decl : glsl.rfind('\n', decl);
    if (line == std::string::npos) return false;
    glsl.replace(line + 1, decl + 36 - line - 1,
                 "layout(binding = " + std::to_string(binding) + ", std430) coherent buffer FrameInfoBuffer { vec4 frame_info_data; };");
    for (size_t at; (at = glsl.find("imageLoad(rw_frame_info,")) != std::string::npos;) {
        int depth = 1;
        size_t q = at + 10;
        for (; q < glsl.size() && depth; q++) depth += glsl[q] == '(' ? 1 : glsl[q] == ')' ? -1 : 0;
        glsl.replace(at, q - at, "frame_info_data");
    }
    for (size_t at; (at = glsl.find("imageStore(rw_frame_info,")) != std::string::npos;) {
        const size_t comma = glsl.find("ivec2(", at);  // imageStore(rw_frame_info, ivec2(0), value)
        int depth = 1;
        size_t q = at + 11, value = std::string::npos;
        for (; q < glsl.size() && depth; q++) {
            if (glsl[q] == '(') depth++;
            else if (glsl[q] == ')') depth--;
            else if (glsl[q] == ',' && depth == 1 && comma != std::string::npos && q > comma) value = q + 1;
        }
        if (value == std::string::npos) return false;
        glsl.replace(at, q - at, "frame_info_data = " + glsl.substr(value, q - 1 - value));
    }
    return true;
}

// ES lets only the 32-bit one-channel images be read and written: any other a shader does both with is declared twice,
// a write-only image and a read-only one (named name_r, at a unit of its own, with the same binding in images: the
// caller binds the one texture to both)
static void SplitReadWriteImages(std::string& glsl, std::vector<ComputeImage>& images) {
    std::string out;
    std::vector<std::pair<std::string, std::string>> reads;  // the name written, the one read
    uint32_t next = 0;
    for (const ComputeImage& im : images)
        if (im.unit != kImageIsBuffer) next = std::max<uint32_t>(next, im.unit + 1u);
    size_t at = 0;
    while (at < glsl.size()) {
        size_t end = glsl.find('\n', at);
        if (end == std::string::npos) end = glsl.size() - 1;
        const std::string line = glsl.substr(at, end + 1 - at);
        at = end + 1;
        const size_t decl = line.find("uniform ");
        const bool image = line.compare(0, 15, "layout(binding ") == 0 && decl != std::string::npos &&
                           line.find("image2D ", decl) != std::string::npos && line.find("readonly") == std::string::npos &&
                           line.find("writeonly") == std::string::npos;
        const size_t comma = line.find(", ");
        const size_t close = line.find(')');
        if (!image || comma == std::string::npos || close == std::string::npos || comma > close) {
            out += line;
            continue;
        }
        const std::string format = line.substr(comma + 2, close - comma - 2);
        if (format.compare(0, 3, "r32") == 0) {
            out += line;
            continue;
        }
        const uint32_t unit = uint32_t(std::strtoul(line.c_str() + 17, nullptr, 10));
        const size_t semi = line.rfind(';');
        const size_t sp = line.rfind(' ', semi);
        const std::string name = line.substr(sp + 1, semi - sp - 1);
        std::string tail = line.substr(decl, sp + 1 - decl);  // uniform, any coherent, the precision and type
        for (size_t q; (q = tail.find("coherent ")) != std::string::npos;) tail.erase(q, 9);
        const std::string layout_w = "layout(binding = " + std::to_string(unit) + ", " + format + ")";
        const std::string layout_r = "layout(binding = " + std::to_string(next) + ", " + format + ")";
        const bool loads = glsl.find("imageLoad(" + name + ",") != std::string::npos;
        const bool stores = glsl.find("imageStore(" + name + ",") != std::string::npos;
        if (!loads || !stores) {  // one way only: no second unit
            out += layout_w + (loads ? " readonly " : " writeonly ") + tail + name + ";\n";
            continue;
        }
        out += layout_w + " coherent writeonly " + tail + name + ";\n";
        out += layout_r + " coherent readonly " + tail + name + "_r;\n";
        for (const ComputeImage& im : std::vector<ComputeImage>(images))
            if (im.unit == unit) images.push_back({im.binding, uint8_t(next)});
        next++;
        reads.emplace_back(name, name + "_r");
    }
    for (const auto& [name, read] : reads)
        for (size_t p = 0; (p = out.find("imageLoad(" + name + ",", p)) != std::string::npos;) {
            out.replace(p + 10, name.size(), read);
            p += 10 + read.size();
        }
    glsl = std::move(out);
}

uint32_t EsStorageFormat(uint32_t f) {
    switch (f) {
        case 0x822D: case 0x822F: return 0x881A;  // R16F, RG16F -> RGBA16F
        case 0x8229: case 0x822B: return 0x8058;  // R8, RG8 -> RGBA8
        case 0x8232: return 0x8236;               // R8UI -> R32UI
        case 0x8239: return 0x8D88;               // RG16I -> RGBA16I
        default: return f;
    }
}

bool ComputeToDriverGlsl(const std::vector<uint32_t>& spirv, uint32_t version, std::string& glsl,
                         std::vector<ComputeSampler>& samplers, std::vector<ComputeImage>& images, std::string& err,
                         bool es) {
    constexpr uint32_t kLinearSampler = 31;  // fsr3.cpp's kBindLinear (the point sampler's is 30)
    try {
        std::vector<uint32_t> words;
        if (es) {  // the storage images' formats ES has no layout for, as their stand-ins, in the SPIR-V itself
            words = spirv;
            for (size_t i = 5; i < words.size();) {
                const uint32_t op = words[i] & 0xFFFF, n = words[i] >> 16;
                if (!n) break;
                if (op == 25 && n >= 9 && words[i + 7] == 2) {  // OpTypeImage, sampled = 2: a storage image
                    uint32_t& f = words[i + 8];
                    if (f == 7 || f == 9) f = 2;        // Rg16f, R16f -> Rgba16f
                    else if (f == 13 || f == 15) f = 4;  // Rg8, R8 -> Rgba8
                    else if (f == 39) f = 33;            // R8ui -> R32ui
                    else if (f == 26) f = 22;            // Rg16i -> Rgba16i
                }
                i += n;
            }
        }
        spirv_cross::CompilerGLSL c(es ? words : spirv);
        auto o = c.get_common_options();
        o.version = version;
        o.es = es;
        o.vulkan_semantics = false;
        o.enable_420pack_extension = false;  // 4.30 and ES 3.20 have binding layouts
        if (es) o.fragment.default_float_precision = spirv_cross::CompilerGLSL::Options::Highp;
        if (es) o.fragment.default_int_precision = spirv_cross::CompilerGLSL::Options::Highp;
        c.set_common_options(o);
        const auto resources = c.get_shader_resources();
        images.clear();
        uint32_t unit = 0;
        std::vector<std::pair<uint32_t, spirv_cross::ID>> storage;
        int frame_info_binding = -1;
        for (const auto& r : resources.storage_images) {
            const uint32_t binding = c.get_decoration(r.id, spv::DecorationBinding);
            if (es && r.name == "rw_frame_info") {  // read and written by one thread, in four floats: a buffer on ES
                frame_info_binding = int(binding);
                continue;
            }
            storage.emplace_back(binding, r.id);
        }
        std::sort(storage.begin(), storage.end());
        for (const auto& [binding, id] : storage) {
            c.set_decoration(id, spv::DecorationBinding, unit);
            images.push_back({uint8_t(binding), uint8_t(unit++)});
        }
        const uint32_t dummy = c.build_dummy_sampler_for_combined_images();
        c.build_combined_image_samplers();
        samplers.clear();
        unit = 0;
        for (const auto& r : c.get_combined_image_samplers()) {
            const uint32_t t = c.get_decoration(r.image_id, spv::DecorationBinding);
            const bool linear = !(dummy && r.sampler_id == dummy) && c.get_decoration(r.sampler_id, spv::DecorationBinding) == kLinearSampler;
            c.set_decoration(r.combined_id, spv::DecorationBinding, unit);
            c.set_name(r.combined_id, "u" + std::to_string(unit) + "_" + std::to_string(r.combined_id));
            samplers.push_back({uint8_t(t), uint8_t(linear), uint8_t(unit++), 0});
        }
        glsl = c.compile();
        if (es) {
            if (frame_info_binding >= 0) {
                if (!FrameInfoToBuffer(glsl, uint32_t(frame_info_binding))) {
                    err = "the frame info image isn't as expected";
                    return false;
                }
                images.push_back({uint8_t(frame_info_binding), kImageIsBuffer});
            }
            DropDeadLoads(glsl);
            SplitReadWriteImages(glsl, images);
        }
    } catch (const std::exception& e) {
        err = std::string("SPIRV-Cross: ") + e.what();
        return false;
    }
    return true;
}

int GlslBindingOf(const char* name, char kind) {
    if (!name || name[0] != kind || name[1] < '0' || name[1] > '9') return -1;
    int n = 0, i = 1;
    for (; name[i] >= '0' && name[i] <= '9'; i++) n = n * 10 + (name[i] - '0');
    return name[i] == '_' ? n : -1;
}

const std::string& GlDepthBytesMultisampled() {
    static const std::string source = glsl::Define(kDepthBytesGlsl, "#define DEPTH_MULTISAMPLED\n#define DEPTH_SIZE_CONSTANT\n");
    return source;
}

}  // namespace gpu
