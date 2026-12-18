// What the OpenGL renderer takes from desktop GL, on Android's OpenGL ES 3.2: the names and constants ES lacks, and
// stand-ins for the calls (opengl.cpp loads every function by name, so none of these is linked)
#pragma once
#define GL_GLEXT_PROTOTYPES 1
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>

#include <cstdint>
#include <cstring>
#include <vector>

#define APIENTRY GL_APIENTRY
#define GL_BGRA GL_BGRA_EXT
#define GL_R16 GL_R16_EXT
#define GL_FILL 0x1B02
#define GL_LINE 0x1B01
#define GL_POLYGON_OFFSET_LINE 0x2A02
#define GL_POLYGON_OFFSET_POINT 0x2A01
#define GL_TEXTURE_LOD_BIAS 0x8501
#define GL_SAMPLES_PASSED GL_ANY_SAMPLES_PASSED
#define GL_TIMESTAMP 0x8E28
#define GL_UPPER_LEFT 0x8CA2
#define GL_LOWER_LEFT 0x8CA1
#define GL_ZERO_TO_ONE 0x935F
#define GL_MAP_PERSISTENT_BIT 0x0040  // never mapped so: no BufferStorage
#define GL_MAP_COHERENT_BIT 0x0080
#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#endif

extern "C" {
void glPolygonMode(GLenum, GLenum);
void glDrawBuffer(GLenum);
void glViewportIndexedf(GLuint, GLfloat, GLfloat, GLfloat, GLfloat);
void glTexImage2DMultisample(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLboolean);
void glQueryCounter(GLuint, GLenum);
void glGetQueryObjectui64v(GLuint, GLenum, uint64_t*);
void glClipControl(GLenum, GLenum);
void glBufferStorage(GLenum, GLsizeiptr, const void*, GLbitfield);
}

// ES takes no BGRA pixels into an RGBA8 texture or out of it: red and blue swapped on the CPU
namespace gpu::es {
inline PFNGLTEXIMAGE2DPROC tex_image;
inline PFNGLTEXSUBIMAGE2DPROC tex_sub_image;
inline PFNGLTEXIMAGE3DPROC tex_image_3d;
inline PFNGLREADPIXELSPROC read_pixels;
inline PFNGLPIXELSTOREIPROC pixel_store;
inline PFNGLSAMPLERPARAMETERFPROC sampler_f;
inline PFNGLDRAWBUFFERSPROC draw_buffers;
inline PFNGLTEXSTORAGE2DMULTISAMPLEPROC storage_multisample;
inline thread_local GLint unpack_row, pack_row;

inline const void* Swapped(const void* p, size_t texels) {
    static thread_local std::vector<uint8_t> out;
    out.resize(texels * 4);
    const auto* in = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < texels * 4; i += 4) {
        out[i] = in[i + 2], out[i + 1] = in[i + 1], out[i + 2] = in[i], out[i + 3] = in[i + 3];
    }
    return out.data();
}
// the texels a picture of w by h by d spans in client memory
inline size_t Span(GLsizei w, GLsizei h, GLsizei d, GLint row) {
    return w && h && d ? size_t(row ? row : w) * (size_t(h) * d - 1) + w : 0;
}
inline void GL_APIENTRY TexImage2D(GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty, const void* p) {
    if (f == GL_BGRA) f = GL_RGBA, p = p ? Swapped(p, Span(w, h, 1, unpack_row)) : p;
    tex_image(t, l, i, w, h, b, f, ty, p);
}
inline void GL_APIENTRY TexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void* p) {
    if (f == GL_BGRA) f = GL_RGBA, p = Swapped(p, Span(w, h, 1, unpack_row));
    tex_sub_image(t, l, x, y, w, h, f, ty, p);
}
inline void GL_APIENTRY TexImage3D(GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLsizei d, GLint b, GLenum f, GLenum ty, const void* p) {
    if (f == GL_BGRA) f = GL_RGBA, p = p ? Swapped(p, Span(w, h, d, unpack_row)) : p;
    tex_image_3d(t, l, i, w, h, d, b, f, ty, p);
}
inline void GL_APIENTRY ReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, void* p) {
    const bool bgra = f == GL_BGRA;
    read_pixels(x, y, w, h, bgra ? GL_RGBA : f, ty, p);
    if (!bgra) return;
    auto* row = static_cast<uint8_t*>(p);
    for (GLsizei j = 0; j < h; j++, row += size_t(pack_row ? pack_row : w) * 4)
        for (size_t i = 0; i < size_t(w) * 4; i += 4) std::swap(row[i], row[i + 2]);
}
inline void GL_APIENTRY PixelStorei(GLenum name, GLint v) {
    if (name == GL_UNPACK_ROW_LENGTH) unpack_row = v;
    if (name == GL_PACK_ROW_LENGTH) pack_row = v;
    pixel_store(name, v);
}
inline void GL_APIENTRY SamplerParameterf(GLuint s, GLenum name, GLfloat v) {
    if (name != GL_TEXTURE_LOD_BIAS) sampler_f(s, name, v);  // ES has no sampler bias
}
inline void GL_APIENTRY DrawBuffer(GLenum b) { draw_buffers(1, &b); }
inline void GL_APIENTRY TexImage2DMultisample(GLenum t, GLsizei s, GLenum i, GLsizei w, GLsizei h, GLboolean fixed) {
    storage_multisample(t, s, i, w, h, fixed);
}
inline void GL_APIENTRY PolygonMode(GLenum, GLenum) {}
inline void GL_APIENTRY QueryCounter(GLuint, GLenum) {}
inline void GL_APIENTRY GetQueryObjectui64v(GLuint, GLenum, uint64_t* v) { *v = 0; }
}  // namespace gpu::es
