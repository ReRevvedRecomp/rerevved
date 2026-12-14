#pragma once

#include "native_shader_pack_pins.h"

namespace rerevved::gpu
{

inline constexpr bool kNativeHelperSpirvBuilt =
#if defined(REREVVED_NATIVE_HELPER_SPIRV)
    true;
#else
    false;
#endif

inline constexpr bool kNativePresentSpirvBuilt =
#if defined(REREVVED_NATIVE_PRESENT_SPIRV)
    true;
#else
    false;
#endif

inline constexpr bool kNativeDualPackPinned = kNativeDualPackPin.Complete();

} // namespace rerevved::gpu
