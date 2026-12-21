#pragma once
// The full-screen passes' vertex shader (one triangle from the vertex index) and the frame around their pixel shader.
// A pass source is "#version 450", its resources, GPU_FS_BEGIN, its functions and its entries, GPU_FS_END: the vertex
// stage (the "vs" entry) gets the triangle and uv, the pixel stage the rest, where each entry is
//   #if defined(XBE_ENTRY_name)
//   void main() { frag = name(); }
//   #endif
// uv is the pixel's place in the picture, 0 to 1 from the top left; gl_FragCoord.xy its pixel
#define GPU_FS_BEGIN                                                                                             \
    "#ifdef XBE_STAGE_VS\n"                                                                                      \
    "layout(location = 0) out vec2 uv;\n"                                                                        \
    "void main() {\n"                                                                                            \
    "    uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));\n"                              \
    "    gl_Position = vec4(uv * vec2(2.0, -2.0) + vec2(-1.0, 1.0), 0.0, 1.0);\n"                                \
    "}\n"                                                                                                        \
    "#else\n"                                                                                                    \
    "layout(location = 0) in vec2 uv;\n"                                                                         \
    "layout(location = 0) out vec4 frag;\n"
#define GPU_FS_END "#endif\n"
