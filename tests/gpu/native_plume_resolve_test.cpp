// The Plume executor's resolves into frame textures, resolve surfaces and the
// surface store. Each case builds neutral frames the raw D3D12 fixtures use
// (the MRT resolve checks, the frame assembler's raw clears and aliases, the
// depth-only draws) and runs them through the raw executor and the Plume
// executor on the same machine, then compares the words of the resolved textures
// exactly. Surfaces and imports run as two-frame sequences on both executors.

#include "gpu/d3d12/native_renderer_d3d12.h"
#include "gpu/plume/native_plume_copy_recorder.h"
#include "gpu/plume/native_plume_executor.h"

#include "native_plume_debug_layer.h"
#include "native_plume_fixture_frames.h"

#include <Windows.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

using namespace rerevved::gpu;
using namespace plume;
namespace pf  = rerevved::tests::plume_frames;
namespace mrt = rerevved::tests::mrt_frames;

using Words = std::vector<std::uint32_t>;

std::vector<std::uint8_t> Compile(const std::string& source, const char* target)
{
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const auto                       hr = D3DCompile(source.c_str(), source.size(), "resolve", nullptr, nullptr, "main", target, 0, 0, &code, &errors);
    INFO((errors ? static_cast<const char*>(errors->GetBufferPointer()) : "shader compilation failed"));
    REQUIRE(SUCCEEDED(hr));
    const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
    return { bytes, bytes + code->GetBufferSize() };
}

const std::vector<std::uint8_t>& PassThrough()
{
    static const auto bytes = Compile("float4 main(float4 p:TEXCOORD0):SV_Position { return p; }", "vs_5_1");
    return bytes;
}

// Reads texel (x, y) of slot 0 at the pixel the target covers.
const std::vector<std::uint8_t>& LoadSource()
{
    static const auto bytes = Compile("Texture2D<float4> t : register(t0, space0);\n"
                                      "float4 main(float4 p : SV_Position) : SV_Target0 { return t.Load(int3(p.xy, 0)); }",
                                      "ps_5_1");
    return bytes;
}

// Writes the four bytes of texel (x, y) of slot 0, an R32Float texture, as the color, so that
// the 8-bit target holds the float's bits exactly.
const std::vector<std::uint8_t>& BitsSource()
{
    static const auto bytes = Compile("Texture2D<float4> t : register(t0, space0);\n"
                                      "float4 main(float4 p : SV_Position) : SV_Target0 {\n"
                                      "  uint u = asuint(t.Load(int3(p.xy, 0)).x);\n"
                                      "  return float4(u & 255, (u >> 8) & 255, (u >> 16) & 255, u >> 24) / 255.0; }",
                                      "ps_5_1");
    return bytes;
}

// Writes RT0 and RT1 for sample 0 only, so the other samples keep the clears.
const std::vector<std::uint8_t>& MrtPixel()
{
    static const auto bytes = Compile("void main(float4 p:SV_Position, out float4 o0:SV_Target0, out float4 o1:SV_Target1, out uint mask:SV_Coverage) {"
                                      " o0 = float4(26, 200, 7, 255) / 255.0; o1 = float4(100 / 1023.0, 513 / 1023.0, 1000 / 1023.0, 2 / 3.0); mask = 1; }",
                                      "ps_5_1");
    return bytes;
}

NativeDrawReplayRecipe MrtDraw(bool depth)
{
    auto draw             = mrt::mrtDraw(pf::kW, pf::kH);
    draw.vertexShaderDxil = PassThrough();
    draw.pixelShaderDxil  = MrtPixel();
    draw.scissor          = { 10, 3, 50, 14 };
    if (depth)
    {
        draw.depth.enabled      = true;
        draw.depth.writeEnabled = true;
        draw.depth.compare      = 8;
    }
    return draw;
}

// A draw of the whole target of width by height that copies slot 0, a frame
// texture of source's size and format, texel for texel.
NativeDrawReplayRecipe CopyDraw(std::uint32_t width, std::uint32_t height, std::uint64_t texture, std::uint32_t textureWidth, std::uint32_t textureHeight, NativeDrawReplayTextureFormat format)
{
    NativeDrawReplayRecipe draw;
    draw.schemaVersion          = 2;
    draw.width                  = width;
    draw.height                 = height;
    draw.sampleCount            = 1;
    draw.sampleMask             = 1;
    draw.vertexShaderHash       = 1;
    const bool bits             = format == NativeDrawReplayTextureFormat::R32Float;
    draw.pixelShaderHash        = bits ? 3 : 2;
    draw.vertexShaderDxil       = PassThrough();
    draw.pixelShaderDxil        = bits ? BitsSource() : LoadSource();
    draw.vertexAttributeCount   = 1;
    draw.vertexStrideBytes      = 16;
    draw.maskUnboundTargets     = true;
    const float positions[3][4] = { { -1, -1, 0, 1 }, { -1, 3, 0, 1 }, { 3, -1, 0, 1 } };
    draw.vertexData.resize(sizeof(positions));
    std::memcpy(draw.vertexData.data(), positions, sizeof(positions));
    draw.indices    = { 0, 1, 2 };
    draw.indexCount = 3;
    draw.vertexConstants.resize(4096);
    draw.pixelConstants.resize(3584);
    draw.sharedConstants.resize(336);
    draw.viewport       = { 0, 0, float(width), float(height), 0, 1 };
    draw.scissor        = { 0, 0, std::int32_t(width), std::int32_t(height) };
    auto& slot          = draw.textures[0];
    slot.frameTextureId = texture;
    slot.width          = textureWidth;
    slot.height         = textureHeight;
    slot.format         = format;
    slot.mipLevels      = 1;
    draw.textureMask    = 1;
    return draw;
}

constexpr std::uint32_t kOut = 32;

// A pass that copies the left columns of a frame texture into texture output
// (declared by the caller, outWidth wide) and resolves them. An R32Float source
// is copied as its bits.
NativeRenderFramePass CopyPass(std::uint64_t texture, std::uint32_t textureWidth, std::uint32_t textureHeight, NativeDrawReplayTextureFormat format, std::uint64_t output, std::uint32_t outWidth = kOut)
{
    NativeRenderFramePass pass;
    pass.target = { outWidth, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8 };
    pass.draws.push_back(CopyDraw(outWidth, pf::kH, texture, textureWidth, textureHeight, format));
    NativeRenderFrameResolve resolve;
    resolve.textureId = output;
    resolve.width     = outWidth;
    resolve.height    = pf::kH;
    pass.resolves.push_back(resolve);
    return pass;
}

std::uint64_t NextKey()
{
    static std::uint64_t key = 9000;
    return ++key;
}

// The frame with texture output retained for the raw executor to read back.
NativeRenderFrame Retained(NativeRenderFrame frame, std::uint64_t output)
{
    for (auto& texture : frame.textures)
        if (texture.id == output)
            texture.persistentKey = NextKey();
    frame.outputTextureId = output;
    frame.retainOnly = frame.returnRawOutput = true;
    return frame;
}

// The frame as the Plume executor takes it: no output and nothing retained for
// a later import.
NativeRenderFrame PlumeOf(NativeRenderFrame frame)
{
    frame.outputTextureId = 0;
    frame.retainOnly = frame.returnRawOutput = frame.returnResolvedOutput = frame.returnGpuOutput = false;
    for (auto& texture : frame.textures)
        if (!texture.imported)
            texture.persistentKey = 0;
    return frame;
}

const NativeRenderFrameTexture& Declared(const NativeRenderFrame& frame, std::uint64_t id)
{
    for (const auto& texture : frame.textures)
        if (texture.id == id)
            return texture;
    FAIL("the frame does not declare texture " << id);
    return frame.textures.front();
}

std::size_t Mismatches(const Words& left, const Words& right, std::string& first, std::uint32_t width)
{
    std::size_t count = 0;
    for (std::size_t at = 0; at < left.size() && at < right.size(); ++at)
        if (left[at] != right[at] && !count++)
            first = std::format(" first at ({},{}): {:08X} against {:08X}", at % width, at / width, left[at], right[at]);
    return count + (left.size() != right.size());
}

// Whether one of the slots holds the raw executor's image exactly.
void CheckSlotsHold(const std::string& name, const Words& raw, const std::vector<Words>& slots, std::uint32_t width)
{
    std::size_t best = raw.size() + 1;
    std::string first;
    for (const auto& words : slots)
    {
        std::string here;
        const auto  count = Mismatches(raw, words, here, width);
        if (count < best)
        {
            best  = count;
            first = here;
        }
    }
    UNSCOPED_INFO(std::format("{}: the closest texture differs from the raw executor in {} words{}", name, best, first));
    CHECK(best == 0);
}

struct RawRenderer
{
    NativeRendererD3D12 renderer;

    RawRenderer()
    {
        std::string error;
        const bool  started = renderer.StartDrawStream(error);
        INFO("native stream: " + error);
        REQUIRE(started);
    }

    ~RawRenderer()
    {
        renderer.Shutdown();
    }

    // The raw executor's readback of a validated frame's output texture.
    Words Run(NativeRenderFrame frame)
    {
        const auto& output = Declared(frame, frame.outputTextureId);
        const auto  width = output.width, height = output.height;
        std::string error;
        const bool  valid = ValidateNativeRenderFrame(frame, error);
        INFO("frame validation: " + error);
        REQUIRE(valid);
        const auto result = renderer.SubmitRenderFrame(std::move(frame));
        INFO("raw frame: " + result.error);
        REQUIRE(result.success);
        REQUIRE(result.rawRowPitch >= width * 4);
        REQUIRE(result.rawOutput.size() >= std::size_t(result.rawRowPitch) * height);
        Words words(std::size_t(width) * height);
        for (std::uint32_t y = 0; y < height; ++y)
            std::memcpy(words.data() + std::size_t(y) * width, result.rawOutput.data() + std::size_t(y) * result.rawRowPitch, std::size_t(width) * 4);
        return words;
    }

    // Runs a frame that only has to be recorded: its surfaces and releases are the point.
    void Submit(NativeRenderFrame frame)
    {
        std::string error;
        const bool  valid = ValidateNativeRenderFrame(frame, error);
        INFO("frame validation: " + error);
        REQUIRE(valid);
        const auto result = renderer.SubmitRenderFrame(std::move(frame));
        INFO("raw frame: " + result.error);
        REQUIRE(result.success);
    }
};

struct Rig
{
    std::unique_ptr<RenderInterface>     iface;
    std::unique_ptr<RenderDevice>        device;
    std::unique_ptr<NativePlumeExecutor> executor;

    bool Open(const NativePlumeExecutorOptions& options = {})
    {
        if (!rerevved::tests::plume_probe::D3D12Present())
            return false;
        iface = CreateD3D12Interface();
        REQUIRE(iface);
        device = iface->createDevice();
        REQUIRE(device);
        rerevved::tests::plume_debug::Attach(*device);
        auto created = NativePlumeExecutor::Create(*device, options);
        REQUIRE(created.object);
        executor = std::move(created.object);
        return true;
    }

    bool Castable() const
    {
        return device->getCapabilities().castableFormats;
    }

    NativeTextureDesc DescOf(const NativeRenderFrameTexture& texture) const
    {
        return NativePlumeFrameTextureDesc(texture, texture.format == NativeDrawReplayTextureFormat::R32Uint && Castable());
    }

    void Drain()
    {
        REQUIRE(executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    }

    // Destroys the textures of desc the pool holds, so that what the next frame
    // returns is all it holds.
    void ClearPool(const NativeTextureDesc& desc)
    {
        Drain();
        auto&                              resources = executor->Resources();
        std::vector<NativePlumeTexturePtr> held;
        for (;;)
        {
            auto taken = resources.TakeTexture(desc, executor->PlumeTimeline().Completed());
            REQUIRE(taken.texture);
            if (taken.fresh)
                break;
            held.push_back(std::move(taken.texture));
        }
    }

    // Runs the frame to completion and fails with the executor's refusal.
    void Run(const std::string& name, NativeRenderFrame frame)
    {
        const auto submit = executor->Execute(PlumeOf(std::move(frame)), [](const NativePlumeFrameOutcome& outcome)
                                              {
                                                  CHECK(outcome.success);
                                              });
        INFO(name << ": " << submit.error);
        REQUIRE(submit.submitted);
        Drain();
    }

    // The words of every pooled texture of desc, taken together so that they are
    // different textures, and returned.
    std::vector<Words> ReadAll(const NativeTextureDesc& desc, std::size_t count)
    {
        Drain();
        auto&                              resources = executor->Resources();
        std::vector<NativePlumeTexturePtr> held;
        std::vector<Words>                 all;
        for (std::size_t index = 0; index < count; ++index)
        {
            auto taken = resources.TakeTexture(desc, executor->PlumeTimeline().Completed());
            REQUIRE(taken.texture);
            UNSCOPED_INFO("the texture must come from the pool, where the frame returned it");
            REQUIRE(!taken.fresh);
            held.push_back(std::move(taken.texture));
        }
        const std::uint32_t pitch    = (desc.width * 4 + 255) / 256 * 256;
        auto                readback = device->createBuffer(RenderBufferDesc::ReadbackBuffer(std::uint64_t(pitch) * desc.height));
        REQUIRE(readback);
        for (auto& texture : held)
        {
            auto list = executor->Queue().createCommandList();
            REQUIRE(list);
            NativePlumeCopyRecorder copies(*list);
            list->begin();
            copies.TransitionTexture({ texture.get() }, NativeTextureUse::ShaderRead, NativeTextureUse::CopySource);
            copies.CopyTextureToBuffer({ { texture.get() }, { readback.get() }, { 0, desc.width, desc.height, 1, pitch, desc.format }, 0, 0, 0 });
            copies.TransitionTexture({ texture.get() }, NativeTextureUse::CopySource, NativeTextureUse::ShaderRead);
            list->end();
            auto fence = device->createCommandFence();
            REQUIRE(fence);
            const RenderCommandList* raw = list.get();
            REQUIRE(executor->Queue().executeCommandListsChecked(&raw, 1, nullptr, 0, nullptr, 0, fence.get()).status == RenderSubmitStatus::SUBMITTED);
            REQUIRE(executor->Queue().waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status == RenderWaitStatus::SIGNALED);
            Words       words(std::size_t(desc.width) * desc.height);
            const auto* bytes = static_cast<const std::uint8_t*>(readback->map());
            REQUIRE(bytes);
            for (std::uint32_t y = 0; y < desc.height; ++y)
                std::memcpy(words.data() + std::size_t(y) * desc.width, bytes + std::size_t(y) * pitch, std::size_t(desc.width) * 4);
            readback->unmap();
            all.push_back(std::move(words));
        }
        for (auto& texture : held)
            REQUIRE(resources.ReturnTexture(desc, texture, 0));
        return all;
    }

    // Runs a frame through the Plume executor and returns what every pooled
    // texture of its output's description holds afterwards.
    // pooled is how many textures of that description the frame leaves in the pool,
    // when it is not every declared one: a texture a surface adopts leaves the pool.
    std::vector<Words> Output(const std::string& name, const NativeRenderFrame& frame, std::size_t pooled = 0)
    {
        const auto& output = Declared(frame, frame.outputTextureId);
        const auto  desc   = DescOf(output);
        std::size_t same   = 0;
        for (const auto& texture : frame.textures)
        {
            const auto other = DescOf(texture);
            if (!texture.imported && NativePlumeTextureKey::Of(other) == NativePlumeTextureKey::Of(desc))
                ++same;
            if (!texture.imported)
                ClearPool(other);
        }
        Run(name, frame);
        return ReadAll(desc, pooled ? pooled : same);
    }
};

bool Enabled()
{
    char enabled[8]{};
    return GetEnvironmentVariableA("REREVVED_TEST_NATIVE_D3D12", enabled, sizeof(enabled)) == 1 && enabled[0] == '1';
}

// Both executors run the frame and the output texture matches the raw image.
void CompareFrame(Rig& rig, RawRenderer& raw, const std::string& name, const NativeRenderFrame& frame, std::uint64_t output, std::size_t pooled = 0)
{
    const auto expected   = raw.Run(Retained(frame, output));
    auto       plume      = frame;
    plume.outputTextureId = output;
    // An image of one word would agree with anything that clears to it.
    UNSCOPED_INFO(name << ": the raw image must not be uniform");
    CHECK(std::any_of(expected.begin(), expected.end(), [&](std::uint32_t word)
                      {
                          return word != expected.front();
                      }));
    CheckSlotsHold(name, expected, rig.Output(name, plume, pooled), Declared(frame, output).width);
}

} // namespace

TEST_CASE("native_plume_resolve_assembler_shapes_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;

    // The assembler fixture's 1024x1024 raw clear and its alias forms: a plain Rgba8
    // resolve and the two guest-word forms.
    struct Form
    {
        const char*                  name;
        NativeGuestWordPacking       words;
        NativeDrawReplayTargetFormat target;
    };

    const std::array<Form, 3> forms{ {
        { "Rgba8 resolve", NativeGuestWordPacking::None, NativeDrawReplayTargetFormat::Rgba8 },
        { "Color8888 words", NativeGuestWordPacking::Color8888, NativeDrawReplayTargetFormat::Rgba8 },
        { "Color2101010 words", NativeGuestWordPacking::Color2101010, NativeDrawReplayTargetFormat::Rgb10a2 },
    } };
    for (const auto& form : forms)
    {
        const bool typed = form.words != NativeGuestWordPacking::None;
        if (typed && !(rig.Castable() && raw.renderer.CastableGuestWordTextures()))
            continue;
        const auto frame = pf::assemblerClearFrame(1024, form.words, form.target, NextKey());
        CompareFrame(rig, raw, form.name, frame, 1);
    }
}

TEST_CASE("native_plume_resolve_msaa_mrt_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;
    // Without castable storage only the guest-word comparisons are skipped.
    const bool typed = rig.Castable() && raw.renderer.CastableGuestWordTextures();

    const std::array<std::array<std::uint32_t, 2>, 3> sampleSets{ { { 0, 0 }, { 3, 3 }, { 0, 3 } } };
    const auto                                        passOf = [](bool withClears, bool depthDraw)
    {
        auto pass = pf::msaaClearedPass();
        if (!withClears)
            pass.clears.clear();
        pass.draws.push_back(MrtDraw(depthDraw));
        return pass;
    };

    // Guest words straight out of the MSAA attachments, with the clears, the draw and each sample set.
    for (const auto& samples : sampleSets)
    {
        if (!typed)
            break;
        const auto where = std::format("samples {{{},{}}}", samples[0], samples[1]);
        CompareFrame(rig, raw, "RT0 words, " + where, pf::resolveFrame(passOf(true, false), mrt::guestResolve(1, false, 0, NativeGuestWordPacking::Color8888, samples, pf::kW, pf::kH), NativeDrawReplayTextureFormat::R32Uint, 1), 1);
        CompareFrame(rig, raw, "RT1 words, " + where, pf::resolveFrame(passOf(true, false), mrt::guestResolve(1, false, 1, NativeGuestWordPacking::Color2101010, samples, pf::kW, pf::kH), NativeDrawReplayTextureFormat::R32Uint, 1), 1);
    }
    for (const std::uint32_t sample : { 0U, 3U })
        if (typed)
            CompareFrame(rig, raw, std::format("depth words, sample {}", sample), pf::resolveFrame(passOf(true, true), mrt::guestResolve(1, true, 0, NativeGuestWordPacking::Depth24Stencil8, { sample, sample }, pf::kW, pf::kH), NativeDrawReplayTextureFormat::R32Uint, 1), 1);
    // Without pass clears the first draw creates the attachments and clears them to its own clear color.
    if (typed)
        CompareFrame(rig, raw, "RT0 words after a draw-created pass", pf::resolveFrame(passOf(false, false), mrt::guestResolve(1, false, 0, NativeGuestWordPacking::Color8888, { 0, 3 }, pf::kW, pf::kH), NativeDrawReplayTextureFormat::R32Uint, 1), 1);

    // Plain resolves of the MSAA attachments, which a second pass copies to an Rgba8 texture to read.
    const auto chain = [&](const char* name, const NativeRenderFrameResolve& resolve, NativeDrawReplayTextureFormat format, bool depthDraw)
    {
        NativeRenderFrame frame;
        frame.textures.push_back({ 1, pf::kW, pf::kH, format });
        frame.textures.push_back({ 2, kOut, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
        auto first     = passOf(true, depthDraw);
        first.resolves = { resolve };
        frame.passes.push_back(std::move(first));
        frame.passes.push_back(CopyPass(1, pf::kW, pf::kH, format, 2));
        CompareFrame(rig, raw, name, frame, 2);
    };
    for (const auto& samples : sampleSets)
    {
        const auto               where = std::format(", samples {{{},{}}}", samples[0], samples[1]);
        NativeRenderFrameResolve rt0;
        rt0.textureId = 1;
        rt0.width     = pf::kW;
        rt0.height    = pf::kH;
        rt0.samples   = samples;
        chain(("RT0 Rgba8" + where).c_str(), rt0, NativeDrawReplayTextureFormat::Rgba8, false);
        rt0.swapRedBlue = true;
        chain(("RT0 Rgba8 swapped" + where).c_str(), rt0, NativeDrawReplayTextureFormat::Rgba8, false);
        NativeRenderFrameResolve rt1 = rt0;
        rt1.swapRedBlue              = false;
        rt1.colorTarget              = 1;
        chain(("RT1 Rgb10a2" + where).c_str(), rt1, NativeDrawReplayTextureFormat::Rgb10a2, false);
        NativeRenderFrameResolve depth;
        depth.textureId = 1;
        depth.depth     = true;
        depth.width     = pf::kW;
        depth.height    = pf::kH;
        depth.samples   = samples;
        chain(("depth R32Float" + where).c_str(), depth, NativeDrawReplayTextureFormat::R32Float, true);
    }
    // A strip: the right half of the source into the right half of a wider-than-strip texture.
    {
        NativeRenderFrameResolve strip;
        strip.textureId    = 1;
        strip.sourceX      = 16;
        strip.width        = 32;
        strip.height       = pf::kH;
        strip.destinationX = 8;
        NativeRenderFrame frame;
        frame.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
        frame.textures.push_back({ 2, kOut, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
        // A first strip, then the rest, as the assembler resolves a texture in parts.
        auto first                     = passOf(true, false);
        first.resolves                 = { strip };
        NativeRenderFrameResolve left  = strip;
        left.sourceX                   = 0;
        left.destinationX              = 0;
        left.width                     = 8;
        NativeRenderFrameResolve right = strip;
        right.sourceX                  = 40;
        right.destinationX             = 40;
        right.width                    = 24;
        first.resolves.push_back(left);
        first.resolves.push_back(right);
        frame.passes.push_back(std::move(first));
        frame.passes.push_back(CopyPass(1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8, 2));
        CompareFrame(rig, raw, "resolves in strips", frame, 2);
    }
    // A strip that starts below the first source row.
    {
        NativeRenderFrameResolve rows;
        rows.textureId = 1;
        rows.sourceX   = 8;
        rows.sourceY   = 5;
        rows.width     = 32;
        rows.height    = 8;
        NativeRenderFrame frame;
        // A resolve fills the rows of its destination, which is as high as the strip.
        frame.textures.push_back({ 1, 32, 8, NativeDrawReplayTextureFormat::Rgba8 });
        frame.textures.push_back({ 2, kOut, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
        auto first     = passOf(true, false);
        first.resolves = { rows };
        frame.passes.push_back(std::move(first));
        frame.passes.push_back(CopyPass(1, 32, 8, NativeDrawReplayTextureFormat::Rgba8, 2));
        CompareFrame(rig, raw, "a strip from source row 5", frame, 2);
    }
}

TEST_CASE("native_plume_resolve_chain_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;

    // The colors are scaled down for a scaled resolve, so that its halves stay inside
    // what the Rgba8 output keeps apart.
    const auto clears = [](NativeDrawReplayTargetFormat format, float scale = 1.0F)
    {
        NativeRenderFramePass pass;
        pass.target = { pf::kW, pf::kH, 1, format };
        pass.clears.push_back(mrt::colorClear({ 0, 0, 64, 16 }, 1, { 0.2F * scale, 0.4F * scale, 0.6F * scale, 0.8F * scale }));
        pass.clears.push_back(mrt::colorClear({ 5, 3, 41, 12 }, 1, { 0.9F * scale, 0.1F * scale, 0.5F * scale, 0.3F * scale }));
        return pass;
    };

    // A color resolve with the one scaled conversion, k_16_16 codes to halves.
    {
        NativeRenderFrame frame;
        frame.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rg16Float });
        frame.textures.push_back({ 2, kOut, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
        auto                     first = clears(NativeDrawReplayTargetFormat::Rg16Snorm, 1.0F / 32.0F);
        NativeRenderFrameResolve resolve;
        resolve.textureId  = 1;
        resolve.width      = pf::kW;
        resolve.height     = pf::kH;
        resolve.valueScale = 32.0F;
        first.resolves.push_back(resolve);
        frame.passes.push_back(std::move(first));
        frame.passes.push_back(CopyPass(1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rg16Float, 2));
        CompareFrame(rig, raw, "Rg16Snorm to Rg16Float at scale 32", frame, 2);
    }

    // A plain depth resolve to R32Float on a single-sample target, sampled by a later draw.
    {
        NativeRenderFrame frame;
        frame.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Float });
        frame.textures.push_back({ 2, kOut, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
        NativeRenderFramePass first;
        first.target = { pf::kW, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8, 0, 0x4C0 };
        NativeRenderFramePass::Clear depth;
        depth.rectangle = pf::kRectC.Scissor();
        depth.depth = depth.stencil = true;
        depth.depthValue            = 0.75F;
        first.clears.push_back(depth);
        NativeRenderFrameResolve resolve;
        resolve.textureId = 1;
        resolve.depth     = true;
        resolve.width     = pf::kW;
        resolve.height    = pf::kH;
        first.resolves.push_back(resolve);
        frame.passes.push_back(std::move(first));
        frame.passes.push_back(CopyPass(1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Float, 2));
        CompareFrame(rig, raw, "single-sample depth to R32Float", frame, 2);
    }

    // Guest words sampled in the same frame through the typed view of their storage.
    if (rig.Castable() && raw.renderer.CastableGuestWordTextures())
    {
        struct Form
        {
            const char*                   name;
            NativeGuestWordPacking        words;
            NativeDrawReplayTargetFormat  target;
            NativeDrawReplayTextureFormat view;
        };

        const std::array<Form, 3> forms{ {
            { "Color8888 words sampled as Rgba8", NativeGuestWordPacking::Color8888, NativeDrawReplayTargetFormat::Rgba8, NativeDrawReplayTextureFormat::Rgba8 },
            { "Color2101010 words sampled as Rgb10a2", NativeGuestWordPacking::Color2101010, NativeDrawReplayTargetFormat::Rgb10a2, NativeDrawReplayTextureFormat::Rgb10a2 },
            { "Float16x2 words sampled as Rg16Float", NativeGuestWordPacking::Float16x2, NativeDrawReplayTargetFormat::Rg16Snorm, NativeDrawReplayTextureFormat::Rg16Float },
        } };
        for (const auto& form : forms)
        {
            NativeRenderFrame frame;
            frame.typedGuestWords = true;
            frame.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Uint });
            frame.textures.push_back({ 2, kOut, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
            // A fixed-point 16_16 slot holds values over 32, so the colors are scaled down to stay apart in the output.
            auto                     first = clears(form.target, form.words == NativeGuestWordPacking::Float16x2 ? 1.0F / 32.0F : 1.0F);
            NativeRenderFrameResolve resolve;
            resolve.textureId  = 1;
            resolve.width      = pf::kW;
            resolve.height     = pf::kH;
            resolve.guestWords = form.words;
            first.resolves.push_back(resolve);
            frame.passes.push_back(std::move(first));
            frame.passes.push_back(CopyPass(1, pf::kW, pf::kH, form.view, 2));
            CompareFrame(rig, raw, form.name, frame, 2);
        }
        // The Float16x2 words themselves, read back as the texture's own words.
        NativeRenderFrame words;
        words.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Uint });
        auto                     first = clears(NativeDrawReplayTargetFormat::Rg16Snorm);
        NativeRenderFrameResolve resolve;
        resolve.textureId  = 1;
        resolve.width      = pf::kW;
        resolve.height     = pf::kH;
        resolve.guestWords = NativeGuestWordPacking::Float16x2;
        first.resolves.push_back(resolve);
        words.passes.push_back(std::move(first));
        CompareFrame(rig, raw, "Float16x2 words", words, 1);
    }
}

namespace
{

constexpr std::uint64_t kSurface = 100, kPartial = 101, kScratch = 102;

// One tile of an Rgba8 surface: cleared to a color with a patch, resolved whole.
NativeRenderFrame TileFrame(std::uint32_t width, std::uint32_t height, std::array<float, 4> color, std::array<float, 4> patch)
{
    NativeRenderFrame frame;
    frame.textures.push_back({ 1, width, height, NativeDrawReplayTextureFormat::Rgba8 });
    NativeRenderFramePass pass;
    pass.target = { width, height, 1, NativeDrawReplayTargetFormat::Rgba8 };
    pass.clears.push_back(mrt::colorClear({ 0, 0, std::int32_t(width), std::int32_t(height) }, 1, color));
    pass.clears.push_back(mrt::colorClear({ 3, 2, std::int32_t(width - 2), std::int32_t(height - 1) }, 1, patch));
    NativeRenderFrameResolve resolve;
    resolve.textureId = 1;
    resolve.width     = width;
    resolve.height    = height;
    pass.resolves.push_back(resolve);
    frame.passes.push_back(std::move(pass));
    return frame;
}

// Two tiles of a 64x16 surface in one frame, one pass each.
NativeRenderFrame TwoTiles(std::uint64_t key, std::array<float, 4> left, std::array<float, 4> right)
{
    auto first = TileFrame(32, 16, left, { 0.1F, 0.9F, 0.3F, 1.0F });
    auto other = TileFrame(32, 16, right, { 0.7F, 0.2F, 0.8F, 1.0F });
    first.textures.push_back({ 2, 32, 16, NativeDrawReplayTextureFormat::Rgba8 });
    other.passes[0].resolves[0].textureId = 2;
    first.passes.push_back(other.passes[0]);
    first.surfaces.push_back({ 1, key, 0, 0, 0, pf::kW, pf::kH });
    first.surfaces.push_back({ 2, key, 0, 32, 0, pf::kW, pf::kH });
    return first;
}

// A frame that imports a surface and copies all of it out, one word per texel.
NativeRenderFrame Consume(std::uint64_t key, std::uint32_t width, std::uint32_t height, NativeDrawReplayTextureFormat format, NativeGuestWordPacking words = NativeGuestWordPacking::None)
{
    NativeRenderFrame frame;
    frame.typedGuestWords = words != NativeGuestWordPacking::None;
    NativeRenderFrameTexture imported{ 5, width, height, format, key, true };
    imported.importedWords = words;
    frame.textures.push_back(imported);
    frame.textures.push_back({ 6, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
    frame.passes.push_back(CopyPass(5, width, height, format == NativeDrawReplayTextureFormat::R32Uint ? NativeDrawReplayTextureFormat::Rgba8 : format, 6, pf::kW));
    return frame;
}

// The frame's output texture as the Plume executor leaves it.
std::vector<Words> Consumed(Rig& rig, const std::string& name, NativeRenderFrame frame)
{
    frame.outputTextureId = 6;
    return rig.Output(name, frame);
}

// The depth-only fixture's clear, resolved to guest depth words as texture 1.
NativeRenderFramePass DepthWordsPass()
{
    NativeRenderFramePass pass;
    pass.target = { pf::kW, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8, 0, 0x4C0 };
    NativeRenderFramePass::Clear depth;
    depth.rectangle = pf::kRectC.Scissor();
    depth.depth = depth.stencil = true;
    depth.depthValue            = 0.75F;
    depth.stencilValue          = 0x5A;
    pass.clears.push_back(depth);
    pass.resolves.push_back(mrt::guestResolve(1, true, 0, NativeGuestWordPacking::Depth24Stencil8, { 0, 0 }, pf::kW, pf::kH));
    return pass;
}

} // namespace

TEST_CASE("native_plume_resolve_surfaces_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;

    // Both executors run the frame, in the same order as every other frame of the
    // case, and the texture output matches.
    const auto step = [&](const std::string& name, const NativeRenderFrame& frame, std::uint64_t output, std::size_t pooled = 0)
    {
        CompareFrame(rig, raw, name, frame, output, pooled);
    };
    const auto consume = [](std::uint64_t key, std::uint32_t width, std::uint32_t height, NativeDrawReplayTextureFormat format, NativeGuestWordPacking words = NativeGuestWordPacking::None)
    {
        return Consume(key, width, height, format, words);
    };

    UNSCOPED_INFO("two tiles assemble one surface, which a later frame imports whole");
    {
        step("producer, both tiles", TwoTiles(kSurface, { 1, 0.2F, 0.6F, 0 }, { 0, 0.4F, 0.8F, 1 }), 1);
        CHECK(rig.executor->Stats().surfaceAssemblies == 2);
        CHECK(rig.executor->Stats().surfacesStored == 1);
        step("consumer of the assembled surface", consume(kSurface, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8), 6);
    }

    UNSCOPED_INFO("a surface stored again under its key gets new tiles in a texture of its own, and the consumer sees them");
    {
        step("second producer", TwoTiles(kSurface, { 0.5F, 0.5F, 0.0F, 1 }, { 0.0F, 0.2F, 1.0F, 0.5F }), 1);
        step("consumer after the second producer", consume(kSurface, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8), 6);
        // A tile that covers part of a stored surface leaves the rest of its texels.
        auto partial = TileFrame(32, 8, { 0.6F, 0.1F, 0.2F, 1 }, { 0.2F, 0.7F, 0.4F, 1 });
        partial.surfaces.push_back({ 1, kSurface, 0, 8, 4, pf::kW, pf::kH });
        step("a partial tile over the stored surface", partial, 1);
        step("consumer of the partly replaced surface", consume(kSurface, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8), 6);
    }

    UNSCOPED_INFO("a tile that does not cover its surface leaves zeros around it, over a dirty pooled texture");
    {
        // A scratch surface fills a texture with tile texels, then its release returns it to the pool dirty.
        auto scratch = TileFrame(pf::kW, pf::kH, { 1, 1, 1, 1 }, { 0.3F, 0.3F, 0.3F, 0.3F });
        scratch.surfaces.push_back({ 1, kScratch, 0, 0, 0, pf::kW, pf::kH });
        scratch.releasedSurfaces.push_back(kScratch);
        const auto released = rig.executor->Stats().surfacesReleased;
        step("scratch surface", scratch, 1);
        CHECK(rig.executor->Stats().surfacesReleased == released + 1);
        NativeTextureDesc surfaceDesc;
        surfaceDesc.width  = pf::kW;
        surfaceDesc.height = pf::kH;
        surfaceDesc.format = NativeTextureFormat::Rgba8;
        surfaceDesc.usage  = kNativeTextureSampled | kNativeTextureCopySource | kNativeTextureCopyDest;
        auto pooled        = rig.executor->Resources().TakeTexture(surfaceDesc, rig.executor->PlumeTimeline().Completed());
        REQUIRE(pooled.texture);
        UNSCOPED_INFO("the released surface texture went back to the pool");
        CHECK(!pooled.fresh);
        REQUIRE(rig.executor->Resources().ReturnTexture(surfaceDesc, pooled.texture, 0));

        auto partial = TileFrame(32, 8, { 0.6F, 0.1F, 0.2F, 1 }, { 0.2F, 0.7F, 0.4F, 1 });
        partial.surfaces.push_back({ 1, kPartial, 0, 8, 4, pf::kW, pf::kH });
        step("partial tile", partial, 1);
        step("consumer of the partly covered surface", consume(kPartial, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8), 6);
    }

    const bool typed = rig.Castable() && raw.renderer.CastableGuestWordTextures();
    UNSCOPED_INFO("guest depth words become a float depth surface, stored whole and as a tile of a surface");
    if (typed)
    {
        constexpr std::uint64_t kAdopted = 301, kDepth = 300, kAssembled = 302, kPlaced = 303;
        NativeRenderFrame       frame;
        frame.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Uint });
        // The same words again in a texture no surface takes, which the pool keeps to read back.
        frame.textures.push_back({ 3, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Uint });
        auto pass = DepthWordsPass();
        pass.resolves.push_back(mrt::guestResolve(3, true, 0, NativeGuestWordPacking::Depth24Stencil8, { 0, 0 }, pf::kW, pf::kH));
        frame.passes.push_back(std::move(pass));
        // Not placed: the words are the surface under kAdopted and the conversion is one of kDepth.
        frame.surfaces.push_back({ 1, kAdopted, kDepth, 0, 0, 0, 0 });
        // Placed: an assembled R32Uint surface and a float one.
        frame.surfaces.push_back({ 1, kAssembled, kPlaced, 0, 0, pf::kW, pf::kH });
        const auto before = rig.executor->Stats().surfaceConversions;
        step("depth words", frame, 3, 1);
        CHECK(rig.executor->Stats().surfaceConversions == before + 2);
        // The float surfaces' words are compared exactly: the consumer writes each texel's bytes.
        step("float depth surface", consume(kDepth, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Float), 6);
        step("placed float depth surface", consume(kPlaced, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Float), 6);
        step("adopted guest-word texture sampled as Rgba8", consume(kAdopted, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Uint, NativeGuestWordPacking::Depth24Stencil8), 6);
        step("assembled guest-word surface sampled as Rgba8", consume(kAssembled, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Uint, NativeGuestWordPacking::Depth24Stencil8), 6);
    }

    UNSCOPED_INFO("a float surface that was only assembled is not drawn into by a later depth conversion of its key");
    if (typed)
    {
        constexpr std::uint64_t kMixed = 400, kMixedWords = 401, kFresh = 402, kFreshWords = 403;
        // A depth resolve to R32Float, stored as an assembled surface.
        NativeRenderFrame floats;
        floats.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Float });
        floats.textures.push_back({ 2, kOut, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
        NativeRenderFramePass first;
        first.target = { pf::kW, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8, 0, 0x4C0 };
        NativeRenderFramePass::Clear depth;
        depth.rectangle = pf::kRectC.Scissor();
        depth.depth = depth.stencil = true;
        depth.depthValue            = 0.5F;
        first.clears.push_back(depth);
        NativeRenderFrameResolve resolve;
        resolve.textureId = 1;
        resolve.depth     = true;
        resolve.width     = pf::kW;
        resolve.height    = pf::kH;
        first.resolves.push_back(resolve);
        floats.passes.push_back(std::move(first));
        floats.passes.push_back(CopyPass(1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Float, 2));
        floats.surfaces.push_back({ 1, kMixed, 0, 0, 0, pf::kW, pf::kH });
        step("a float depth surface assembled under the key", floats, 2);

        // The same key as the depth key of a conversion, which raw runs on a key of its own.
        const auto conversion = [&](std::uint64_t words, std::uint64_t depthKey)
        {
            NativeRenderFrame frame;
            frame.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Uint });
            frame.textures.push_back({ 3, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Uint });
            auto pass = DepthWordsPass();
            pass.resolves.push_back(mrt::guestResolve(3, true, 0, NativeGuestWordPacking::Depth24Stencil8, { 0, 0 }, pf::kW, pf::kH));
            frame.passes.push_back(std::move(pass));
            frame.surfaces.push_back({ 1, words, depthKey, 0, 0, pf::kW, pf::kH });
            return frame;
        };
        (void)raw.Run(Retained(conversion(kFreshWords, kFresh), 3));
        const auto expected = raw.Run(Retained(Consume(kFresh, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Float), 6));
        rig.Run("conversion over the assembled key", conversion(kMixedWords, kMixed));
        CHECK(rig.executor->Stats().surfaceConversions > 0);
        UNSCOPED_INFO("the converted depth is not uniform");
        CHECK(std::any_of(expected.begin(), expected.end(), [&](std::uint32_t word)
                          {
                              return word != expected.front();
                          }));
        CheckSlotsHold("the converted surface under the key assembled before", expected, Consumed(rig, "consumer of the converted key", Consume(kMixed, pf::kW, pf::kH, NativeDrawReplayTextureFormat::R32Float)), pf::kW);
    }

    UNSCOPED_INFO("an import no draw samples may be missing, as in the raw executor, and one a draw samples may not");
    {
        constexpr std::uint64_t kMissing = 9999;
        auto                    frame    = TileFrame(32, 16, { 0.4F, 0.4F, 0.4F, 1 }, { 0.8F, 0.1F, 0.1F, 1 });
        frame.textures.push_back({ 9, 8, 8, NativeDrawReplayTextureFormat::Rgba8, kMissing, true });
        (void)raw.Run(Retained(frame, 1));
        rig.Run("unused missing import", frame);

        auto       used      = Consume(kMissing, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8);
        const auto rawResult = raw.renderer.SubmitRenderFrame(Retained(used, 6));
        CHECK(!rawResult.success);
        CHECK(rawResult.error.find("no matching completed producer version") != std::string::npos);
        const auto plumeResult = rig.executor->Execute(PlumeOf(used), {});
        CHECK(!plumeResult.submitted);
        CHECK(plumeResult.error.find("no matching completed producer version") != std::string::npos);
        rig.Drain();
    }

    UNSCOPED_INFO("a released key leaves the store, and an import of it is refused by name");
    {
        auto release = TileFrame(32, 16, { 0.4F, 0.4F, 0.4F, 1 }, { 0.8F, 0.1F, 0.1F, 1 });
        release.releasedSurfaces.push_back(kSurface);
        const auto released = rig.executor->Stats().surfacesReleased;
        step("release", release, 1);
        CHECK(rig.executor->Stats().surfacesReleased == released + 1);
        const auto refused = rig.executor->Execute(PlumeOf(consume(kSurface, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8)), {});
        CHECK(!refused.submitted);
        CHECK(refused.error.find("no matching completed producer version") != std::string::npos);
    }
    rig.Drain();
}

TEST_CASE("native_plume_resolve_surface_failure_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    // A ring of 60 KiB, so that a second CPU texture in a frame does not fit beside the first:
    // the second draw's constants equal the first's and take no ring.
    NativePlumeExecutorOptions options;
    options.resources.uploadBytes = 60 * 1024;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");

    const auto textured = [](std::uint32_t height, std::uint8_t seed)
    {
        auto                      draw = CopyDraw(32, pf::kH, 0, 64, height, NativeDrawReplayTextureFormat::Rgba8);
        std::vector<std::uint8_t> texels;
        for (std::size_t texel = 0; texel < std::size_t(64) * height; ++texel)
            texels.insert(texels.end(), { std::uint8_t(texel + seed), std::uint8_t(texel >> 3), seed, 255 });
        draw.textures[0].sharedBytes = std::make_shared<const std::vector<std::uint8_t>>(std::move(texels));
        return draw;
    };
    // Two draw passes that each resolve a 32x16 tile; the second draw's texture
    // takes the ring the first draw's left, so the frame splits between them.
    const auto frameOf = [&](std::uint64_t key, std::array<float, 4> color, std::uint32_t secondX)
    {
        NativeRenderFrame frame;
        frame.textures.push_back({ 1, 32, 16, NativeDrawReplayTextureFormat::Rgba8 });
        frame.textures.push_back({ 2, 32, 16, NativeDrawReplayTextureFormat::Rgba8 });
        const std::array<std::uint32_t, 2> heights{ 180, 40 };
        for (std::uint64_t index = 0; index < 2; ++index)
        {
            NativeRenderFramePass pass;
            pass.target = { 32, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8 };
            pass.clears.push_back(mrt::colorClear({ 0, 0, 32, 16 }, 1, color));
            pass.draws.push_back(textured(heights[index], std::uint8_t(color[0] * 255)));
            NativeRenderFrameResolve resolve;
            resolve.textureId = index + 1;
            resolve.width     = 32;
            resolve.height    = pf::kH;
            pass.resolves.push_back(resolve);
            frame.passes.push_back(std::move(pass));
        }
        frame.surfaces.push_back({ 1, key, 0, 0, 0, pf::kW, pf::kH });
        frame.surfaces.push_back({ 2, key, 0, secondX, 0, pf::kW, pf::kH });
        return frame;
    };
    const auto run = [&](const char* name, const NativeRenderFrame& frame)
    {
        const auto before = rig.executor->Stats().batchSplits;
        rig.Run(name, frame);
        UNSCOPED_INFO(name << ": the frame must have split");
        CHECK(rig.executor->Stats().batchSplits > before);
    };

    run("first version", frameOf(kSurface, { 0.9F, 0.2F, 0.1F, 1 }, 32));
    const auto first = Consumed(rig, "consumer of the first version", Consume(kSurface, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8));

    // The second tile does not fit its surface: the frame fails after its first list was queued.
    const auto before = rig.executor->Stats();
    const auto failed = rig.executor->Execute(PlumeOf(frameOf(kSurface, { 0.1F, 0.3F, 0.9F, 1 }, 60)), {});
    CHECK(!failed.submitted);
    CHECK(failed.error.find("does not fit its stored texture") != std::string::npos);
    CHECK(rig.executor->Stats().batchSplits > before.batchSplits);
    rig.Drain();
    const auto after = Consumed(rig, "consumer after the failed frame", Consume(kSurface, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8));
    UNSCOPED_INFO("the failed frame's tiles did not reach the stored surface");
    CHECK(after == first);

    run("second version", frameOf(kSurface, { 0.1F, 0.3F, 0.9F, 1 }, 32));
    const auto second = Consumed(rig, "consumer of the second version", Consume(kSurface, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8));
    UNSCOPED_INFO("the same frame with a valid placement does replace the surface");
    CHECK(second != first);
}

TEST_CASE("native_plume_resolve_surface_storage_unbounded_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    // The resident vertex and index chunks stay off, as when the store was bounded by their footprint.
    NativePlumeExecutorOptions options;
    options.vertexResidency = false;
    options.indexResidency  = false;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");

    const auto assemble = [](std::uint64_t key)
    {
        auto frame = TileFrame(32, 16, { 0.3F, 0.6F, 0.9F, 1 }, { 0.9F, 0.6F, 0.3F, 1 });
        frame.surfaces.push_back({ 1, key, 0, 0, 0, pf::kW, pf::kH });
        return frame;
    };

    // Version-store bytes counted past the former 512 MiB bound refuse nothing.
    constexpr std::uint64_t kCounted = std::uint64_t(768) << 20;
    rig.executor->SeamVersionTextureBytes(kCounted);
    CHECK(rig.executor->Stats().versionTextureBytes >= kCounted);
    UNSCOPED_INFO("surfaces are stored one after another beside 768 MiB of counted bytes");
    for (std::uint64_t key = 1; key <= 5; ++key)
        rig.Run("a surface", assemble(key));
    CHECK(rig.executor->Stats().surfacesStored == 5);
    auto adopted = TileFrame(32, 16, { 0.3F, 0.6F, 0.9F, 1 }, { 0.9F, 0.6F, 0.3F, 1 });
    adopted.surfaces.push_back({ 1, 6, 0, 0, 0, 0, 0 });
    rig.Run("a resolved texture adopted as a sixth surface", adopted);
    CHECK(rig.executor->Stats().surfacesStored == 6);

    UNSCOPED_INFO("a surface stored again replaces the first, and a release leaves the others");
    rig.Run("first surface again", assemble(1));
    auto release = TileFrame(32, 16, { 0.3F, 0.6F, 0.9F, 1 }, { 0.9F, 0.6F, 0.3F, 1 });
    release.releasedSurfaces.push_back(1);
    rig.Run("the first surface released", release);
    // The other stored surfaces still import.
    rig.Run("the second surface imports", Consume(2, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8));
    rig.Run("the fifth surface imports", Consume(5, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8));
}

// Prefix chains, resumed attachments, retained textures and colour-source
// passes: frames shaped as the frame assembler builds them (identity
// attachments with presented and off-screen passes, a retained frame that
// returns nothing but its keyed textures, a terminal that continues the
// packets), built by hand because the assembler needs the guest's draw state.
// Each runs through the raw executor and the Plume executor.
namespace
{

constexpr std::uint64_t kKeyBase = 7100;

const NativeRenderFramePass::Target kPresentedTarget{ pf::kW, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8, 0 };
const NativeRenderFramePass::Target kOffscreenTarget{ 32, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8, 0x100 };

NativeRenderFrameResolve WholeResolve(std::uint64_t texture, std::uint32_t width)
{
    NativeRenderFrameResolve resolve;
    resolve.textureId = texture;
    resolve.width     = width;
    resolve.height    = pf::kH;
    return resolve;
}

struct Chain
{
    // Each packet is one preserved attachment chain, as the raw executor admits them.
    std::vector<NativeRenderFrame> packets;
    NativeRenderFrame              tail;
};

// Packet: a presented pass cleared in two patches, then an off-screen pass of
// another extent that resolves texture 7. Tail: the presented pass resumed with
// one more patch and resolved to texture 1, then an off-screen pass that copies
// the prefix's texture 7 into texture 2.
Chain ResumeChain(std::uint64_t keyOne, std::uint64_t keyTwo)
{
    Chain chain;
    chain.packets.resize(2);
    chain.packets[0].identityAttachments = chain.packets[1].identityAttachments = true;
    chain.packets[1].textures.push_back({ 7, 32, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
    NativeRenderFramePass presented;
    presented.target    = kPresentedTarget;
    presented.presented = true;
    presented.clears.push_back(mrt::colorClear({ 0, 0, 64, 16 }, 1, { 0.2F, 0.4F, 0.6F, 0.8F }));
    presented.clears.push_back(mrt::colorClear({ 5, 3, 41, 12 }, 1, { 0.9F, 0.1F, 0.5F, 0.3F }));
    NativeRenderFramePass side;
    side.target = kOffscreenTarget;
    side.clears.push_back(mrt::colorClear({ 0, 0, 32, 16 }, 1, { 0.7F, 0.2F, 0.1F, 1.0F }));
    side.clears.push_back(mrt::colorClear({ 8, 4, 30, 10 }, 1, { 0.1F, 0.8F, 0.4F, 1.0F }));
    side.resolves.push_back(WholeResolve(7, 32));
    chain.packets[0].passes = { presented };
    chain.packets[1].passes = { side };

    chain.tail.identityAttachments   = true;
    chain.tail.continuedPrefixPasses = 2;
    chain.tail.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8, keyOne });
    chain.tail.textures.push_back({ 2, 32, pf::kH, NativeDrawReplayTextureFormat::Rgba8, keyTwo });
    NativeRenderFramePass resumed;
    resumed.target            = kPresentedTarget;
    resumed.presented         = true;
    resumed.resumeAttachments = true;
    resumed.clears.push_back(mrt::colorClear({ 30, 6, 60, 14 }, 1, { 0.3F, 0.9F, 0.7F, 1.0F }));
    resumed.resolves.push_back(WholeResolve(1, pf::kW));
    chain.tail.passes.push_back(std::move(resumed));
    chain.tail.passes.push_back(CopyPass(7, 32, pf::kH, NativeDrawReplayTextureFormat::Rgba8, 2, 32));
    return chain;
}

// A frame as the raw executor reads its output texture back, and as the Plume
// executor keeps it: retained, returning nothing.
NativeRenderFrame ForRaw(NativeRenderFrame frame, std::uint64_t output)
{
    frame.outputTextureId = output;
    frame.retainOnly = frame.returnRawOutput = true;
    return frame;
}

NativeRenderFrame ForPlumeRetained(NativeRenderFrame frame, std::uint64_t output = 0)
{
    frame.outputTextureId = output;
    frame.retainOnly      = true;
    return frame;
}

NativeDrawReplayResult RawChainRun(RawRenderer& raw, std::vector<NativeRenderFrame> packets, NativeRenderFrame tail)
{
    for (auto& packet : packets)
    {
        std::string error;
        const bool  recorded = (&packet == &packets.front()) ? raw.renderer.RecordRenderFramePrefix(std::move(packet), error) : raw.renderer.AppendRenderFramePasses(std::move(packet), error);
        INFO("raw prefix: " + error);
        REQUIRE(recorded);
    }
    return raw.renderer.SubmitRenderFrame(std::move(tail));
}

Words RawWords(const NativeDrawReplayResult& result, std::uint32_t width, std::uint32_t height)
{
    INFO("raw frame: " + result.error);
    REQUIRE(result.success);
    REQUIRE(result.rawRowPitch >= width * 4);
    Words words(std::size_t(width) * height);
    for (std::uint32_t y = 0; y < height; ++y)
        std::memcpy(words.data() + std::size_t(y) * width, result.rawOutput.data() + std::size_t(y) * result.rawRowPitch, std::size_t(width) * 4);
    return words;
}

Words ReadRetained(Rig& rig, std::uint64_t key, std::uint32_t width, std::uint32_t height)
{
    rig.Drain();
    auto* const texture = const_cast<RenderTexture*>(rig.executor->RetainedTexture(key));
    REQUIRE(texture);
    const std::uint32_t pitch    = (width * 4 + 255) / 256 * 256;
    auto                readback = rig.device->createBuffer(RenderBufferDesc::ReadbackBuffer(std::uint64_t(pitch) * height));
    REQUIRE(readback);
    auto list = rig.executor->Queue().createCommandList();
    REQUIRE(list);
    NativePlumeCopyRecorder copies(*list);
    list->begin();
    copies.TransitionTexture({ texture }, NativeTextureUse::ShaderRead, NativeTextureUse::CopySource);
    copies.CopyTextureToBuffer({ { texture }, { readback.get() }, { 0, width, height, 1, pitch, NativeTextureFormat::Rgba8 }, 0, 0, 0 });
    copies.TransitionTexture({ texture }, NativeTextureUse::CopySource, NativeTextureUse::ShaderRead);
    list->end();
    auto fence = rig.device->createCommandFence();
    REQUIRE(fence);
    const RenderCommandList* raw = list.get();
    REQUIRE(rig.executor->Queue().executeCommandListsChecked(&raw, 1, nullptr, 0, nullptr, 0, fence.get()).status == RenderSubmitStatus::SUBMITTED);
    REQUIRE(rig.executor->Queue().waitForCommandFence(fence.get(), 60ULL * 1000000000ULL).status == RenderWaitStatus::SIGNALED);
    Words       words(std::size_t(width) * height);
    const auto* bytes = static_cast<const std::uint8_t*>(readback->map());
    REQUIRE(bytes);
    for (std::uint32_t y = 0; y < height; ++y)
        std::memcpy(words.data() + std::size_t(y) * width, bytes + std::size_t(y) * pitch, std::size_t(width) * 4);
    readback->unmap();
    return words;
}

void RequireNonUniform(const std::string& name, const Words& words)
{
    UNSCOPED_INFO(name << ": the raw image must not be uniform");
    CHECK(std::any_of(words.begin(), words.end(), [&](std::uint32_t word)
                      {
                          return word != words.front();
                      }));
}

void RequireSameWords(const std::string& name, const Words& expected, const Words& actual, std::uint32_t width)
{
    std::string first;
    const auto  count = Mismatches(expected, actual, first, width);
    UNSCOPED_INFO(name << ": the retained texture differs from the raw executor in " << count << " words" << first);
    CHECK(count == 0);
}

const auto kExpectSuccess = [](const NativePlumeFrameOutcome& outcome)
{
    CHECK(outcome.success);
};

void PlumePackets(Rig& rig, const Chain& chain)
{
    for (const auto& packet : chain.packets)
    {
        const auto prefix = rig.executor->ExecutePrefix(packet, {});
        INFO("plume prefix: " + prefix.error);
        REQUIRE(prefix.submitted);
    }
}

// Runs the packets, then the tail, through the Plume executor.
NativePlumeSubmission PlumeChainRun(Rig& rig, const Chain& chain, std::uint64_t output = 0)
{
    for (const auto& packet : chain.packets)
    {
        const auto prefix = rig.executor->ExecutePrefix(packet, kExpectSuccess);
        INFO("plume prefix: " + prefix.error);
        REQUIRE(prefix.submitted);
        REQUIRE(rig.executor->PrefixOpen());
    }
    return rig.executor->Execute(ForPlumeRetained(chain.tail, output), kExpectSuccess);
}

// The frame fails in the shared validation or an earlier check of the raw
// executor, whose words differ from the Plume executor's backstop for a caller
// that skipped them; each is asserted by its own exact text.
void RequireBackstopText(const std::string& name, const std::string& plumeText, const std::string& rawText, const std::string& text, const std::string& rawExpected)
{
    INFO(name << ": plume '" << plumeText << "', raw '" << rawText << "'");
    CHECK(plumeText.find(text) != std::string::npos);
    CHECK(rawText.find(rawExpected) != std::string::npos);
}

// Both executors refuse with the same words.
void RequireSameText(const std::string& name, const std::string& plumeText, const std::string& rawText, const std::string& text)
{
    INFO(name << ": plume '" << plumeText << "', raw '" << rawText << "'");
    CHECK(plumeText.find(text) != std::string::npos);
    CHECK(rawText.find(text) != std::string::npos);
}

// A frame of one pass that clears a patch over a background and resolves the
// whole target to texture 1, with the key that retains it.
NativeRenderFrame Producer(std::uint64_t key, std::uint32_t width, std::array<float, 4> color)
{
    NativeRenderFrame frame;
    frame.textures.push_back({ 1, width, pf::kH, NativeDrawReplayTextureFormat::Rgba8, key });
    NativeRenderFramePass pass;
    pass.target = { width, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8 };
    pass.clears.push_back(mrt::colorClear({ 0, 0, std::int32_t(width), 16 }, 1, color));
    pass.clears.push_back(mrt::colorClear({ 3, 2, std::int32_t(width - 4), 12 }, 1, { 0.9F, 0.3F, 0.1F, 1.0F }));
    pass.resolves.push_back(WholeResolve(1, width));
    frame.passes.push_back(std::move(pass));
    return frame;
}

// A frame that imports a texture by key and copies it into texture 6, retained under outKey.
NativeRenderFrame Importer(std::uint64_t key, std::uint32_t width, std::uint32_t height, std::uint64_t outKey, std::shared_ptr<const NativeRenderFrameTextureVersion> version = {})
{
    NativeRenderFrame        frame;
    NativeRenderFrameTexture imported{ 5, width, height, NativeDrawReplayTextureFormat::Rgba8, key, true };
    imported.producerVersion = std::move(version);
    frame.textures.push_back(imported);
    frame.textures.push_back({ 6, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8, outKey });
    frame.passes.push_back(CopyPass(5, width, height, NativeDrawReplayTextureFormat::Rgba8, 6, pf::kW));
    return frame;
}

} // namespace

TEST_CASE("native_plume_executor_prefix_resume_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;

    // The resumed presented pass keeps the packet's two patches under its own; the
    // off-screen texture the packet resolved is sampled by the tail.
    const std::array<std::pair<std::uint64_t, std::uint32_t>, 2> outputs{ { { 1, pf::kW }, { 2, 32 } } };
    for (const auto& [output, width] : outputs)
    {
        const std::string name     = "tail output " + std::to_string(output);
        auto              forRaw   = ResumeChain(kKeyBase + 1, kKeyBase + 2);
        const auto        expected = RawWords(RawChainRun(raw, forRaw.packets, ForRaw(forRaw.tail, output)), width, pf::kH);
        RequireNonUniform(name, expected);

        const auto chain = ResumeChain(kKeyBase + 1, kKeyBase + 2);
        const auto tail  = PlumeChainRun(rig, chain, output);
        INFO(name << ": " << tail.error);
        REQUIRE(tail.submitted);
        CHECK(!rig.executor->PrefixOpen());
        RequireSameWords(name, expected, ReadRetained(rig, kKeyBase + output, width, pf::kH), width);
    }
    CHECK(rig.executor->RetainedCount() == 2);

    // A tail with no chain, a count that is not the chain's, a terminal that is
    // not a tail and one with another attachment identity: the raw executor's texts.
    {
        const auto chain   = ResumeChain(0, 0);
        const auto plumed  = rig.executor->Execute(chain.tail, {});
        const auto rawText = RawRenderer().renderer.SubmitRenderFrame(ForRaw(chain.tail, 1)).error;
        CHECK(!plumed.submitted);
        RequireSameText("a tail without a chain", plumed.error, rawText, "native terminal continues a prefix the renderer does not hold");
    }
    {
        auto chain                    = ResumeChain(0, 0);
        auto counted                  = chain.tail;
        counted.continuedPrefixPasses = 1;
        PlumePackets(rig, chain);
        const auto plumed  = rig.executor->Execute(counted, {});
        const auto rawText = RawChainRun(*std::make_unique<RawRenderer>(), chain.packets, ForRaw(counted, 1)).error;
        CHECK(!plumed.submitted);
        CHECK(!rig.executor->PrefixOpen());
        RequireSameText("a tail of another count", plumed.error, rawText, "native terminal does not continue this prefix chain");
    }
    {
        auto chain = ResumeChain(0, 0);
        PlumePackets(rig, chain);
        auto       standalone = Producer(0, pf::kW, { 0.2F, 0.4F, 0.6F, 0.8F });
        const auto plumed     = rig.executor->Execute(standalone, {});
        const auto rawText    = RawChainRun(*std::make_unique<RawRenderer>(), chain.packets, ForRaw(standalone, 1)).error;
        CHECK(!plumed.submitted);
        RequireBackstopText("a terminal that is not a tail", plumed.error, rawText, "terminal native graph must continue the recorded prefix as a tail", "producer frame requires a retained output without presentation or gamma readback");
    }
    {
        auto chain                = ResumeChain(0, 0);
        auto other                = chain.tail;
        other.identityAttachments = false;
        PlumePackets(rig, chain);
        const auto plumed  = rig.executor->Execute(other, {});
        const auto rawText = RawChainRun(*std::make_unique<RawRenderer>(), chain.packets, ForRaw(other, 1)).error;
        CHECK(!plumed.submitted);
        RequireBackstopText("a tail of another identity", plumed.error, rawText, "terminal native graph changed its attachment identity", "render frame chain changed its attachment identity");
    }
    {
        // The packet leaves no presented attachments to resume.
        auto chain = ResumeChain(0, 0);
        chain.packets.erase(chain.packets.begin());
        chain.tail.continuedPrefixPasses = 1;
        PlumePackets(rig, chain);
        const auto plumed  = rig.executor->Execute(chain.tail, {});
        const auto rawText = RawChainRun(*std::make_unique<RawRenderer>(), chain.packets, ForRaw(chain.tail, 1)).error;
        CHECK(!plumed.submitted);
        RequireBackstopText("a resume with nothing to resume", plumed.error, rawText, "native resume found no presented attachments", "render frame cannot resume incompatible or absent presented attachments");
    }
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_executor_retained_imports_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;

    const std::uint64_t key = kKeyBase + 10, outKey = kKeyBase + 11;
    const auto          producer = Producer(key, pf::kW, { 0.2F, 0.4F, 0.6F, 0.8F });

    // A texture one frame retains is imported by the next, which copies it out.
    {
        raw.Run(ForRaw(producer, 1));
        const auto expected = raw.Run(ForRaw(Importer(key, pf::kW, pf::kH, outKey), 6));
        RequireNonUniform("an import of a retained texture", expected);
        const auto first = rig.executor->Execute(ForPlumeRetained(producer, 1), kExpectSuccess);
        INFO(first.error);
        REQUIRE(first.submitted);
        rig.Drain();
        CHECK(rig.executor->RetainedCount() == 1);
        const auto before = rig.executor->Stats();
        const auto second = rig.executor->Execute(ForPlumeRetained(Importer(key, pf::kW, pf::kH, outKey), 6), kExpectSuccess);
        INFO(second.error);
        REQUIRE(second.submitted);
        CHECK(rig.executor->Stats().importsFromRetained == before.importsFromRetained + 1);
        RequireSameWords("an import of a retained texture", expected, ReadRetained(rig, outKey, pf::kW, pf::kH), pf::kW);
        // The set the latest frame completed replaced the first, and holds its imports again.
        CHECK(rig.executor->RetainedTexture(key) != nullptr);
        CHECK(rig.executor->RetainedCount() == 2);
    }

    // A frame that keeps another key replaces the set, and the key is gone: not completed.
    {
        raw.Run(ForRaw(Producer(kKeyBase + 13, pf::kW, { 0.5F, 0.4F, 0.3F, 1.0F }), 1));
        REQUIRE(rig.executor->Execute(ForPlumeRetained(Producer(kKeyBase + 13, pf::kW, { 0.5F, 0.4F, 0.3F, 1.0F }), 1), kExpectSuccess).submitted);
        rig.Drain();
        CHECK(rig.executor->RetainedCount() == 1);
        CHECK(rig.executor->RetainedTexture(key) == nullptr);
        const auto plumed  = rig.executor->Execute(ForPlumeRetained(Importer(key, pf::kW, pf::kH, outKey), 6), {});
        const auto rawText = raw.renderer.SubmitRenderFrame(ForRaw(Importer(key, pf::kW, pf::kH, outKey), 6)).error;
        CHECK(!plumed.submitted);
        RequireSameText("an import that is not completed", plumed.error, rawText, "native texture import has no matching completed producer version");
    }

    // A producer completed, but of another size.
    {
        raw.Run(ForRaw(producer, 1));
        const auto first = rig.executor->Execute(ForPlumeRetained(producer, 1), kExpectSuccess);
        REQUIRE(first.submitted);
        rig.Drain();
        const auto plumed  = rig.executor->Execute(ForPlumeRetained(Importer(key, 32, pf::kH, outKey), 6), {});
        const auto rawText = raw.renderer.SubmitRenderFrame(ForRaw(Importer(key, 32, pf::kH, outKey), 6)).error;
        CHECK(!plumed.submitted);
        RequireSameText("an import of the wrong size", plumed.error, rawText, "native texture import has no matching completed producer version");
    }

    // A frame that does not use an import that fails records, as in the raw executor.
    {
        auto unused = Producer(kKeyBase + 12, pf::kW, { 0.5F, 0.4F, 0.3F, 1.0F });
        unused.textures.push_back({ 9, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8, kKeyBase + 99, true });
        const auto plumed = rig.executor->Execute(ForPlumeRetained(unused, 1), kExpectSuccess);
        INFO(plumed.error);
        CHECK(plumed.submitted);
        rig.Drain();
    }

    // A version from the raw executor is no proof here: only a frame of its own
    // queue can make one. Another raw renderer refuses it with the same words.
    {
        std::string                              error;
        std::shared_ptr<NativeRenderFrameTicket> ticket;
        REQUIRE(raw.renderer.QueueRenderFrame(ForRaw(producer, 1), ticket, error));
        REQUIRE(ticket->Completion().wait_for(std::chrono::seconds(60)) == std::future_status::ready);
        const auto version = ticket->Export(key);
        REQUIRE(version);
        const auto plumed = rig.executor->Execute(ForPlumeRetained(Importer(key, pf::kW, pf::kH, outKey, version), 6), {});
        CHECK(!plumed.submitted);
        RawRenderer other;
        const auto  rawText = other.renderer.SubmitRenderFrame(ForRaw(Importer(key, pf::kW, pf::kH, outKey, version), 6)).error;
        RequireSameText("a producer version of another queue", plumed.error, rawText, "native texture import has no exact same-queue producer proof");
    }
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_executor_color_source_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    if (!Enabled())
        SKIP("Set REREVVED_TEST_NATIVE_D3D12=1 to compare against the raw executor");
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    RawRenderer raw;

    // Pass 1 paints, pass 2 starts from the bytes of pass 1's slot 0 under another
    // EDRAM base (or another 32-bit format), then clears a patch of its own.
    const auto build = [](NativeDrawReplayTargetFormat sourceFormat, bool patch)
    {
        NativeRenderFrame frame;
        frame.textures.push_back({ 1, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
        NativeRenderFramePass source;
        source.target = { pf::kW, pf::kH, 1, sourceFormat, 0 };
        source.clears.push_back(mrt::colorClear({ 0, 0, 64, 16 }, 1, { 0.2F, 0.4F, 0.6F, 0.8F }));
        source.clears.push_back(mrt::colorClear({ 5, 3, 41, 12 }, 1, { 0.9F, 0.1F, 0.5F, 0.3F }));
        NativeRenderFramePass aliased;
        aliased.target          = { pf::kW, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8, 0x80 };
        aliased.colorSourcePass = 1;
        if (patch)
            aliased.clears.push_back(mrt::colorClear({ 30, 6, 60, 14 }, 1, { 0.3F, 0.9F, 0.7F, 1.0F }));
        aliased.resolves.push_back(WholeResolve(1, pf::kW));
        frame.passes = { std::move(source), std::move(aliased) };
        return frame;
    };
    CompareFrame(rig, raw, "colour source with a patch", build(NativeDrawReplayTargetFormat::Rgba8, true), 1);
    CompareFrame(rig, raw, "colour source restored whole", build(NativeDrawReplayTargetFormat::Rgba8, false), 1);
    CompareFrame(rig, raw, "colour source of another format", build(NativeDrawReplayTargetFormat::Rg16Snorm, true), 1);

    // A source pass that is not 32 bit single sample has no bytes to give.
    auto refused                         = build(NativeDrawReplayTargetFormat::Rgba8, true);
    refused.passes[0].target.sampleCount = 4;
    refused.passes[1].target.sampleCount = 4;
    const auto  plumed                   = rig.executor->Execute(PlumeOf(refused), {});
    std::string rawText;
    {
        std::string error;
        auto        valid = Retained(refused, 1);
        if (ValidateNativeRenderFrame(valid, error))
            rawText = raw.renderer.SubmitRenderFrame(std::move(valid)).error;
        else
            rawText = error;
    }
    CHECK(!plumed.submitted);
    RequireBackstopText("a multisampled colour source", plumed.error, rawText, "native color alias requires a single-sample 32-bit color format", "render frame color alias requires an earlier single-sample source");
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(!rig.executor->Lost());
}

namespace
{

// A frame of one pass that resolves its target to one texture per key, each
// retained under it; imports of other keys ride along as the assembler's do.
NativeRenderFrame Keyed(const std::vector<std::uint64_t>& keys, const std::vector<std::uint64_t>& imports = {})
{
    NativeRenderFrame     frame;
    NativeRenderFramePass pass;
    pass.target = { pf::kW, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8 };
    pass.clears.push_back(mrt::colorClear({ 0, 0, std::int32_t(pf::kW), 16 }, 1, { 0.2F, 0.5F, 0.7F, 1.0F }));
    pass.clears.push_back(mrt::colorClear({ 5, 3, 41, 12 }, 1, { 0.9F, 0.3F, 0.1F, 1.0F }));
    std::uint64_t id = 1;
    for (const auto key : keys)
    {
        frame.textures.push_back({ id, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8, key });
        pass.resolves.push_back(WholeResolve(id, pf::kW));
        ++id;
    }
    for (const auto key : imports)
        frame.textures.push_back({ 20 + key, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8, key, true });
    frame.passes.push_back(std::move(pass));
    return frame;
}

} // namespace

TEST_CASE("native_plume_executor_retained_storage_unbounded_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    NativePlumeExecutorOptions options;
    options.vertexResidency = false;
    options.indexResidency  = false;
    Rig rig;
    if (!rig.Open(options))
        SKIP("no D3D12 device is present");
    const auto run = [&](const char* name, NativeRenderFrame frame)
    {
        const auto result = rig.executor->Execute(ForPlumeRetained(std::move(frame)), kExpectSuccess);
        INFO(name << ": " << result.error);
        REQUIRE(result.submitted);
        rig.Drain();
    };

    // Version-store bytes counted past the former 512 MiB bound evict and refuse nothing.
    rig.executor->SeamVersionTextureBytes(std::uint64_t(768) << 20);
    run("one retained texture", Keyed({ kKeyBase + 40 }));
    CHECK(rig.executor->RetainedCount() == 1);
    run("three retained textures", Keyed({ kKeyBase + 41, kKeyBase + 42, kKeyBase + 43 }));
    CHECK(rig.executor->RetainedCount() == 3);

    // An import is the same texture as the retained one; the frame holds it, so it stays.
    run("a lone retained texture", Keyed({ kKeyBase + 46 }));
    run("an import and two new textures", Keyed({ kKeyBase + 47, kKeyBase + 48 }, { kKeyBase + 46 }));
    CHECK(rig.executor->RetainedTexture(kKeyBase + 46) != nullptr);
    CHECK(rig.executor->RetainedTexture(kKeyBase + 47) != nullptr);
    CHECK(rig.executor->RetainedTexture(kKeyBase + 48) != nullptr);

    run("a frame that retains nothing", Producer(0, pf::kW, { 0.2F, 0.4F, 0.6F, 0.8F }));
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_executor_shared_depth_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    // Two passes of one extent whose colour formats differ, both with a depth clear,
    // are two colour sets over the one depth image the raw executor keeps per extent.
    NativeRenderFrame frame;
    for (const auto format : { NativeDrawReplayTargetFormat::Rgba8, NativeDrawReplayTargetFormat::Rg16Snorm })
    {
        NativeRenderFramePass pass;
        pass.target = { pf::kW, pf::kH, 1, format };
        pass.clears.push_back(mrt::colorClear({ 0, 0, std::int32_t(pf::kW), 16 }, 1, { 0.2F, 0.5F, 0.7F, 1.0F }));
        NativeRenderFramePass::Clear depth;
        depth.rectangle  = { 0, 0, std::int32_t(pf::kW), 16 };
        depth.depth      = true;
        depth.depthValue = 0.5F;
        pass.clears.push_back(depth);
        frame.passes.push_back(std::move(pass));
    }
    const auto before = rig.executor->Stats();
    const auto result = rig.executor->Execute(frame, kExpectSuccess);
    INFO(result.error);
    REQUIRE(result.submitted);
    rig.Drain();
    // Eight colour slots and one depth image.
    CHECK(rig.executor->Stats().texturesTaken == before.texturesTaken + 9);
}

TEST_CASE("native_plume_executor_rejected_output_keeps_retained_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    bool                                            refuse = true;
    std::vector<std::shared_ptr<NativeOutputLease>> leases;
    rig.executor->SetOutputPublisher(
        [&](NativeOutputHandle, NativeOutputCompletion) -> std::shared_ptr<NativeOutputLease>
        {
            if (refuse)
                return nullptr;
            auto lease = std::make_shared<NativeOutputLease>(leases.size() + 1);
            leases.push_back(lease);
            return lease;
        });
    const std::uint64_t first = kKeyBase + 60, second = kKeyBase + 61;
    REQUIRE(rig.executor->Execute(ForPlumeRetained(Producer(first, pf::kW, { 0.2F, 0.4F, 0.6F, 0.8F })), kExpectSuccess).submitted);
    rig.Drain();
    REQUIRE(rig.executor->RetainedTexture(first) != nullptr);

    // A presenting frame that also keeps a texture: its output is the 1280x720 texture 1.
    const auto presenting = [&]()
    {
        NativeRenderFrame frame;
        frame.returnGpuOutput = true;
        frame.outputTextureId = 1;
        frame.textures.push_back({ 1, 1280, 720, NativeDrawReplayTextureFormat::Rgba8 });
        frame.textures.push_back({ 2, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8, second });
        NativeRenderFramePass big;
        big.target = { 1280, 720, 1, NativeDrawReplayTargetFormat::Rgba8 };
        big.clears.push_back(mrt::colorClear({ 0, 0, 640, 360 }, 1, { 0.8F, 0.2F, 0.4F, 1.0F }));
        big.resolves.push_back(WholeResolve(1, 1280));
        NativeRenderFramePass patch;
        patch.target = { pf::kW, pf::kH, 1, NativeDrawReplayTargetFormat::Rgba8 };
        patch.clears.push_back(mrt::colorClear({ 0, 0, 40, 10 }, 1, { 0.1F, 0.9F, 0.3F, 1.0F }));
        patch.resolves.push_back(WholeResolve(2, pf::kW));
        frame.passes = { std::move(big), std::move(patch) };
        return frame;
    };
    bool outcome = true;
    auto submit  = rig.executor->Execute(presenting(), [&](const NativePlumeFrameOutcome& result)
                                         {
                                            outcome = result.success;
                                         });
    INFO(submit.error);
    REQUIRE(submit.submitted);
    rig.Drain();
    UNSCOPED_INFO("the presenter rejected the frame, and the raw executor replaces its retained set only after a successful publication");
    CHECK(!outcome);
    CHECK(rig.executor->RetainedTexture(first) != nullptr);
    CHECK(rig.executor->RetainedTexture(second) == nullptr);
    CHECK(rig.executor->RetainedCount() == 1);
    // The earlier set still serves an import.
    const auto imported = rig.executor->Execute(ForPlumeRetained(Importer(first, pf::kW, pf::kH, kKeyBase + 62)), kExpectSuccess);
    INFO(imported.error);
    CHECK(imported.submitted);
    rig.Drain();

    refuse  = false;
    outcome = false;
    submit  = rig.executor->Execute(presenting(), [&](const NativePlumeFrameOutcome& result)
                                    {
                                       outcome = result.success;
                                    });
    INFO(submit.error);
    REQUIRE(submit.submitted);
    rig.Drain();
    CHECK(outcome);
    CHECK(rig.executor->RetainedTexture(second) != nullptr);
    CHECK(rig.executor->RetainedTexture(first) == nullptr);
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(!rig.executor->Lost());
}

TEST_CASE("native_plume_executor_chain_surface_keys_gpu", "[ctest][native-plume-resolve][native_gpu][timeout-300]")
{
    Rig rig;
    if (!rig.Open())
        SKIP("no D3D12 device is present");
    // A packet that declares texture 7 and adopts it as a surface under key.
    const auto packet = [](std::uint64_t key)
    {
        NativeRenderFrame frame;
        frame.identityAttachments = true;
        frame.textures.push_back({ 7, pf::kW, pf::kH, NativeDrawReplayTextureFormat::Rgba8 });
        frame.surfaces.push_back({ 7, key, 0, 0, 0, 0, 0 });
        NativeRenderFramePass pass;
        pass.target    = kPresentedTarget;
        pass.presented = true;
        pass.clears.push_back(mrt::colorClear({ 0, 0, 64, 16 }, 1, { 0.2F, 0.4F, 0.6F, 0.8F }));
        pass.resolves.push_back(WholeResolve(7, pf::kW));
        frame.passes.push_back(std::move(pass));
        return frame;
    };
    const std::string refusalText = "one texture under two surface keys";

    // Two packets redeclare the texture and adopt it under different keys.
    REQUIRE(rig.executor->ExecutePrefix(packet(501), {}).submitted);
    auto result = rig.executor->ExecutePrefix(packet(502), {});
    CHECK(!result.submitted);
    CHECK(result.error.find(refusalText) != std::string::npos);
    CHECK(!rig.executor->PrefixOpen());

    // A packet that repeats its key is fine.
    REQUIRE(rig.executor->ExecutePrefix(packet(501), kExpectSuccess).submitted);
    REQUIRE(rig.executor->ExecutePrefix(packet(501), kExpectSuccess).submitted);
    // A terminal that names the chain's texture under another key.
    NativeRenderFrame tail;
    tail.identityAttachments   = true;
    tail.continuedPrefixPasses = 2;
    tail.surfaces.push_back({ 7, 503, 0, 0, 0, 0, 0 });
    NativeRenderFramePass pass;
    pass.target    = kPresentedTarget;
    pass.presented = true;
    pass.clears.push_back(mrt::colorClear({ 0, 0, 64, 16 }, 1, { 0.4F, 0.4F, 0.6F, 0.8F }));
    tail.passes.push_back(pass);
    result = rig.executor->Execute(tail, {});
    CHECK(!result.submitted);
    CHECK(result.error.find(refusalText) != std::string::npos);
    CHECK(!rig.executor->PrefixOpen());

    // The same key on the terminal is accepted.
    REQUIRE(rig.executor->ExecutePrefix(packet(501), kExpectSuccess).submitted);
    tail.continuedPrefixPasses = 1;
    tail.surfaces.back().key   = 501;
    result                     = rig.executor->Execute(tail, kExpectSuccess);
    INFO(result.error);
    CHECK(result.submitted);
    rig.Drain();
    CHECK(rig.executor->Drain(std::chrono::steady_clock::now() + std::chrono::seconds(30)));
    CHECK(!rig.executor->Lost());
}
