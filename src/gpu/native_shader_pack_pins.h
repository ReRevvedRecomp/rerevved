#pragma once

#include "native_executor.h"

#include <string_view>

namespace rerevved::gpu
{

// A pin with an empty field pins nothing and the loader refuses it, so an unfilled pin cannot admit a pack.
struct NativePackPin
{
    std::string_view corpus;
    std::string_view adapter;
    std::string_view compiler;
    std::string_view pack;

    constexpr bool Complete() const noexcept
    {
        return !corpus.empty() && !adapter.empty() && !compiler.empty() && !pack.empty();
    }
};

// Equals the D3D12 pin in native_draw_families.h; they change together. An empty field would keep Vulkan refused.
inline constexpr NativePackPin kNativeDualPackPin{
    "146d8ffe01981cacd26053cb62aa6994a9d51a2b4e60eeba227ae586c75be519",
    "d0fb040b0d1c68bb6e784aadeb179ad6eab672fb3b1a3df9036f304b7b3cde7b",
    "dxc a0ea17e77bca8eaf/1220478c87af9755/e038a9755387fc39",
    "f77a63fb7aecc7b33896c438e792220d68e8e48731d80bdcf5dad568dc544ef2",
};

} // namespace rerevved::gpu
