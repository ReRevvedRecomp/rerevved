// Observes the D3D12 command-list calls the native executor records and pins
// them for the fixture frames of the D3D12 tests of native_render_frame_mrt,
// native_depth_only_frame, native_frame_assembler_d3d12 and
// native_corpus_controls_d3d12. A fixture run is the whole existing test case,
// invoked in-process while every owner list is wrapped.
//
// The stream is one global sequence of events in arrival order: each recorded
// call and each queue submission, tagged with the ordinal of its list. A call
// is hashed by kind and its run-stable arguments: counts, formats, states,
// topology, sizes, clear values, and the resource description. Pipeline states,
// root signatures, descriptor heaps and resources are hashed by ordinal of
// first appearance in the capture, kept as private data on the object, together
// with a description hash taken once at that first appearance: the resource or
// heap description. Pipeline states and root signatures have no readable
// description and stay ordinals. Replacing one
// object by a different one changes the hash; exchanging two same-description
// objects from the start onward does not, because first-appearance numbering
// gives both streams the same ordinals, and only a swap that begins part-way
// through the capture is visible. A descriptor table
// is hashed by root index and the ordinal of the set heap holding its base
// plus the descriptor index within that heap. A placed texture footprint's
// offset is hashed as the step from the previous copy out of the same buffer
// in the same list, since absolute offsets follow pool history. Not hashed, because they are
// addresses or handles with no run-stable identity: root constant buffer
// views, vertex, index and stream buffer locations, render target and
// depth-stencil handles, and 32-bit constant values.
//
// The capture holds every resource it sees until it ends, so texture pools
// whose reuse timing depends on which thread drops the last holder always miss.
// It lets the GPU fall at most one submission behind a queue: each fence signal
// waits for the queue's previous one, since a renderer retires frames and
// returns their pooled buffers by polling its fence. The frame assembler still
// shows run-to-run differences in which resources its barriers and copies
// name, so only its counts are pinned.
//
// Set REREVVED_TEST_NATIVE_D3D12=1 to run; a missing or non-castable device
// skips.

#include "gpu/d3d12/native_renderer_d3d12.h"
#include "native_recording_command_list.h"

#include <Windows.h>
#include <d3d12.h>
#include <d3dcommon.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_case_info.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/interfaces/catch_interfaces_registry_hub.hpp>
#include <catch2/interfaces/catch_interfaces_testcase.hpp>
#include <cstdint>
#include <cstring>
#include <format>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <rex/cvar.h>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <wrl/client.h>

using namespace rerevved::tests::recording;

REXCVAR_DECLARE(bool, native_vertex_residency);
REXCVAR_DECLARE(bool, native_vertex_residency_exact);
REXCVAR_DECLARE(bool, native_index_residency);
REXCVAR_DECLARE(bool, native_forecast_at_admission);
REXCVAR_DECLARE(bool, native_forecast_verify);
REXCVAR_DECLARE(bool, native_rtv_write_cache);
REXCVAR_DECLARE(bool, native_srv_table_reuse);
REXCVAR_DECLARE(bool, native_texture_set_memo);
REXCVAR_DECLARE(bool, native_skip_null_cube_srv);
REXCVAR_DECLARE(bool, native_readback_pool);
REXCVAR_DECLARE(bool, native_surface_texture_pool);
REXCVAR_DECLARE(bool, native_skip_dead_draw_setup);

namespace
{

constexpr std::size_t kCalls = static_cast<std::size_t>(Call::Count);
// Call::Count stands for a queue submission in counts, traces and goldens.
constexpr Call kSubmit = Call::Count;

const char* kindName(Call kind)
{
    return kind == kSubmit ? "Submit" : kCallNames[static_cast<std::size_t>(kind)];
}

// {B4A0A0C6-2F3B-4C0F-9E55-1D6F1C0B7A21}
constexpr GUID kIdentityGuid = { 0xb4a0a0c6, 0x2f3b, 0x4c0f, { 0x9e, 0x55, 0x1d, 0x6f, 0x1c, 0x0b, 0x7a, 0x21 } };

struct IdentityTag
{
    std::uint64_t generation;
    std::uint64_t ordinal;
};

struct Event
{
    Call          kind;
    std::uint64_t digest;
    // Diagnostic only, not hashed: the first transition's StateBefore.
    std::uint32_t before = 0;
    std::uint64_t object = 0;
};

// A distinct buffer description: the fields that shape it by name, and a digest
// of every other field of the creation.
struct BufferKind
{
    std::uint64_t width    = 0;
    std::uint32_t heapType = 0, initialState = 0, flags = 0;
    std::uint64_t rest = 0;

    auto operator<=>(const BufferKind&) const = default;
};

// A description with the creation count it must have, from min to max.
struct BufferKindGolden
{
    BufferKind    kind;
    std::uint64_t min, max;
};

// A distinct texture description: the fields that shape it by name, and a digest
// of every other field of the creation.
struct TextureKind
{
    std::uint64_t width  = 0;
    std::uint32_t height = 0, arraySize = 0, mipLevels = 0, format = 0, sampleCount = 0, flags = 0, initialState = 0, initialLayout = 0, castableCount = 0;
    std::uint64_t rest = 0;

    auto operator<=>(const TextureKind&) const = default;
};

struct TextureKindGolden
{
    TextureKind   kind;
    std::uint64_t min, max;
};

struct Stream
{
    std::array<std::uint64_t, kCalls + 1> counts{};
    std::uint64_t                         hash  = 0;
    std::uint64_t                         calls = 0;
    std::uint64_t                         lists = 0;
    // Every event in order, to name the first one that differs.
    std::vector<Event> trace;
    // By ordinal: the description hash (odd for a resource) and the event
    // index of the first appearance.
    std::vector<std::uint64_t> descriptions, firstEvents;
    // Descriptor writes (view, cube, null cube, sampler, helper view) in arrival
    // order, each hashed with its position, its content and the list calls made
    // before it.
    std::array<std::uint64_t, 5> writeCounts{};
    std::uint64_t                writes    = 0;
    std::uint64_t                writeHash = 0;
    // 1 when the renderer's device takes the castable-format path, 0 when not,
    // -1 when no list was wrapped.
    int castable = -1;
    // Graphics pipelines created: their count, and the sum of a digest of each
    // one's full D3D12 description, so the order of creation does not matter.
    std::uint64_t pipelines    = 0;
    std::uint64_t pipelineHash = 0;
    // Textures, render targets and depth targets created: their count, and the
    // sum of a digest of each one's full creation description, so the order of
    // creation does not matter.
    std::uint64_t textures    = 0;
    std::uint64_t textureHash = 0;
    // Buffers created: their count, and the sum of a digest of each one's full
    // creation description, so the order of creation does not matter.
    std::uint64_t buffers    = 0;
    std::uint64_t bufferHash = 0;
    // Buffers created by distinct description.
    std::map<BufferKind, std::uint64_t> bufferKinds;
    // Textures created by distinct description.
    std::map<TextureKind, std::uint64_t> textureKinds;
};

enum class Mutation
{
    None,
    DropBarrier,
    SwapBarrier,
    SwapSubmission,
    SwapResources
};

std::uint64_t mix(std::uint64_t state, std::uint64_t word)
{
    for (int shift = 0; shift < 64; shift += 8)
    {
        state = (state ^ ((word >> shift) & 0xFF)) * 1099511628211ULL;
    }
    return state;
}

std::uint64_t identityOrdinal(ID3D12Object* object);
std::uint64_t placedOffset(ID3D12Resource* resource, std::uint64_t offset, std::map<std::uint64_t, std::uint64_t>& last);

struct Digest
{
    std::uint64_t value = 1469598103934665603ULL;
    // The list's last placed-footprint offset per buffer.
    std::map<std::uint64_t, std::uint64_t>* lastOffsets = nullptr;

    void add(std::uint64_t word)
    {
        value = mix(value, word);
    }

    void addFloat(float number)
    {
        std::uint32_t bits;
        std::memcpy(&bits, &number, sizeof(bits));
        add(bits);
    }

    void addObject(ID3D12Object* object)
    {
        add(object ? identityOrdinal(object) : ~0ULL);
    }

    void addRects(UINT count, const D3D12_RECT* rects)
    {
        add(count);
        for (UINT i = 0; rects && i < count; ++i)
        {
            add(std::uint32_t(rects[i].left));
            add(std::uint32_t(rects[i].top));
            add(std::uint32_t(rects[i].right));
            add(std::uint32_t(rects[i].bottom));
        }
    }

    void addLocation(const D3D12_TEXTURE_COPY_LOCATION* location)
    {
        if (!location)
        {
            add(~0ULL);
            return;
        }
        addObject(location->pResource);
        add(location->Type);
        if (location->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
        {
            add(location->SubresourceIndex);
            return;
        }
        const auto& footprint = location->PlacedFootprint;
        add(placedOffset(location->pResource, footprint.Offset, *lastOffsets));
        add(footprint.Footprint.Format);
        add(footprint.Footprint.Width);
        add(footprint.Footprint.Height);
        add(footprint.Footprint.Depth);
        add(footprint.Footprint.RowPitch);
    }
};

struct ListStream;

struct Session
{
    std::atomic<bool> active{ false };
    std::mutex        lock;
    // Lists live for the process: a wrapper keeps pointing at its stream.
    std::vector<std::unique_ptr<ListStream>> lists;
    Stream                                   stream;
    std::uint64_t                            generation  = 0;
    std::uint64_t                            nextOrdinal = 0;

    Mutation      mutation = Mutation::None;
    std::uint64_t mutateAt = 0, swapA = 0, swapB = 0, swapFrom = 0;
    std::uint64_t barriers = 0, submissions = 0;
    bool          hasPending = false, pendingForSubmission = false;
    Event         pending{};

    std::atomic<std::uint64_t> escapes{ 0 };

    // Each queue's last fence signal, and a signal that did not complete within
    // the wait because a fixture holds the queue. Guarded by queueLock, never
    // by lock, since a wait must not block other renderers' calls.
    struct Signal
    {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        std::uint64_t                       value = 0;
    };

    struct QueueSignals
    {
        Signal last, held;
    };

    std::mutex                                  queueLock;
    std::map<ID3D12CommandQueue*, QueueSignals> queues;

    // Every resource the capture sees stays referenced until it ends, so the
    // renderer's texture pools (which reuse only a texture nothing else holds)
    // always miss and each run takes the fresh-texture stream.
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> retained;

    void commit(Event event)
    {
        ++stream.counts[static_cast<std::size_t>(event.kind)];
        ++stream.calls;
        stream.trace.push_back(event);
        stream.hash = (stream.hash ^ event.digest) * 1099511628211ULL + stream.calls;
    }

    // Applies the observed-stream mutations, which never reach the real list.
    void emit(Event event)
    {
        const bool isBarrier = event.kind == Call::ResourceBarrier, isSubmission = event.kind == kSubmit;
        if (isBarrier || isSubmission)
        {
            const auto number = isBarrier ? barriers++ : submissions++;
            if (number == mutateAt)
            {
                if (isBarrier && mutation == Mutation::DropBarrier)
                {
                    return;
                }
                if ((isBarrier && mutation == Mutation::SwapBarrier) || (isSubmission && mutation == Mutation::SwapSubmission))
                {
                    hasPending           = true;
                    pendingForSubmission = isSubmission;
                    pending              = event;
                    return;
                }
            }
        }
        commit(event);
        if (hasPending && (!pendingForSubmission || isSubmission))
        {
            hasPending = false;
            commit(pending);
        }
    }
};

Session& session();

// The caller holds the session lock. Ordinals follow first appearance in the
// capture; the tag lives and dies with the object, so a reused address is new.
IdentityTag identityTag(ID3D12Object* object)
{
    auto&       state = session();
    IdentityTag tag{};
    UINT        size = sizeof(tag);
    if (SUCCEEDED(object->GetPrivateData(kIdentityGuid, &size, &tag)) && size == sizeof(tag) && tag.generation == state.generation)
    {
        return tag;
    }
    tag = { state.generation, state.nextOrdinal++ };
    object->SetPrivateData(kIdentityGuid, sizeof(tag), &tag);
    std::uint64_t                                description = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource>       resource;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&resource))))
    {
        state.retained.push_back(resource);
        const auto desc = resource->GetDesc();
        description     = mix(0, desc.Dimension);
        for (const std::uint64_t word : { desc.Width, std::uint64_t(desc.Height), std::uint64_t(desc.DepthOrArraySize), std::uint64_t(desc.MipLevels), std::uint64_t(desc.Format), std::uint64_t(desc.SampleDesc.Count), std::uint64_t(desc.Layout), std::uint64_t(desc.Flags) })
        {
            description = mix(description, word);
        }
        description |= 1;
    }
    else if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&heap))))
    {
        const auto desc = heap->GetDesc();
        description     = mix(mix(mix(0, desc.Type), desc.NumDescriptors), desc.Flags) & ~1ULL;
    }
    state.stream.descriptions.resize(tag.ordinal + 1);
    state.stream.firstEvents.resize(tag.ordinal + 1);
    state.stream.descriptions[tag.ordinal] = description;
    state.stream.firstEvents[tag.ordinal]  = state.stream.calls;
    return tag;
}

std::uint64_t identityOrdinal(ID3D12Object* object)
{
    auto&      state   = session();
    const auto tag     = identityTag(object);
    auto       ordinal = tag.ordinal;
    // A swap that begins at swapFrom exchanges two objects from then on.
    if (state.mutation == Mutation::SwapResources && state.stream.calls >= state.swapFrom)
    {
        ordinal = ordinal == state.swapA ? state.swapB : ordinal == state.swapB ? state.swapA
                                                                                : ordinal;
    }
    return mix(ordinal, state.stream.descriptions[tag.ordinal]);
}

// A footprint's offset in an upload buffer as the step from the previous copy
// out of that buffer in the same list. Suballocation bases follow pool and
// fence history and differ between runs; the spread within a list does not.
std::uint64_t placedOffset(ID3D12Resource* resource, std::uint64_t offset, std::map<std::uint64_t, std::uint64_t>& last)
{
    const auto tag    = identityTag(resource);
    const auto found  = last.find(tag.ordinal);
    const auto step   = found == last.end() ? 0 : offset - found->second;
    last[tag.ordinal] = offset;
    return step;
}

struct ListStream
{
    std::uint64_t                          index  = 0;
    std::uint32_t                          before = 0;
    std::uint64_t                          object = 0;
    std::map<std::uint64_t, std::uint64_t> lastOffsets;
    ID3D12DescriptorHeap*                  heaps[2]{};

    void Escaped()
    {
        session().escapes.fetch_add(1, std::memory_order_relaxed);
    }

    template <Call C, class... Args>
    void Note(CallTag<C>, const Args&... args)
    {
        auto& state = session();
        if (!state.active.load(std::memory_order_relaxed))
        {
            return;
        }
        std::scoped_lock guard(state.lock);
        Digest           digest;
        digest.lastOffsets = &lastOffsets;
        digest.add(static_cast<std::uint64_t>(C));
        digest.add(index);
        describe<C>(digest, std::forward_as_tuple(args...));
        state.emit({ C, digest.value, before, object });
        before = 0;
        object = 0;
    }

private:
    // A table's base handle names a heap among the lists's set heaps and a
    // descriptor index in it; both are run-stable.
    void addTable(Digest& d, UINT root, D3D12_GPU_DESCRIPTOR_HANDLE base)
    {
        d.add(root);
        for (auto* heap : heaps)
        {
            if (!heap)
            {
                continue;
            }
            const auto                           desc = heap->GetDesc();
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            heap->GetDevice(IID_PPV_ARGS(&device));
            const auto start = heap->GetGPUDescriptorHandleForHeapStart().ptr;
            const auto step  = device->GetDescriptorHandleIncrementSize(desc.Type);
            if (base.ptr >= start && base.ptr - start < std::uint64_t(desc.NumDescriptors) * step)
            {
                d.addObject(heap);
                d.add((base.ptr - start) / step);
                return;
            }
        }
        d.add(~0ULL);
    }

    template <Call C, class Tuple>
    void describe(Digest& d, const Tuple& a)
    {
        if constexpr (C == Call::Reset)
        {
            d.addObject(std::get<1>(a));
            heaps[0] = heaps[1] = nullptr;
            lastOffsets.clear();
        }
        else if constexpr (C == Call::DrawInstanced)
        {
            d.add(std::get<0>(a));
            d.add(std::get<1>(a));
            d.add(std::get<2>(a));
            d.add(std::get<3>(a));
        }
        else if constexpr (C == Call::DrawIndexedInstanced)
        {
            d.add(std::get<0>(a));
            d.add(std::get<1>(a));
            d.add(std::get<2>(a));
            d.add(std::uint32_t(std::get<3>(a)));
            d.add(std::get<4>(a));
        }
        else if constexpr (C == Call::Dispatch)
        {
            d.add(std::get<0>(a));
            d.add(std::get<1>(a));
            d.add(std::get<2>(a));
        }
        else if constexpr (C == Call::CopyBufferRegion)
        {
            // Offsets are suballocations that follow fence-driven reuse.
            d.addObject(std::get<0>(a));
            d.addObject(std::get<2>(a));
            d.add(std::get<4>(a));
        }
        else if constexpr (C == Call::CopyTextureRegion)
        {
            d.addLocation(std::get<0>(a));
            d.add(std::get<1>(a));
            d.add(std::get<2>(a));
            d.add(std::get<3>(a));
            d.addLocation(std::get<4>(a));
            if (const auto* box = std::get<5>(a))
            {
                d.add(box->left);
                d.add(box->top);
                d.add(box->front);
                d.add(box->right);
                d.add(box->bottom);
                d.add(box->back);
            }
            else
            {
                d.add(~0ULL);
            }
        }
        else if constexpr (C == Call::CopyResource)
        {
            d.addObject(std::get<0>(a));
            d.addObject(std::get<1>(a));
        }
        else if constexpr (C == Call::ResolveSubresource)
        {
            d.addObject(std::get<0>(a));
            d.add(std::get<1>(a));
            d.addObject(std::get<2>(a));
            d.add(std::get<3>(a));
            d.add(std::get<4>(a));
        }
        else if constexpr (C == Call::IASetPrimitiveTopology)
        {
            d.add(std::get<0>(a));
        }
        else if constexpr (C == Call::RSSetViewports)
        {
            d.add(std::get<0>(a));
            for (UINT i = 0; i < std::get<0>(a); ++i)
            {
                const auto& v = std::get<1>(a)[i];
                for (const float number : { v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth })
                {
                    d.addFloat(number);
                }
            }
        }
        else if constexpr (C == Call::RSSetScissorRects)
        {
            d.addRects(std::get<0>(a), std::get<1>(a));
        }
        else if constexpr (C == Call::OMSetBlendFactor)
        {
            for (int i = 0; i < 4; ++i)
            {
                d.addFloat(std::get<0>(a)[i]);
            }
        }
        else if constexpr (C == Call::OMSetStencilRef)
        {
            d.add(std::get<0>(a));
        }
        else if constexpr (C == Call::SetPipelineState)
        {
            d.addObject(std::get<0>(a));
        }
        else if constexpr (C == Call::SetComputeRootSignature || C == Call::SetGraphicsRootSignature)
        {
            d.addObject(std::get<0>(a));
        }
        else if constexpr (C == Call::ResourceBarrier)
        {
            d.add(std::get<0>(a));
            for (UINT i = 0; i < std::get<0>(a); ++i)
            {
                const auto& b = std::get<1>(a)[i];
                d.add(b.Type);
                d.add(b.Flags);
                if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
                {
                    d.addObject(b.Transition.pResource);
                    d.add(b.Transition.Subresource);
                    d.add(b.Transition.StateBefore);
                    if (!before)
                    {
                        before = b.Transition.StateBefore;
                        object = identityTag(b.Transition.pResource).ordinal;
                    }
                    d.add(b.Transition.StateAfter);
                }
                else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
                {
                    d.addObject(b.UAV.pResource);
                }
                else
                {
                    d.addObject(b.Aliasing.pResourceBefore);
                    d.addObject(b.Aliasing.pResourceAfter);
                }
            }
        }
        else if constexpr (C == Call::SetDescriptorHeaps)
        {
            d.add(std::get<0>(a));
            for (UINT i = 0; i < std::get<0>(a); ++i)
            {
                d.addObject(std::get<1>(a)[i]);
                if (i < 2)
                {
                    heaps[i] = std::get<1>(a)[i];
                }
            }
        }
        else if constexpr (C == Call::SetComputeRootDescriptorTable || C == Call::SetGraphicsRootDescriptorTable)
        {
            addTable(d, std::get<0>(a), std::get<1>(a));
        }
        else if constexpr (C == Call::SetComputeRootConstantBufferView || C == Call::SetGraphicsRootConstantBufferView || C == Call::SetComputeRootShaderResourceView ||
                           C == Call::SetGraphicsRootShaderResourceView || C == Call::SetComputeRootUnorderedAccessView || C == Call::SetGraphicsRootUnorderedAccessView)
        {
            d.add(std::get<0>(a));
        }
        else if constexpr (C == Call::SetComputeRoot32BitConstant || C == Call::SetGraphicsRoot32BitConstant)
        {
            d.add(std::get<0>(a));
            d.add(std::get<2>(a));
        }
        else if constexpr (C == Call::SetComputeRoot32BitConstants || C == Call::SetGraphicsRoot32BitConstants)
        {
            d.add(std::get<0>(a));
            d.add(std::get<1>(a));
            d.add(std::get<3>(a));
        }
        else if constexpr (C == Call::IASetIndexBuffer)
        {
            if (const auto* view = std::get<0>(a))
            {
                d.add(view->SizeInBytes);
                d.add(view->Format);
            }
        }
        else if constexpr (C == Call::IASetVertexBuffers)
        {
            d.add(std::get<0>(a));
            d.add(std::get<1>(a));
            for (UINT i = 0; i < std::get<1>(a); ++i)
            {
                d.add(std::get<2>(a)[i].SizeInBytes);
                d.add(std::get<2>(a)[i].StrideInBytes);
            }
        }
        else if constexpr (C == Call::OMSetRenderTargets)
        {
            d.add(std::get<0>(a));
            d.add(std::get<2>(a));
            d.add(std::get<3>(a) != nullptr);
        }
        else if constexpr (C == Call::ClearDepthStencilView)
        {
            d.add(std::get<1>(a));
            d.addFloat(std::get<2>(a));
            d.add(std::get<3>(a));
            d.addRects(std::get<4>(a), std::get<5>(a));
        }
        else if constexpr (C == Call::ClearRenderTargetView)
        {
            for (int i = 0; i < 4; ++i)
            {
                d.addFloat(std::get<1>(a)[i]);
            }
            d.addRects(std::get<2>(a), std::get<3>(a));
        }
        else if constexpr (C == Call::DiscardResource)
        {
            d.addObject(std::get<0>(a));
        }
        else if constexpr (C == Call::BeginQuery || C == Call::EndQuery)
        {
            d.addObject(std::get<0>(a));
            d.add(std::get<1>(a));
            d.add(std::get<2>(a));
        }
        else if constexpr (C == Call::ResolveQueryData)
        {
            d.addObject(std::get<0>(a));
            d.add(std::get<1>(a));
            d.add(std::get<2>(a));
            d.add(std::get<3>(a));
            d.addObject(std::get<4>(a));
        }
    }
};

Session& session()
{
    static Session value;
    return value;
}

using Wrapper = ForwardingCommandList<ListStream>;

// A list of this tap's wrapper type is recognised by its vtable, so a native
// list created before the hook was installed is never cast.
std::atomic<const void*> wrapperVtable{ nullptr };

const void* vtableOf(ID3D12GraphicsCommandList* list)
{
    return *reinterpret_cast<const void* const*>(list);
}

bool isWrapper(ID3D12GraphicsCommandList* list)
{
    const auto* vtable = wrapperVtable.load(std::memory_order_acquire);
    return vtable && vtableOf(list) == vtable;
}

ID3D12GraphicsCommandList* wrapList(void*, ID3D12GraphicsCommandList* real)
{
    auto& state = session();
    if (!state.active.load(std::memory_order_relaxed))
    {
        return nullptr;
    }
    std::scoped_lock guard(state.lock);
    if (state.stream.castable < 0)
    {
        // The device the renderer actually created, not the default adapter.
        Microsoft::WRL::ComPtr<ID3D12Device>   device;
        Microsoft::WRL::ComPtr<ID3D12Device10> casting;
        D3D12_FEATURE_DATA_D3D12_OPTIONS12     options12{};
        real->GetDevice(IID_PPV_ARGS(&device));
        state.stream.castable = device && SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12))) && options12.EnhancedBarriersSupported &&
                                options12.RelaxedFormatCastingSupported && SUCCEEDED(device.As(&casting));
    }
    state.lists.push_back(std::make_unique<ListStream>());
    state.lists.back()->index = state.lists.size() - 1;
    auto* wrapper             = new Wrapper(real, state.lists.back().get());
    wrapperVtable.store(vtableOf(wrapper), std::memory_order_release);
    return wrapper;
}

ID3D12CommandList* unwrapList(void*, ID3D12GraphicsCommandList* list)
{
    return isWrapper(list) ? static_cast<Wrapper*>(list)->Real() : list;
}

// Records the submission at its execute call.
void submittedList(void*, ID3D12GraphicsCommandList* list)
{
    auto& state = session();
    if (!state.active.load(std::memory_order_relaxed) || !isWrapper(list))
    {
        return;
    }
    std::scoped_lock guard(state.lock);
    Digest           digest;
    digest.add(static_cast<std::uint64_t>(kSubmit));
    digest.add(static_cast<Wrapper*>(list)->GetStats()->index);
    state.emit({ kSubmit, digest.value });
}

// Far above a fixture frame's GPU time; a fence still pending after it is held
// by the fixture.
constexpr DWORD kSignalWaitMs = 500;

// Waits for the queue's previous submission each time one is signaled. A GPU
// two submissions behind leaves a frame unretired when the next one is
// prepared, which then creates upload and readback buffers instead of reusing
// that frame's. A queue a fixture holds runs unwaited until the held value
// completes.
void signaledList(void*, ID3D12CommandQueue* queue, ID3D12Fence* fence, std::uint64_t value)
{
    auto& state = session();
    if (!state.active.load(std::memory_order_relaxed))
    {
        return;
    }
    Session::QueueSignals before;
    {
        std::scoped_lock guard(state.queueLock);
        auto&            signals = state.queues[queue];
        before                   = signals;
        signals.last             = { fence, value };
    }
    const auto complete = [](const Session::Signal& signal)
    {
        return !signal.fence || signal.fence->GetCompletedValue() >= signal.value;
    };
    if (!complete(before.held) || complete(before.last))
    {
        return;
    }
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event || FAILED(before.last.fence->SetEventOnCompletion(before.last.value, event)) || WaitForSingleObject(event, kSignalWaitMs) != WAIT_OBJECT_0)
    {
        std::scoped_lock guard(state.queueLock);
        state.queues[queue].held = before.last;
    }
    if (event)
    {
        CloseHandle(event);
    }
}

// Hashes a descriptor write by kind, position, content and the number of list
// calls made before it. The views and samplers are hashed by named field, the
// view's active union member by its dimension. A resource is described, not
// identified, so a swap of equal-description resources is not seen here and
// the ordinals the command-stream hash assigns are untouched.
void hashView(Digest& digest, const D3D12_SHADER_RESOURCE_VIEW_DESC& view)
{
    digest.add(view.Format);
    digest.add(view.ViewDimension);
    digest.add(view.Shader4ComponentMapping);
    switch (view.ViewDimension)
    {
        case D3D12_SRV_DIMENSION_TEXTURE2D:
            digest.add(view.Texture2D.MostDetailedMip);
            digest.add(view.Texture2D.MipLevels);
            digest.add(view.Texture2D.PlaneSlice);
            digest.addFloat(view.Texture2D.ResourceMinLODClamp);
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
            digest.add(view.Texture2DArray.MostDetailedMip);
            digest.add(view.Texture2DArray.MipLevels);
            digest.add(view.Texture2DArray.FirstArraySlice);
            digest.add(view.Texture2DArray.ArraySize);
            digest.add(view.Texture2DArray.PlaneSlice);
            digest.addFloat(view.Texture2DArray.ResourceMinLODClamp);
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE:
            digest.add(view.TextureCube.MostDetailedMip);
            digest.add(view.TextureCube.MipLevels);
            digest.addFloat(view.TextureCube.ResourceMinLODClamp);
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMS:
            break;
        default:
            digest.add(~0ULL);
            break;
    }
}

void hashSampler(Digest& digest, const D3D12_SAMPLER_DESC& sampler)
{
    digest.add(sampler.Filter);
    digest.add(sampler.AddressU);
    digest.add(sampler.AddressV);
    digest.add(sampler.AddressW);
    digest.addFloat(sampler.MipLODBias);
    digest.add(sampler.MaxAnisotropy);
    digest.add(sampler.ComparisonFunc);
    for (const float channel : sampler.BorderColor)
    {
        digest.addFloat(channel);
    }
    digest.addFloat(sampler.MinLOD);
    digest.addFloat(sampler.MaxLOD);
}

void descriptorWritten(void*, const rerevved::gpu::detail::NativeDescriptorWrite& write)
{
    auto& state = session();
    if (!state.active.load(std::memory_order_relaxed))
    {
        return;
    }
    std::scoped_lock guard(state.lock);
    Digest           digest;
    digest.add(static_cast<std::uint64_t>(write.kind));
    digest.add(write.index);
    digest.add(state.stream.calls);
    if (write.resource)
    {
        const auto desc = write.resource->GetDesc();
        for (const std::uint64_t word : { std::uint64_t(desc.Dimension), desc.Width, std::uint64_t(desc.Height), std::uint64_t(desc.DepthOrArraySize), std::uint64_t(desc.MipLevels), std::uint64_t(desc.Format), std::uint64_t(desc.SampleDesc.Count) })
        {
            digest.add(word);
        }
    }
    else
    {
        digest.add(~0ULL);
    }
    if (write.view)
    {
        hashView(digest, *write.view);
    }
    if (write.sampler)
    {
        hashSampler(digest, *write.sampler);
    }
    ++state.stream.writes;
    ++state.stream.writeCounts[static_cast<std::size_t>(write.kind)];
    state.stream.writeHash = (state.stream.writeHash ^ digest.value) * 1099511628211ULL + state.stream.writes;
}

void hashBytecode(Digest& digest, const D3D12_SHADER_BYTECODE& code)
{
    digest.add(code.BytecodeLength);
    const auto* bytes = static_cast<const std::uint8_t*>(code.pShaderBytecode);
    for (std::size_t i = 0; bytes && i < code.BytecodeLength; ++i)
    {
        digest.add(bytes[i]);
    }
}

// Every field of the description by name, so any field a pipeline is built
// with, set or left implicit, changes the digest. The root signature counts
// only as present or absent. Stream output and cached blobs are not covered;
// they are empty on these paths.
std::uint64_t hashPipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& pso, std::uint32_t textureCount)
{
    Digest digest;
    digest.add(textureCount);
    digest.add(pso.pRootSignature != nullptr);
    for (const auto* code : { &pso.VS, &pso.PS, &pso.DS, &pso.HS, &pso.GS })
    {
        hashBytecode(digest, *code);
    }
    digest.add(pso.StreamOutput.NumEntries);
    digest.add(pso.StreamOutput.NumStrides);
    digest.add(pso.StreamOutput.RasterizedStream);
    digest.add(pso.BlendState.AlphaToCoverageEnable);
    digest.add(pso.BlendState.IndependentBlendEnable);
    for (const auto& target : pso.BlendState.RenderTarget)
    {
        digest.add(target.BlendEnable);
        digest.add(target.LogicOpEnable);
        digest.add(target.SrcBlend);
        digest.add(target.DestBlend);
        digest.add(target.BlendOp);
        digest.add(target.SrcBlendAlpha);
        digest.add(target.DestBlendAlpha);
        digest.add(target.BlendOpAlpha);
        digest.add(target.LogicOp);
        digest.add(target.RenderTargetWriteMask);
    }
    digest.add(pso.SampleMask);
    const auto& raster = pso.RasterizerState;
    digest.add(raster.FillMode);
    digest.add(raster.CullMode);
    digest.add(raster.FrontCounterClockwise);
    digest.add(static_cast<std::uint32_t>(raster.DepthBias));
    digest.addFloat(raster.DepthBiasClamp);
    digest.addFloat(raster.SlopeScaledDepthBias);
    digest.add(raster.DepthClipEnable);
    digest.add(raster.MultisampleEnable);
    digest.add(raster.AntialiasedLineEnable);
    digest.add(raster.ForcedSampleCount);
    digest.add(raster.ConservativeRaster);
    const auto& depth = pso.DepthStencilState;
    digest.add(depth.DepthEnable);
    digest.add(depth.DepthWriteMask);
    digest.add(depth.DepthFunc);
    digest.add(depth.StencilEnable);
    digest.add(depth.StencilReadMask);
    digest.add(depth.StencilWriteMask);
    for (const auto* face : { &depth.FrontFace, &depth.BackFace })
    {
        digest.add(face->StencilFailOp);
        digest.add(face->StencilDepthFailOp);
        digest.add(face->StencilPassOp);
        digest.add(face->StencilFunc);
    }
    digest.add(pso.InputLayout.NumElements);
    for (UINT i = 0; pso.InputLayout.pInputElementDescs && i < pso.InputLayout.NumElements; ++i)
    {
        const auto& element = pso.InputLayout.pInputElementDescs[i];
        for (const char* name = element.SemanticName; name && *name; ++name)
        {
            digest.add(static_cast<std::uint8_t>(*name));
        }
        digest.add(element.SemanticIndex);
        digest.add(element.Format);
        digest.add(element.InputSlot);
        digest.add(element.AlignedByteOffset);
        digest.add(element.InputSlotClass);
        digest.add(element.InstanceDataStepRate);
    }
    digest.add(pso.IBStripCutValue);
    digest.add(pso.PrimitiveTopologyType);
    digest.add(pso.NumRenderTargets);
    for (const auto format : pso.RTVFormats)
    {
        digest.add(format);
    }
    digest.add(pso.DSVFormat);
    digest.add(pso.SampleDesc.Count);
    digest.add(pso.SampleDesc.Quality);
    digest.add(pso.NodeMask);
    digest.add(pso.CachedPSO.CachedBlobSizeInBytes);
    digest.add(pso.Flags);
    return digest.value;
}

void pipelineCreated(void*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, std::uint32_t textureCount)
{
    auto& state = session();
    if (!state.active.load(std::memory_order_relaxed))
    {
        return;
    }
    const auto       digest = hashPipeline(desc, textureCount);
    std::scoped_lock guard(state.lock);
    ++state.stream.pipelines;
    state.stream.pipelineHash += digest * 0x9E3779B97F4A7C15ULL;
}

// Every field of a texture creation by name, so any value a texture is made
// with, set or left implicit, changes the digest.
std::uint64_t hashTexture(const rerevved::gpu::detail::NativeTextureCreation& texture)
{
    Digest digest;
    for (const std::uint64_t word : { std::uint64_t(texture.dimension), texture.alignment, texture.width, std::uint64_t(texture.height), std::uint64_t(texture.depthOrArraySize), std::uint64_t(texture.mipLevels), std::uint64_t(texture.format), std::uint64_t(texture.sampleCount), std::uint64_t(texture.sampleQuality), std::uint64_t(texture.layout), std::uint64_t(texture.flags) })
    {
        digest.add(word);
    }
    for (const std::uint64_t word : { std::uint64_t(texture.heapType), std::uint64_t(texture.heapCpuPageProperty), std::uint64_t(texture.heapMemoryPoolPreference), std::uint64_t(texture.heapCreationNodeMask), std::uint64_t(texture.heapVisibleNodeMask), std::uint64_t(texture.heapFlags) })
    {
        digest.add(word);
    }
    digest.add(texture.initialState);
    digest.add(texture.initialLayout);
    digest.add(texture.enhanced);
    digest.add(texture.hasClearValue);
    digest.add(texture.clearFormat);
    for (const float channel : texture.clearColor)
    {
        digest.addFloat(channel);
    }
    digest.addFloat(texture.clearDepth);
    digest.add(texture.clearStencil);
    digest.add(texture.castableCount);
    for (const auto format : texture.castable)
    {
        digest.add(format);
    }
    return digest.value;
}

TextureKind textureKindOf(const rerevved::gpu::detail::NativeTextureCreation& texture)
{
    Digest rest;
    for (const std::uint64_t word : { std::uint64_t(texture.dimension), texture.alignment, std::uint64_t(texture.sampleQuality), std::uint64_t(texture.layout), std::uint64_t(texture.heapType), std::uint64_t(texture.heapCpuPageProperty), std::uint64_t(texture.heapMemoryPoolPreference), std::uint64_t(texture.heapCreationNodeMask), std::uint64_t(texture.heapVisibleNodeMask), std::uint64_t(texture.heapFlags), std::uint64_t(texture.enhanced), std::uint64_t(texture.hasClearValue), std::uint64_t(texture.clearFormat), std::uint64_t(texture.clearStencil) })
    {
        rest.add(word);
    }
    for (const float channel : texture.clearColor)
    {
        rest.addFloat(channel);
    }
    rest.addFloat(texture.clearDepth);
    for (const auto format : texture.castable)
    {
        rest.add(format);
    }
    return { texture.width, texture.height, texture.depthOrArraySize, texture.mipLevels, texture.format, texture.sampleCount, texture.flags, texture.initialState, texture.initialLayout, texture.castableCount, rest.value };
}

void textureCreated(void*, const rerevved::gpu::detail::NativeTextureCreation& texture)
{
    auto& state = session();
    if (!state.active.load(std::memory_order_relaxed))
    {
        return;
    }
    const auto       digest = hashTexture(texture);
    std::scoped_lock guard(state.lock);
    ++state.stream.textures;
    state.stream.textureHash += digest * 0x9E3779B97F4A7C15ULL;
    ++state.stream.textureKinds[textureKindOf(texture)];
}

// Every field of a buffer creation by name.
std::uint64_t hashBuffer(const rerevved::gpu::detail::NativeBufferCreation& buffer)
{
    Digest digest;
    for (const std::uint64_t word : { std::uint64_t(buffer.dimension), buffer.alignment, buffer.width, std::uint64_t(buffer.height), std::uint64_t(buffer.depthOrArraySize), std::uint64_t(buffer.mipLevels), std::uint64_t(buffer.format), std::uint64_t(buffer.sampleCount), std::uint64_t(buffer.sampleQuality), std::uint64_t(buffer.layout), std::uint64_t(buffer.flags) })
    {
        digest.add(word);
    }
    for (const std::uint64_t word : { std::uint64_t(buffer.heapType), std::uint64_t(buffer.heapCpuPageProperty), std::uint64_t(buffer.heapMemoryPoolPreference), std::uint64_t(buffer.heapCreationNodeMask), std::uint64_t(buffer.heapVisibleNodeMask), std::uint64_t(buffer.heapFlags) })
    {
        digest.add(word);
    }
    digest.add(buffer.initialState);
    return digest.value;
}

BufferKind bufferKindOf(const rerevved::gpu::detail::NativeBufferCreation& buffer)
{
    Digest rest;
    for (const std::uint64_t word : { std::uint64_t(buffer.dimension), buffer.alignment, std::uint64_t(buffer.height), std::uint64_t(buffer.depthOrArraySize), std::uint64_t(buffer.mipLevels), std::uint64_t(buffer.format), std::uint64_t(buffer.sampleCount), std::uint64_t(buffer.sampleQuality), std::uint64_t(buffer.layout), std::uint64_t(buffer.heapCpuPageProperty), std::uint64_t(buffer.heapMemoryPoolPreference), std::uint64_t(buffer.heapCreationNodeMask), std::uint64_t(buffer.heapVisibleNodeMask), std::uint64_t(buffer.heapFlags) })
    {
        rest.add(word);
    }
    return { buffer.width, buffer.heapType, buffer.initialState, buffer.flags, rest.value };
}

void bufferCreated(void*, const rerevved::gpu::detail::NativeBufferCreation& buffer)
{
    auto& state = session();
    if (!state.active.load(std::memory_order_relaxed))
    {
        return;
    }
    const auto       digest = hashBuffer(buffer);
    std::scoped_lock guard(state.lock);
    ++state.stream.buffers;
    state.stream.bufferHash += digest * 0x9E3779B97F4A7C15ULL;
    ++state.stream.bufferKinds[bufferKindOf(buffer)];
}

void installHook()
{
    // Static: renderers that wrapped a list keep a pointer to it.
    static const rerevved::gpu::detail::NativeCommandListHook hook{ wrapList, unwrapList, submittedList, descriptorWritten, pipelineCreated, textureCreated, bufferCreated, signaledList, nullptr };
    rerevved::gpu::detail::SetNativeCommandListHookForTesting(&hook);
}

// Renderer settings the fixtures depend on, at their defined defaults for the
// capture and restored after it.
#define COMMAND_STREAM_CVARS(X) X(native_vertex_residency, true) X(native_vertex_residency_exact, false) X(native_index_residency, true) X(native_forecast_at_admission, true) X(native_forecast_verify, false) X(native_rtv_write_cache, true) X(native_srv_table_reuse, true) X(native_texture_set_memo, false) X(native_skip_null_cube_srv, true) X(native_readback_pool, true) X(native_surface_texture_pool, true) X(native_skip_dead_draw_setup, true)

struct ScopedCvars
{
#define X(name, value) bool name##Saved = REXCVAR_GET(name);
    COMMAND_STREAM_CVARS(X)
#undef X

    ScopedCvars()
    {
#define X(name, value) REXCVAR_SET(name, value);
        COMMAND_STREAM_CVARS(X)
#undef X
    }

    ~ScopedCvars()
    {
#define X(name, value) REXCVAR_SET(name, name##Saved);
        COMMAND_STREAM_CVARS(X)
#undef X
    }
};

// Environment that adds fixture work or changes its path.
constexpr const char* kFixtureEnvironment[] = { "REREVVED_SOLID_ADAPTER_CAPTURE", "REREVVED_TEST_SURFACE_REGISTRY" };

struct ScopedEnvironment
{
    std::vector<std::pair<const char*, std::string>> saved;

    ScopedEnvironment()
    {
        for (const char* name : kFixtureEnvironment)
        {
            const auto size = GetEnvironmentVariableA(name, nullptr, 0);
            if (size > 0)
            {
                std::string value(size, '\0');
                value.resize(GetEnvironmentVariableA(name, value.data(), size));
                saved.emplace_back(name, std::move(value));
            }
            SetEnvironmentVariableA(name, nullptr);
        }
    }

    ~ScopedEnvironment()
    {
        for (const auto& [name, value] : saved)
        {
            SetEnvironmentVariableA(name, value.c_str());
        }
    }
};

Stream capture(const char* testName, Mutation mutation = Mutation::None, std::uint64_t mutateAt = 0, std::uint64_t swapA = 0, std::uint64_t swapB = 0, std::uint64_t swapFrom = 0)
{
    ScopedEnvironment environment;
    ScopedCvars       cvars;
    auto&             state = session();
    {
        std::scoped_lock guard(state.lock);
        ++state.generation;
        state.nextOrdinal = 0;
        state.stream      = {};
        state.mutation    = mutation;
        state.mutateAt    = mutateAt;
        state.swapA       = swapA;
        state.swapB       = swapB;
        state.swapFrom    = swapFrom;
        state.barriers = state.submissions = 0;
        state.hasPending                   = false;
        state.escapes                      = 0;
        state.retained.clear();
        // Lists of an earlier capture belong to renderers that are gone.
        state.lists.clear();
    }
    const Catch::TestCaseHandle* found = nullptr;
    for (const auto& handle : Catch::getRegistryHub().getTestCaseRegistry().getAllTests())
    {
        if (handle.getTestCaseInfo().name == testName)
        {
            found = &handle;
        }
    }
    REQUIRE(found != nullptr);
    installHook();
    state.active = true;
    // Wrapping and the hook end with the capture; later cases run on native
    // lists with no callbacks.
    const auto finish = [&]
    {
        state.active = false;
        rerevved::gpu::detail::SetNativeCommandListHookForTesting(nullptr);
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> released;
        {
            std::scoped_lock guard(state.lock);
            released.swap(state.retained);
        }
        std::scoped_lock guard(state.queueLock);
        state.queues.clear();
    };
    try
    {
        found->invoke();
    }
    catch (...)
    {
        finish();
        throw;
    }
    finish();
    std::scoped_lock guard(state.lock);
    state.mutation = Mutation::None;
    Stream result  = state.stream;
    result.lists   = state.lists.size();
    REQUIRE(state.escapes == 0);
    return result;
}

// Whether a D3D12 device exists and the cases are enabled. Castable-format
// support, which changes the stream, is read from the renderer's own device
// during the capture.
bool deviceSupported(std::string& why)
{
    char enabled[8]{};
    if (GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) != 1 || enabled[0] != '1')
    {
        why = "Set REREVVED_TEST_NATIVE_D3D12=1 to run the command-stream checks";
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
    {
        why = "No D3D12 device; the command-stream goldens were not checked";
        return false;
    }
    return true;
}

using Counts = std::vector<std::pair<Call, std::uint64_t>>;

struct Golden
{
    std::uint64_t calls;
    std::uint64_t lists;
    std::uint64_t hash;
    Counts        counts;
    // False when the hash is not pinned because the fixture's order varies.
    bool hashed = true;
    // REREVVED_DEVELOPER of the build the golden was recorded in; the MRT
    // fixture records an extra frame in a developer build.
    int developer = 1;
    // The descriptor writes of the run: count per kind (view, cube, null cube,
    // sampler) and their hash.
    std::array<std::uint64_t, 5> writeCounts{};
    std::uint64_t                writeHash = 0;
    // The graphics pipelines created: count and description digest.
    std::uint64_t pipelines    = 0;
    std::uint64_t pipelineHash = 0;
    // The textures created: count and description digest.
    std::uint64_t textures    = 0;
    std::uint64_t textureHash = 0;
    // The buffers created: count and description digest.
    std::uint64_t buffers    = 0;
    std::uint64_t bufferHash = 0;
    // When not empty, replaces the count and digest above for a fixture whose
    // pool reuse varies: exactly these distinct descriptions, each created a
    // number of times within its bounds.
    std::vector<BufferKindGolden> bufferKinds;
    // Likewise for the textures created.
    std::vector<TextureKindGolden> textureKinds;
};

// The run created exactly the distinct descriptions of kinds, each within its
// bounds.
bool bufferKindsWithin(const Stream& run, const std::vector<BufferKindGolden>& kinds)
{
    if (run.bufferKinds.size() != kinds.size())
        return false;
    return std::ranges::all_of(kinds, [&](const BufferKindGolden& row)
                               {
                                   const auto found = run.bufferKinds.find(row.kind);
                                   return found != run.bufferKinds.end() && found->second >= row.min && found->second <= row.max;
                               });
}

bool textureKindsWithin(const Stream& run, const std::vector<TextureKindGolden>& kinds)
{
    if (run.textureKinds.size() != kinds.size())
        return false;
    return std::ranges::all_of(kinds, [&](const TextureKindGolden& row)
                               {
                                   const auto found = run.textureKinds.find(row.kind);
                                   return found != run.textureKinds.end() && found->second >= row.min && found->second <= row.max;
                               });
}

Counts nonzero(const Stream& stream)
{
    Counts result;
    for (std::size_t i = 0; i <= kCalls; ++i)
    {
        if (stream.counts[i])
        {
            result.emplace_back(static_cast<Call>(i), stream.counts[i]);
        }
    }
    return result;
}

// The distinct buffer descriptions with their creation counts, as golden rows.
// The distinct texture descriptions with their creation counts, as golden rows.
std::string describeTextureKinds(const Stream& stream)
{
    std::string text = " textureKinds={";
    for (const auto& [kind, count] : stream.textureKinds)
        text += std::format(" {{ {{ {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, 0x{:016X}ULL }}, {} }},", kind.width, kind.height, kind.arraySize, kind.mipLevels, kind.format, kind.sampleCount, kind.flags, kind.initialState, kind.initialLayout, kind.castableCount, kind.rest, count);
    return text + " }";
}

std::string describeBufferKinds(const Stream& stream)
{
    std::string text = " bufferKinds={";
    for (const auto& [kind, count] : stream.bufferKinds)
        text += std::format(" {{ {{ {}, {}, {}, {}, 0x{:016X}ULL }}, {} }},", kind.width, kind.heapType, kind.initialState, kind.flags, kind.rest, count);
    return text + " }";
}

std::string describe(const Stream& stream)
{
    std::string text = std::format("calls={} lists={} hash=0x{:016X} counts={{", stream.calls, stream.lists, stream.hash);
    for (const auto& [kind, count] : nonzero(stream))
    {
        text += std::format(" {{Call::{}, {}}},", kindName(kind), count);
    }
    return text + std::format(" }} writes=[{}, {}, {}, {}, {}] writeHash=0x{:016X}", stream.writeCounts[0], stream.writeCounts[1], stream.writeCounts[2], stream.writeCounts[3], stream.writeCounts[4], stream.writeHash) +
           std::format(" pipelines={} pipelineHash=0x{:016X}", stream.pipelines, stream.pipelineHash) +
           std::format(" textures={} textureHash=0x{:016X}", stream.textures, stream.textureHash) +
           std::format(" buffers={} bufferHash=0x{:016X}", stream.buffers, stream.bufferHash) + describeBufferKinds(stream) + describeTextureKinds(stream);
}

// Call goldens recorded with the hook and nothing else changed in the executor,
// in a REREVVED_DEVELOPER=1 build. The capture holds every resource it sees,
// so the renderer's texture pools always miss and each run takes the
// fresh-texture stream.
// Frame assembler: some resource identities in barriers and copies still vary
// between runs, so only its counts are pinned.
// clang-format off
const Golden kDepthOnly{ 200, 3, 0x23ECC2B82C4237F2ULL, {
    { Call::Close, 5 }, { Call::Reset, 5 }, { Call::DrawInstanced, 5 },
    { Call::DrawIndexedInstanced, 6 }, { Call::CopyTextureRegion, 5 }, { Call::IASetPrimitiveTopology, 10 },
    { Call::RSSetViewports, 10 }, { Call::RSSetScissorRects, 10 }, { Call::OMSetStencilRef, 5 },
    { Call::SetPipelineState, 11 }, { Call::ResourceBarrier, 25 }, { Call::SetDescriptorHeaps, 5 },
    { Call::SetGraphicsRootSignature, 10 }, { Call::SetGraphicsRootDescriptorTable, 5 }, { Call::SetGraphicsRootConstantBufferView, 20 },
    { Call::IASetIndexBuffer, 6 }, { Call::IASetVertexBuffers, 6 }, { Call::OMSetRenderTargets, 11 },
    { Call::ClearDepthStencilView, 10 }, { Call::ClearRenderTargetView, 25 }, { kSubmit, 5 },
}, true, 1, { 0, 0, 0, 0, 5 }, 0xE4DC74CF9760B227ULL, 11, 0x3FE13180CF29B38AULL, 10, 0x69D2BE4412789663ULL, 11, 0x08E353FB6083ECF0ULL };
const Golden kMrt{ 3787, 3, 0xDF4A09698C57A742ULL, {
    { Call::Close, 95 }, { Call::Reset, 95 }, { Call::DrawInstanced, 105 },
    { Call::DrawIndexedInstanced, 79 }, { Call::CopyTextureRegion, 114 }, { Call::IASetPrimitiveTopology, 181 },
    { Call::RSSetViewports, 182 }, { Call::RSSetScissorRects, 182 }, { Call::OMSetStencilRef, 79 },
    { Call::SetPipelineState, 183 }, { Call::ResourceBarrier, 612 }, { Call::SetDescriptorHeaps, 95 },
    { Call::SetGraphicsRootSignature, 182 }, { Call::SetGraphicsRootDescriptorTable, 136 }, { Call::SetGraphicsRootConstantBufferView, 342 },
    { Call::IASetIndexBuffer, 79 }, { Call::IASetVertexBuffers, 79 }, { Call::OMSetRenderTargets, 183 },
    { Call::ClearDepthStencilView, 136 }, { Call::ClearRenderTargetView, 553 }, { kSubmit, 95 },
}, true, 1, { 16, 0, 12, 5, 200 }, 0xED794BA04C906E0FULL, 65, 0x14F160D5A3C7DF26ULL, 149, 0xA2F50DA7ED54A0AEULL, 24, 0x2AC032EB07C35679ULL };
// Buffers: the fixture's distinct descriptions are exact and every count is
// exact except two that follow pool reuse. Readback buffers of 4 bytes come
// back from their last holder on any thread, and 64 KiB upload buffers are
// reused once the GPU's fence passes their lease, so a creation or a hit
// depends on timing. The bounds are the range of 64 captures.
// Textures: likewise 22 exact descriptions with exact counts, except the
// 1024x1024 RGBA8 render targets, which come back from the attachment pool
// once their last holder's fence passes, so a creation or a hit depends on
// timing. Its bounds are the range of 64 captures, which the 436 or 432 totals
// of those captures agree with.
const Golden kFrameAssembler{ 4863, 72, 0xAE5CB7D3D9563449ULL, {
    { Call::Close, 135 }, { Call::Reset, 135 }, { Call::DrawInstanced, 184 },
    { Call::DrawIndexedInstanced, 62 }, { Call::CopyTextureRegion, 199 }, { Call::IASetPrimitiveTopology, 179 },
    { Call::RSSetViewports, 199 }, { Call::RSSetScissorRects, 214 }, { Call::OMSetStencilRef, 47 },
    { Call::SetPipelineState, 228 }, { Call::ResourceBarrier, 1006 }, { Call::SetDescriptorHeaps, 135 },
    { Call::SetGraphicsRootSignature, 199 }, { Call::SetGraphicsRootDescriptorTable, 275 }, { Call::SetGraphicsRootConstantBufferView, 325 },
    { Call::IASetIndexBuffer, 62 }, { Call::IASetVertexBuffers, 62 }, { Call::OMSetRenderTargets, 230 },
    { Call::ClearDepthStencilView, 138 }, { Call::ClearRenderTargetView, 714 }, { kSubmit, 135 },
}, false, 1, { 50, 0, 50, 26, 241 }, 0x13263585BB0251F8ULL, 339, 0x354DC86813C6C90FULL, 436, 0x15FAF584A1E1174FULL, 0, 0, { { { 4, 3, 1024, 0, 0x2DF1F38264005E23ULL }, 6, 7 }, { { 256, 2, 2755, 0, 0x2DF1F38264005E23ULL }, 36, 36 }, { { 1024, 2, 2755, 0, 0x2DF1F38264005E23ULL }, 14, 14 }, { { 16384, 3, 1024, 0, 0x2DF1F38264005E23ULL }, 4, 4 }, { { 65536, 2, 2755, 0, 0x2DF1F38264005E23ULL }, 93, 94 }, { { 1048576, 2, 2755, 0, 0x2DF1F38264005E23ULL }, 2, 2 }, { { 1290112, 3, 1024, 0, 0x2DF1F38264005E23ULL }, 26, 26 }, { { 1290240, 3, 1024, 0, 0x2DF1F38264005E23ULL }, 14, 14 }, { { 1843200, 3, 1024, 0, 0x2DF1F38264005E23ULL }, 12, 12 }, { { 4194304, 1, 0, 0, 0x2DF1F38264005E23ULL }, 100, 100 }, { { 4194304, 2, 2755, 0, 0x2DF1F38264005E23ULL }, 4, 4 }, { { 4194304, 3, 1024, 0, 0x2DF1F38264005E23ULL }, 23, 23 }, { { 5242880, 2, 2755, 0, 0x2DF1F38264005E23ULL }, 2, 2 }, { { 11059200, 3, 1024, 0, 0x2DF1F38264005E23ULL }, 14, 14 }, { { 16777216, 1, 0, 0, 0x2DF1F38264005E23ULL }, 100, 100 } }, { { { 1, 1, 1, 1, 42, 1, 1, 0, 0, 4, 0xBDC8AA377E863B8CULL }, 12, 12 }, { { 1024, 1024, 1, 1, 24, 1, 1, 4, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 4, 4 }, { { 1024, 1024, 1, 1, 28, 1, 0, 1024, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 2, 2 }, { { 1024, 1024, 1, 1, 28, 1, 1, 4, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 95, 99 }, { { 1024, 1024, 1, 1, 42, 1, 1, 0, 0, 4, 0xBDC8AA377E863B8CULL }, 2, 2 }, { { 1280, 720, 1, 1, 24, 1, 1, 4, 4294967295, 0, 0xECB33DB9B3450CF8ULL }, 14, 14 }, { { 1280, 720, 1, 1, 24, 4, 1, 4, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 8, 8 }, { { 1280, 720, 1, 1, 28, 1, 0, 1024, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 2, 2 }, { { 1280, 720, 1, 1, 28, 1, 1, 4, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 76, 76 }, { { 1280, 720, 1, 1, 28, 1, 1, 4, 4294967295, 0, 0xC7E0F7CEBF6A8981ULL }, 14, 14 }, { { 1280, 720, 1, 1, 28, 4, 1, 4, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 96, 96 }, { { 1280, 720, 1, 1, 41, 1, 1, 4, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 2, 2 }, { { 1280, 720, 1, 1, 42, 1, 0, 0, 0, 4, 0xBDC8AA377E863B8CULL }, 6, 6 }, { { 1280, 720, 1, 1, 44, 4, 2, 16, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 8, 8 }, { { 1280, 720, 1, 11, 41, 1, 0, 1024, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 2, 2 }, { { 416, 720, 1, 1, 42, 1, 1, 0, 0, 4, 0xBDC8AA377E863B8CULL }, 36, 36 }, { { 448, 720, 1, 1, 42, 1, 1, 0, 0, 4, 0xBDC8AA377E863B8CULL }, 18, 18 }, { { 64, 64, 1, 1, 28, 1, 0, 1024, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 1, 1 }, { { 64, 64, 1, 1, 34, 1, 0, 1024, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 2, 2 }, { { 64, 64, 1, 1, 37, 1, 1, 4, 4294967295, 0, 0x49B8442C86AB3FE1ULL }, 16, 16 }, { { 64, 64, 1, 1, 42, 1, 1, 0, 0, 4, 0xBDC8AA377E863B8CULL }, 4, 4 }, { { 640, 720, 1, 1, 42, 1, 1, 0, 0, 4, 0xBDC8AA377E863B8CULL }, 12, 12 } } };
const Golden kCorpusControls{ 624, 3, 0xAB4E764EA3D5CD9BULL, {
    { Call::Close, 16 }, { Call::Reset, 16 }, { Call::DrawInstanced, 16 },
    { Call::DrawIndexedInstanced, 16 }, { Call::CopyTextureRegion, 16 }, { Call::IASetPrimitiveTopology, 32 },
    { Call::RSSetViewports, 32 }, { Call::RSSetScissorRects, 32 }, { Call::OMSetStencilRef, 16 },
    { Call::SetPipelineState, 32 }, { Call::ResourceBarrier, 80 }, { Call::SetDescriptorHeaps, 16 },
    { Call::SetGraphicsRootSignature, 32 }, { Call::SetGraphicsRootDescriptorTable, 16 }, { Call::SetGraphicsRootConstantBufferView, 64 },
    { Call::IASetIndexBuffer, 16 }, { Call::IASetVertexBuffers, 16 }, { Call::OMSetRenderTargets, 32 },
    { Call::ClearDepthStencilView, 32 }, { Call::ClearRenderTargetView, 80 }, { kSubmit, 16 },
}, true, 1, { 0, 0, 0, 0, 16 }, 0x9678DD2A522077A1ULL, 9, 0x24B345BF9D7E9BC6ULL, 21, 0xC6E514865C21BB76ULL, 11, 0x08E353FB6083ECF0ULL };
// clang-format on

// Each run must match the golden, so the fixture is deterministic.
void check(const char* name, const char* testName, const Golden& golden)
{
    std::string why;
    if (!deviceSupported(why))
    {
        SKIP(why);
    }
    if (golden.developer != REREVVED_DEVELOPER)
    {
        SKIP("No command-stream golden was recorded for this REREVVED_DEVELOPER setting");
    }
    const auto matches = [&](const Stream& run)
    {
        return run.calls == golden.calls && run.lists == golden.lists && (!golden.hashed || run.hash == golden.hash) && nonzero(run) == golden.counts &&
               run.writeCounts == golden.writeCounts && run.writeHash == golden.writeHash && run.pipelines == golden.pipelines && run.pipelineHash == golden.pipelineHash &&
               (golden.textureKinds.empty() ? run.textures == golden.textures && run.textureHash == golden.textureHash : textureKindsWithin(run, golden.textureKinds)) &&
               (golden.bufferKinds.empty() ? run.buffers == golden.buffers && run.bufferHash == golden.bufferHash : bufferKindsWithin(run, golden.bufferKinds));
    };
    const auto first = capture(testName);
    if (first.castable == 0)
    {
        SKIP("The renderer's device lacks castable guest-word formats, which the command-stream goldens assume");
    }
    const auto second = capture(testName);
    std::cout << name << " " << describe(first) << '\n'
              << name << " second " << describe(second) << '\n';
    UNSCOPED_INFO(name + std::string(" run 1: ") + describe(first));
    UNSCOPED_INFO(name + std::string(" run 2: ") + describe(second));
    REQUIRE(first.calls > 0);
    if (first.hash != second.hash)
    {
        const auto limit = std::min(first.trace.size(), second.trace.size());
        for (std::size_t i = 0; i < limit; ++i)
        {
            if (first.trace[i].digest != second.trace[i].digest || first.trace[i].kind != second.trace[i].kind)
            {
                std::cout << "first differing event " << i << " of " << limit << ": " << kindName(first.trace[i].kind) << " | " << kindName(second.trace[i].kind) << '\n';
                for (std::size_t j = i > 4 ? i - 4 : 0; j < std::min(limit, i + 4); ++j)
                {
                    std::cout << "  " << j << " " << kindName(first.trace[j].kind) << " | " << kindName(second.trace[j].kind) << '\n';
                    std::cout << "    before " << first.trace[j].before << " | " << second.trace[j].before << " objects " << first.trace[j].object << " | " << second.trace[j].object << '\n';
                }
                break;
            }
        }
    }
    REQUIRE(matches(first));
    REQUIRE(matches(second));
}

} // namespace

TEST_CASE("native_command_stream_depth_only", "[ctest][native-command-stream][native_gpu][timeout-120]")
{
    check("depth_only", "native_depth_only_frame_d3d12", kDepthOnly);
}

TEST_CASE("native_command_stream_mrt", "[ctest][native-command-stream][native_gpu][timeout-120]")
{
    check("mrt", "native_render_frame_mrt_d3d12", kMrt);
}

TEST_CASE("native_command_stream_frame_assembler", "[ctest][native-command-stream][native_gpu][timeout-120]")
{
    check("frame_assembler", "native_frame_assembler_d3d12", kFrameAssembler);
}

TEST_CASE("native_command_stream_corpus_controls", "[ctest][native-command-stream][native_gpu][timeout-120]")
{
    check("corpus_controls", "native_corpus_controls_d3d12", kCorpusControls);
}

// Each mutation changes only the observed stream, never the real list. A
// barrier dropped or moved, two same-description resources swapped in the
// bindings, and two submissions reordered must each change the hash.
TEST_CASE("native_command_stream_detects_changes", "[ctest][native-command-stream][native_gpu][timeout-120]")
{
    std::string why;
    if (!deviceSupported(why))
    {
        SKIP(why);
    }
    const char* test    = "native_depth_only_frame_d3d12";
    const auto  base    = capture(test);
    const auto  again   = capture(test);
    const auto  barrier = static_cast<std::size_t>(Call::ResourceBarrier);
    UNSCOPED_INFO("baseline " + describe(base));
    REQUIRE(base.counts[barrier] > 3);
    REQUIRE(base.counts[static_cast<std::size_t>(kSubmit)] > 1);
    REQUIRE(base.hash == again.hash);

    const auto dropped = capture(test, Mutation::DropBarrier, 3);
    UNSCOPED_INFO("dropped " + describe(dropped));
    REQUIRE(dropped.counts[barrier] + 1 == base.counts[barrier]);
    REQUIRE(dropped.hash != base.hash);

    const auto swapped = capture(test, Mutation::SwapBarrier, 3);
    UNSCOPED_INFO("swapped " + describe(swapped));
    REQUIRE(swapped.counts == base.counts);
    REQUIRE(swapped.hash != base.hash);

    const auto reordered = capture(test, Mutation::SwapSubmission, 0);
    UNSCOPED_INFO("reordered submission " + describe(reordered));
    REQUIRE(reordered.counts == base.counts);
    REQUIRE(reordered.hash != base.hash);

    // Two resources with one description exchanged from the later one's first
    // appearance onward. Exchanging them from the start would renumber to the
    // same stream and could not be seen, so only a mid-capture swap is checked.
    std::uint64_t first = 0, second = 0;
    bool          pair = false;
    for (std::uint64_t a = 0; a < base.descriptions.size() && !pair; ++a)
    {
        for (std::uint64_t b = a + 1; b < base.descriptions.size() && !pair; ++b)
        {
            if ((base.descriptions[a] & 1) && base.descriptions[a] == base.descriptions[b])
            {
                first  = a;
                second = b;
                pair   = true;
            }
        }
    }
    REQUIRE(pair);
    const auto exchanged = capture(test, Mutation::SwapResources, 0, first, second, base.firstEvents[second]);
    UNSCOPED_INFO("exchanged resources " + describe(exchanged));
    REQUIRE(exchanged.counts == base.counts);
    REQUIRE(exchanged.hash != base.hash);
}
