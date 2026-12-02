// The glow: the blur of the end of the frame (0x1DA7D0) draws four passes of the glow mask into the 256x128 target
// through 0x1DABB0, which sets the pixel shader's four tap weights to pow(spread, i) (0x3E3DF0, called from
// 0x1DAF0B, the result in xmm0), the spread 0.6 on one screen. The spread sets the length of the streaks, so the
// strength is the weights' scale: the hook on 0x3E3DF0 multiplies the ones that call asks for.
#include "common/glow.h"

#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

int32_t glow::g_percent = 100;

X86_EXTERN_FUNC(__imp__sub_003E3DF0);
X86_FUNC(sub_003E3DF0) {
    // the return address is on the stack at entry: the call from the glow's weights
    const bool weights = kernel::R32(ctx.esp) == 0x1DAF10;
    __imp__sub_003E3DF0(ctx, base);
    if (weights && glow::g_percent != 100) ctx.xmm[0].f[0] *= float(glow::g_percent) * 0.01f;
}
