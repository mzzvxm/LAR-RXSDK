#pragma once

#include <rex/platform.h>
#include <rex/types.h>

namespace rex::kernel {
// Set before launching the title. Zero disables the corresponding hint.
REX_KERNEL_API void ConfigureAudioMixer(u32 entry, u32 critical_section, bool trace);
}  // namespace rex::kernel
