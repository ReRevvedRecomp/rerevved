#pragma once

// The D3D12 debug layer for the Plume GPU cases, on when
// REREVVED_TEST_D3D12_DEBUG_LAYER=1. The layer is enabled when the process
// starts (native_plume_backend_probe.h). Attach reports each message the layer
// raises for a device to stderr and counts it, and fails the case when the
// device was created without the layer.

#include "native_plume_backend_probe.h"

#include <plume_d3d12.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace rerevved::tests::plume_debug
{

// Messages of corruption or error severity, which a run with the layer on must not raise.
inline std::atomic<unsigned>& Errors()
{
    static std::atomic<unsigned> count{ 0 };
    return count;
}

inline void CALLBACK Report(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, LPCSTR description, void*)
{
    if (severity == D3D12_MESSAGE_SEVERITY_CORRUPTION || severity == D3D12_MESSAGE_SEVERITY_ERROR)
        Errors().fetch_add(1);
    std::fprintf(stderr, "D3D12DEBUG severity=%d id=%d %s\n", int(severity), int(id), description);
}

inline void Attach(plume::RenderDevice& device)
{
    if (!plume_probe::DebugLayerRequested())
        return;
    auto*                                   d12 = dynamic_cast<plume::D3D12Device*>(&device);
    Microsoft::WRL::ComPtr<ID3D12InfoQueue> infoQueue;
    UNSCOPED_INFO("the device has the debug layer that was requested");
    REQUIRE(d12);
    REQUIRE(SUCCEEDED(d12->d3d->QueryInterface(IID_PPV_ARGS(&infoQueue))));
    Microsoft::WRL::ComPtr<ID3D12InfoQueue1> queue;
    DWORD                                    cookie = 0;
    if (SUCCEEDED(infoQueue.As(&queue)))
        queue->RegisterMessageCallback(Report, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
}

} // namespace rerevved::tests::plume_debug
