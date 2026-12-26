#include "renderer_backend.h"

namespace rerevved::gpu
{

RendererBackend ParseRendererBackend(std::string_view value) noexcept
{
    if (value == "xenos")
    {
        return RendererBackend::Xenos;
    }
    if (value == "native")
    {
        return RendererBackend::Native;
    }
    return RendererBackend::Invalid;
}

RendererBackend LatchPlayerRendererBackend(std::string_view value, bool commandLine) noexcept
{
#if defined(_WIN32)
    if (commandLine && value == "native")
        return LatchRendererBackend(value);
#else
    (void)value;
    (void)commandLine;
#endif
    return LatchRendererBackend("xenos");
}

const char* RendererBackendName(RendererBackend backend) noexcept
{
    switch (backend)
    {
        case RendererBackend::Xenos:
            return "xenos";
        case RendererBackend::Native:
            return "native";
        case RendererBackend::Invalid:
            return "invalid";
    }
    return "invalid";
}

RendererBackend LatchRendererBackend(std::string_view value) noexcept
{
    const RendererBackend backend = ParseRendererBackend(value);
    if (backend != RendererBackend::Invalid)
    {
        detail::selectedBackend.store(backend, std::memory_order_release);
    }
    return backend;
}

} // namespace rerevved::gpu
