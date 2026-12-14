#pragma once

#include "native_render_frame.h"

#include <array>
#include <cstdint>

namespace rerevved::gpu
{

inline constexpr std::uint32_t kNativeRecordNone = ~0U;

struct NativeRecordViewport
{
    float TopLeftX = 0.0F, TopLeftY = 0.0F, Width = 0.0F, Height = 0.0F, MinDepth = 0.0F, MaxDepth = 0.0F;
};

struct NativeRecordRect
{
    std::int32_t left = 0, top = 0, right = 0, bottom = 0;
};

// A byte range of an upload buffer. Buffer zero is the frame's upload arena;
// another id names a buffer the backend resolves (a resident vertex chunk). The
// raw D3D12 recorder addresses by GPU address and ignores the id.
struct NativeUploadRef
{
    std::uint64_t offset = 0, size = 0;
    std::uint32_t buffer = 0;
};

struct NativeDrawPlan
{
    bool                           indexed        = true;
    bool                           depth          = false;
    std::uint32_t                  textureCount   = 0;
    std::uint32_t                  tableId        = kNativeRecordNone;
    std::uint32_t                  samplerTableId = kNativeRecordNone;
    std::uint32_t                  rawPipeline    = kNativeRecordNone;
    std::uint32_t                  plumePipeline  = kNativeRecordNone;
    std::uint32_t                  target         = 0;
    NativeRecordViewport           viewport{};
    NativeRecordRect               scissor{};
    std::uint32_t                  stencilRef   = 0;
    std::uint32_t                  vertexStride = 0, indexCount = 0;
    NativeUploadRef                vertex, index;
    std::array<NativeUploadRef, 3> cbv;
};

template <class T>
struct NativeTracked
{
    T    value{};
    bool valid = false;

    bool Set(const T& next, bool dedupe)
    {
        const bool skip = dedupe && valid && value == next;
        value           = next;
        valid           = true;
        return !skip;
    }

    void Reset()
    {
        valid = false;
    }
};

struct NativeTargetKey
{
    std::uint32_t target                                   = 0;
    bool          depth                                    = false;
    bool          operator==(const NativeTargetKey&) const = default;
};

struct NativeVertexKey
{
    std::uint64_t offset = 0, size = 0, stride = 0;
    std::uint32_t buffer                                   = 0;
    bool          operator==(const NativeVertexKey&) const = default;
};

struct NativeConstantKey
{
    std::uint64_t offset                                     = 0;
    std::uint32_t buffer                                     = 0;
    bool          operator==(const NativeConstantKey&) const = default;
};

struct NativeTableKey
{
    std::uint32_t table = 0, samplers = 0;
    bool          operator==(const NativeTableKey&) const = default;
};

struct NativeViewKey
{
    std::array<float, 6> viewport{};
    bool                 operator==(const NativeViewKey&) const = default;
};

struct NativeRectKey
{
    std::array<std::int32_t, 4> rect{};
    bool                        operator==(const NativeRectKey&) const = default;
};

enum class NativeBindKind : std::uint32_t
{
    Viewport,
    Scissor,
    RootSignature,
    Pipeline,
    RenderTargets,
    StencilRef,
    Topology,
    VertexBuffer,
    IndexBuffer,
    CbvVertex,
    CbvPixel,
    CbvShared,
    TextureTable,
    SamplerTable,
    Count
};

using NativeBindSkips = std::array<std::uint64_t, static_cast<std::size_t>(NativeBindKind::Count)>;

struct NativeRecorderDrawState
{
    NativeTracked<NativeViewKey>                    viewport;
    NativeTracked<NativeRectKey>                    scissor;
    NativeTracked<std::uint32_t>                    layout, pipeline, stencil;
    NativeTracked<NativeTargetKey>                  target;
    bool                                            topology = false;
    NativeTracked<NativeVertexKey>                  vertex, index;
    std::array<NativeTracked<NativeConstantKey>, 3> cbv;
    NativeTracked<NativeTableKey>                   tables;

    void Reset()
    {
        *this = NativeRecorderDrawState{};
    }

    void InvalidateRootArguments()
    {
        for (auto& slot : cbv)
            slot.Reset();
        tables.Reset();
    }
};

class NativeDrawRecorder
{
public:
    virtual ~NativeDrawRecorder()                                                        = default;
    virtual void          BindTarget(std::uint32_t target, bool depth)                   = 0;
    virtual void          SetViewport(const NativeRecordViewport& viewport)              = 0;
    virtual void          SetScissor(const NativeRecordRect& scissor)                    = 0;
    virtual void          SetLayout(std::uint32_t textureCount)                          = 0;
    virtual std::uint32_t PipelineOf(const NativeDrawPlan& draw) const                   = 0;
    virtual void          SetPipeline(const NativeDrawPlan& draw)                        = 0;
    virtual void          SetStencil(std::uint32_t reference)                            = 0;
    virtual void          SetTopology()                                                  = 0;
    virtual void          SetVertex(const NativeDrawPlan& draw)                          = 0;
    virtual void          SetIndex(const NativeDrawPlan& draw)                           = 0;
    virtual void          SetConstants(std::uint32_t slot, const NativeUploadRef& where) = 0;
    virtual void          SetTables(const NativeDrawPlan& draw)                          = 0;
    virtual void          Draw(const NativeDrawPlan& draw)                               = 0;
};

class NativeFrameRecorder : public NativeDrawRecorder
{
public:
    virtual void Begin()                                                                = 0;
    virtual void End()                                                                  = 0;
    virtual void Transition(std::uint32_t target, bool write, bool depth)               = 0;
    virtual void Clear(std::uint32_t target, const NativeRenderFramePass::Clear& clear) = 0;
};

} // namespace rerevved::gpu
