// The particle simulator's systems (Game\ParticleSimulator, particleInstance.cpp): 0x1E29B0 makes one (0x1F0 bytes,
// the first stack argument; vtable 0x5F5CEC), copying the matrix it is placed by (the level's placement's +0x10, from
// 0x1E54E0, or a spawned effect's, from 0x1E5100) to +0x10 (D3D rows, its place +0x40..+0x48) and its name to +0xAC
// (up to 127 characters). Its sprites are drawn by its render instance (vtable 0x5F5D08, draw 0x1E2BF0) through the
// point sprite program, in the simulator's space (a tenth of the level's, the instance's matrix scaling by 10).
//
// Each system made is handed to explosions.cpp, whose smoke flares stand where theirs burns rather than where their
// lowest sprites happen to be.
#include <cstdint>
#include <cstring>

#include "common/explosions.h"
#include "cpu/x86_ops.h"

namespace {
constexpr uint32_t kMatrix = 0x10, kName = 0xAC, kNameMax = 127;

float F(uint8_t* base, uint32_t a) {
    const uint32_t bits = X86_MEM32(a);
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_001E29B0);
X86_FUNC(sub_001E29B0) {
    const uint32_t self = X86_MEM32(ctx.esp + 4);
    __imp__sub_001E29B0(ctx, base);
    if (!self) return;
    char name[kNameMax + 1];
    for (uint32_t i = 0; i < kNameMax; i++)
        if (!(name[i] = char(X86_MEM8(self + kName + i)))) break;
    name[kNameMax] = 0;
    const float pos[3] = {F(base, self + kMatrix + 0x30), F(base, self + kMatrix + 0x34), F(base, self + kMatrix + 0x38)};
    explosions::ParticleSystemMade(name, pos);
}
