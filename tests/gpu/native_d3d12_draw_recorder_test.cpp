// The raw D3D12 draw recorder over a logging list: which binds a draw makes
// when the list already holds the tracked state, and what makes it set the
// state again.

#include "gpu/d3d12/native_d3d12_draw_recorder.h"

#include <Windows.h>
#include <d3d12.h>

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <format>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace rerevved::gpu;

// The methods of ID3D12GraphicsCommandList the recorder calls, logged.
struct LogList
{
    std::vector<std::string> log;

    void OMSetRenderTargets(UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
    {
        log.push_back(std::format("OMSetRenderTargets {} {}", count, depth ? depth->ptr : 0));
    }

    void RSSetViewports(UINT, const D3D12_VIEWPORT* viewport)
    {
        log.push_back(std::format("RSSetViewports {}x{}", viewport->Width, viewport->Height));
    }

    void RSSetScissorRects(UINT, const D3D12_RECT* rect)
    {
        log.push_back(std::format("RSSetScissorRects {} {}", rect->right, rect->bottom));
    }

    void SetGraphicsRootSignature(ID3D12RootSignature* signature)
    {
        log.push_back(std::format("SetGraphicsRootSignature {}", reinterpret_cast<std::uintptr_t>(signature)));
    }

    void SetPipelineState(ID3D12PipelineState* pipeline)
    {
        log.push_back(std::format("SetPipelineState {}", reinterpret_cast<std::uintptr_t>(pipeline)));
    }

    void OMSetStencilRef(UINT reference)
    {
        log.push_back(std::format("OMSetStencilRef {}", reference));
    }

    void IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY)
    {
        log.emplace_back("IASetPrimitiveTopology");
    }

    void IASetVertexBuffers(UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW* view)
    {
        log.push_back(std::format("IASetVertexBuffers {} {} {}", view->BufferLocation, view->SizeInBytes, view->StrideInBytes));
    }

    void IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW* view)
    {
        log.push_back(std::format("IASetIndexBuffer {} {}", view->BufferLocation, view->SizeInBytes));
    }

    void SetGraphicsRootConstantBufferView(UINT index, D3D12_GPU_VIRTUAL_ADDRESS address)
    {
        log.push_back(std::format("SetGraphicsRootConstantBufferView {} {}", index, address));
    }

    void SetGraphicsRootDescriptorTable(UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle)
    {
        log.push_back(std::format("SetGraphicsRootDescriptorTable {} {}", index, handle.ptr));
    }

    void DrawIndexedInstanced(UINT count, UINT, UINT, INT, UINT)
    {
        log.push_back(std::format("DrawIndexedInstanced {}", count));
    }

    void DrawInstanced(UINT count, UINT, UINT, UINT)
    {
        log.push_back(std::format("DrawInstanced {}", count));
    }
};

using Recorder = NativeD3D12DrawRecorderOf<LogList>;

template <class T>
T* token(std::uintptr_t value)
{
    return reinterpret_cast<T*>(value);
}

std::size_t countOf(const std::vector<std::string>& log, std::string_view prefix)
{
    return static_cast<std::size_t>(std::ranges::count_if(log, [&](const std::string& entry)
                                                          {
                                                              return entry.starts_with(prefix);
                                                          }));
}

// The recorder's calls in the order the frame draw makes them, over the
// objects a draw hands in.
struct Rig
{
    Rig()
    {
        plan.indexed      = true;
        plan.textureCount = 2;
        plan.stencilRef   = 3;
        plan.vertexStride = 32;
        plan.indexCount   = 12;
        plan.vertex       = { 4096, 96 };
        plan.index        = { 8192, 48 };
        plan.viewport     = { 1, 2, 640, 480, 0, 1 };
        plan.scissor      = { 0, 0, 640, 480 };
        for (std::uint32_t slot = 0; slot < 3; ++slot)
            plan.cbv[slot] = { 16384 + 256ULL * slot, 64 };
    }

    std::vector<std::string> Record(bool withState = true)
    {
        list.log.clear();
        Recorder::Objects objects;
        objects.list          = &list;
        objects.rootSignature = rootSignature;
        objects.pipeline      = pipeline;
        objects.renderTargets = targets;
        objects.targetCount   = 4;
        objects.depthStencil  = &depthStencil;
        objects.textureTable  = textureTable;
        objects.samplerTable  = samplerTable;
        objects.state         = withState ? &state : nullptr;
        objects.skipped       = &skips;
        Recorder recorder(objects);
        recorder.SetViewport(plan.viewport);
        recorder.SetScissor(plan.scissor);
        recorder.SetLayout(plan.textureCount);
        recorder.SetPipeline(plan);
        recorder.BindTarget(0, plan.depth);
        recorder.SetStencil(plan.stencilRef);
        recorder.SetTopology();
        recorder.SetVertex(plan);
        recorder.SetIndex(plan);
        for (std::uint32_t slot = 0; slot < 3; ++slot)
            recorder.SetConstants(slot, plan.cbv[slot]);
        if (plan.textureCount)
            recorder.SetTables(plan);
        recorder.Draw(plan);
        return list.log;
    }

    LogList                     list;
    NativeD3D12ListState        state;
    NativeBindSkips             skips{};
    NativeDrawPlan              plan;
    ID3D12RootSignature*        rootSignature = token<ID3D12RootSignature>(0x100);
    ID3D12PipelineState*        pipeline      = token<ID3D12PipelineState>(0x200);
    D3D12_CPU_DESCRIPTOR_HANDLE targets[4]{ { 1000 }, { 1008 }, { 1016 }, { 1024 } };
    D3D12_CPU_DESCRIPTOR_HANDLE depthStencil{ 2000 };
    D3D12_GPU_DESCRIPTOR_HANDLE textureTable{ 5000 };
    D3D12_GPU_DESCRIPTOR_HANDLE samplerTable{ 6000 };
};

// What every draw makes: the render target bind and the draw call.
const std::vector<std::string> kAlways{ "OMSetRenderTargets 4 0", "DrawIndexedInstanced 12" };

} // namespace

TEST_CASE("native_d3d12_draw_recorder_skips_repeated_binds", "[ctest][native-d3d12-recorder]")
{
    Rig        rig;
    const auto first = rig.Record();
    UNSCOPED_INFO("the first draw on a list sets every bind once, in the frame draw's order");
    REQUIRE(first.size() == 15);
    CHECK(first.front().starts_with("RSSetViewports"));
    CHECK(first[1].starts_with("RSSetScissorRects"));
    CHECK(first[2].starts_with("SetGraphicsRootSignature"));
    CHECK(first[3].starts_with("SetPipelineState"));
    CHECK(first[4].starts_with("OMSetRenderTargets"));
    CHECK(first.back().starts_with("DrawIndexedInstanced"));
    CHECK(countOf(first, "SetGraphicsRootConstantBufferView") == 3);
    CHECK(countOf(first, "SetGraphicsRootDescriptorTable") == 2);

    UNSCOPED_INFO("a draw that repeats it binds the render targets, which every draw binds, and draws");
    CHECK(rig.Record() == kAlways);
    for (std::size_t kind = 0; kind < rig.skips.size(); ++kind)
    {
        UNSCOPED_INFO("bind kind " << kind);
        CHECK(rig.skips[kind] == (kind == std::size_t(NativeBindKind::RenderTargets) ? 0U : 1U));
    }

    UNSCOPED_INFO("a draw without a list state forwards every bind each time");
    CHECK(rig.Record(false) == first);
    CHECK(rig.Record(false) == first);
}

TEST_CASE("native_d3d12_draw_recorder_changed_bind_is_set_again", "[ctest][native-d3d12-recorder]")
{
    struct Change
    {
        const char*               name;
        std::function<void(Rig&)> apply;
        const char*               call;
        std::size_t               times;
    };

    const std::vector<Change> changes{
        { "viewport", [](Rig& rig)
          {
              rig.plan.viewport.Height = 240;
          },
          "RSSetViewports",
          1 },
        { "scissor", [](Rig& rig)
          {
              rig.plan.scissor.bottom = 240;
          },
          "RSSetScissorRects",
          1 },
        { "pipeline", [](Rig& rig)
          {
              rig.pipeline = token<ID3D12PipelineState>(0x300);
          },
          "SetPipelineState",
          1 },
        { "stencil reference", [](Rig& rig)
          {
              rig.plan.stencilRef = 4;
          },
          "OMSetStencilRef",
          1 },
        { "vertex address", [](Rig& rig)
          {
              rig.plan.vertex.offset = 8192;
          },
          "IASetVertexBuffers",
          1 },
        { "vertex stride", [](Rig& rig)
          {
              rig.plan.vertexStride = 16;
          },
          "IASetVertexBuffers",
          1 },
        { "index size", [](Rig& rig)
          {
              rig.plan.index.size = 24;
          },
          "IASetIndexBuffer",
          1 },
        { "one constant buffer", [](Rig& rig)
          {
              rig.plan.cbv[1].offset += 256;
          },
          "SetGraphicsRootConstantBufferView",
          1 },
        { "texture table", [](Rig& rig)
          {
              rig.textureTable.ptr = 5100;
          },
          "SetGraphicsRootDescriptorTable 3",
          1 },
        { "sampler table", [](Rig& rig)
          {
              rig.samplerTable.ptr = 6100;
          },
          "SetGraphicsRootDescriptorTable 4",
          1 },
    };
    for (const auto& change : changes)
    {
        UNSCOPED_INFO("changed: " << change.name);
        Rig rig;
        rig.Record();
        change.apply(rig);
        const auto log = rig.Record();
        CHECK(log.size() == kAlways.size() + change.times);
        CHECK(countOf(log, change.call) == change.times);
        UNSCOPED_INFO("the other binds stay skipped, and the changed one is tracked again");
        CHECK(rig.Record() == kAlways);
    }
}

TEST_CASE("native_d3d12_draw_recorder_root_signature_change_drops_root_arguments", "[ctest][native-d3d12-recorder]")
{
    Rig rig;
    rig.Record();
    rig.rootSignature = token<ID3D12RootSignature>(0x180);
    const auto log    = rig.Record();
    UNSCOPED_INFO("a different root signature sets the constants and tables again even though their values repeat");
    CHECK(countOf(log, "SetGraphicsRootSignature") == 1);
    CHECK(countOf(log, "SetGraphicsRootConstantBufferView") == 3);
    CHECK(countOf(log, "SetGraphicsRootDescriptorTable") == 2);
    CHECK(countOf(log, "RSSetViewports") == 0);
    CHECK(countOf(log, "SetPipelineState") == 0);
    CHECK(rig.Record() == kAlways);

    UNSCOPED_INFO("a draw without textures sets no tables, and the next draw that has some sets them");
    rig.rootSignature     = token<ID3D12RootSignature>(0x100);
    rig.plan.textureCount = 0;
    const auto bare       = rig.Record();
    CHECK(countOf(bare, "SetGraphicsRootDescriptorTable") == 0);
    CHECK(countOf(bare, "SetGraphicsRootConstantBufferView") == 3);
    rig.rootSignature     = token<ID3D12RootSignature>(0x180);
    rig.plan.textureCount = 2;
    const auto textured   = rig.Record();
    CHECK(countOf(textured, "SetGraphicsRootSignature") == 1);
    CHECK(countOf(textured, "SetGraphicsRootDescriptorTable") == 2);
}

TEST_CASE("native_d3d12_draw_recorder_render_target_change_drops_viewport", "[ctest][native-d3d12-recorder]")
{
    Rig rig;
    rig.Record();
    UNSCOPED_INFO("the first bind on a list is no change");
    CHECK(rig.Record() == kAlways);
    rig.plan.depth = true;
    const std::vector<std::string> withDepth{ "OMSetRenderTargets 4 2000", "DrawIndexedInstanced 12" };
    UNSCOPED_INFO("the viewport and scissor are set before the bind, so the draw that changes the targets skips them");
    CHECK(rig.Record() == withDepth);
    UNSCOPED_INFO("the next draw sets them again; nothing else was dropped");
    const auto after = rig.Record();
    CHECK(after.size() == withDepth.size() + 2);
    CHECK(countOf(after, "RSSetViewports") == 1);
    CHECK(countOf(after, "RSSetScissorRects") == 1);
    CHECK(rig.Record() == withDepth);
}

TEST_CASE("native_d3d12_list_state_reset_makes_draw_set_everything_again", "[ctest][native-d3d12-recorder]")
{
    UNSCOPED_INFO("the list owner resets the state when the list is reset or any other command may have set state on it");
    Rig        rig;
    const auto first = rig.Record();
    REQUIRE(rig.Record() == kAlways);
    rig.state.Reset();
    CHECK(rig.Record() == first);
    CHECK(rig.Record() == kAlways);

    UNSCOPED_INFO("a descriptor heap change drops the root tables and constants, and nothing else");
    rig.state.InvalidateRootArguments();
    const auto heaps = rig.Record();
    CHECK(heaps.size() == kAlways.size() + 5);
    CHECK(countOf(heaps, "SetGraphicsRootConstantBufferView") == 3);
    CHECK(countOf(heaps, "SetGraphicsRootDescriptorTable") == 2);
    CHECK(countOf(heaps, "SetGraphicsRootSignature") == 0);

    UNSCOPED_INFO("a helper pass writes the list directly; the owner then resets the state and the draw sees it all again");
    const D3D12_VIEWPORT helper{ 0.0F, 0.0F, 8.0F, 8.0F, 0.0F, 1.0F };
    rig.list.RSSetViewports(1, &helper);
    rig.state.Reset();
    CHECK(rig.Record() == first);
}
