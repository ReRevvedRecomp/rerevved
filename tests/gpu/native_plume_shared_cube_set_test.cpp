// native_plume_shared_cube_set: on a real Plume D3D12 device, a texture table with no cube slot shares
// one cube descriptor set per batch and slot shape. The device is wrapped so every descriptor write is
// recorded; the cube set each table sees is compared slot by slot against the option off.

#include "gpu/d3d12/native_backend_formats.h"
#include "gpu/d3d12/native_gpu_timeline.h"
#include "gpu/plume/native_plume_copy_recorder.h"
#include "gpu/plume/native_plume_frame_resources.h"
#include "gpu/plume/native_plume_recorder.h"

#include "native_plume_backend_probe.h"

#include <Windows.h>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <vector>

namespace plume
{

std::unique_ptr<RenderInterface> CreateD3D12Interface();

}

namespace
{

using namespace rerevved::gpu;
using namespace plume;

// One descriptor as written: what the set was told, which is what a draw reads.
struct Written
{
    const RenderTexture*     texture = nullptr;
    RenderTextureLayout      layout  = RenderTextureLayout::SHADER_READ;
    const RenderTextureView* view    = nullptr;
};

// Forwards to a real set and records the writes. A set that is reused keeps its record of
// the writes made to it, and `writes` counts every one.
struct RecordingSet final : RenderDescriptorSet
{
    RecordingSet(std::unique_ptr<RenderDescriptorSet> inner, const std::map<const RenderTexture*, RenderTextureDesc>& known)
    : real(std::move(inner))
    , textures(known)
    {
    }

    void setBuffer(uint32_t index, const RenderBuffer* buffer, uint64_t size, const RenderBufferStructuredView* structured, const RenderBufferFormattedView* formatted) override
    {
        real->setBuffer(index, buffer, size, structured, formatted);
    }

    void setTexture(uint32_t index, const RenderTexture* texture, RenderTextureLayout layout, const RenderTextureView* view) override
    {
        ++writes;
        current[index] = { texture, layout, view };
        real->setTexture(index, texture, layout, view);
    }

    void setSampler(uint32_t index, const RenderSampler* sampler) override
    {
        real->setSampler(index, sampler);
    }

    void setAccelerationStructure(uint32_t index, const RenderAccelerationStructure* structure) override
    {
        real->setAccelerationStructure(index, structure);
    }

    std::unique_ptr<RenderDescriptorSet>                     real;
    const std::map<const RenderTexture*, RenderTextureDesc>& textures;
    std::map<uint32_t, Written>                              current;
    std::uint64_t                                            writes = 0;
};

// Every device call goes to the real device; sets come back wrapped.
struct RecordingDevice final : RenderDevice
{
    explicit RecordingDevice(RenderDevice& inner)
    : real(inner)
    {
    }

    std::unique_ptr<RenderDescriptorSet> createDescriptorSet(const RenderDescriptorSetDesc& desc) override
    {
        auto set = real.createDescriptorSet(desc);
        return set ? std::make_unique<RecordingSet>(std::move(set), textures) : nullptr;
    }

    std::unique_ptr<RenderShader> createShader(const void* data, uint64_t size, const char* entry, RenderShaderFormat format) override
    {
        return real.createShader(data, size, entry, format);
    }

    std::unique_ptr<RenderSampler> createSampler(const RenderSamplerDesc& desc) override
    {
        return real.createSampler(desc);
    }

    std::unique_ptr<RenderPipeline> createComputePipeline(const RenderComputePipelineDesc& desc) override
    {
        return real.createComputePipeline(desc);
    }

    std::unique_ptr<RenderPipeline> createGraphicsPipeline(const RenderGraphicsPipelineDesc& desc) override
    {
        return real.createGraphicsPipeline(desc);
    }

    std::unique_ptr<RenderPipeline> createRaytracingPipeline(const RenderRaytracingPipelineDesc& desc, const RenderPipeline* previous = nullptr) override
    {
        return real.createRaytracingPipeline(desc, previous);
    }

    std::unique_ptr<RenderCommandQueue> createCommandQueue(RenderCommandListType type) override
    {
        return real.createCommandQueue(type);
    }

    std::unique_ptr<RenderBuffer> createBuffer(const RenderBufferDesc& desc) override
    {
        return real.createBuffer(desc);
    }

    // What every texture was made as, so a descriptor can be told by the kind of texture it names.
    std::unique_ptr<RenderTexture> createTexture(const RenderTextureDesc& desc) override
    {
        auto texture = real.createTexture(desc);
        if (texture)
        {
            auto kept                = desc;
            kept.optimizedClearValue = nullptr;
            kept.castableFormats     = nullptr;
            textures[texture.get()]  = kept;
        }
        return texture;
    }

    std::unique_ptr<RenderAccelerationStructure> createAccelerationStructure(const RenderAccelerationStructureDesc& desc) override
    {
        return real.createAccelerationStructure(desc);
    }

    std::unique_ptr<RenderPool> createPool(const RenderPoolDesc& desc) override
    {
        return real.createPool(desc);
    }

    std::unique_ptr<RenderPipelineLayout> createPipelineLayout(const RenderPipelineLayoutDesc& desc) override
    {
        return real.createPipelineLayout(desc);
    }

    std::unique_ptr<RenderCommandFence> createCommandFence() override
    {
        return real.createCommandFence();
    }

    std::unique_ptr<RenderCommandSemaphore> createCommandSemaphore() override
    {
        return real.createCommandSemaphore();
    }

    std::unique_ptr<RenderFramebuffer> createFramebuffer(const RenderFramebufferDesc& desc) override
    {
        return real.createFramebuffer(desc);
    }

    std::unique_ptr<RenderQueryPool> createQueryPool(uint32_t count) override
    {
        return real.createQueryPool(count);
    }

    void setBottomLevelASBuildInfo(RenderBottomLevelASBuildInfo& info, const RenderBottomLevelASMesh* meshes, uint32_t count, bool fastBuild, bool fastTrace) override
    {
        real.setBottomLevelASBuildInfo(info, meshes, count, fastBuild, fastTrace);
    }

    void setTopLevelASBuildInfo(RenderTopLevelASBuildInfo& info, const RenderTopLevelASInstance* instances, uint32_t count, bool fastBuild, bool fastTrace) override
    {
        real.setTopLevelASBuildInfo(info, instances, count, fastBuild, fastTrace);
    }

    void setShaderBindingTableInfo(RenderShaderBindingTableInfo& info, const RenderShaderBindingGroups& groups, const RenderPipeline* pipeline, RenderDescriptorSet** sets, uint32_t count) override
    {
        real.setShaderBindingTableInfo(info, groups, pipeline, sets, count);
    }

    const RenderDeviceCapabilities& getCapabilities() const override
    {
        return real.getCapabilities();
    }

    const RenderDeviceDescription& getDescription() const override
    {
        return real.getDescription();
    }

    RenderSampleCounts getSampleCountsSupported(RenderFormat format) const override
    {
        return real.getSampleCountsSupported(format);
    }

    bool isDeviceLost() const override
    {
        return real.isDeviceLost();
    }

    bool beginCapture() override
    {
        return real.beginCapture();
    }

    bool endCapture() override
    {
        return real.endCapture();
    }

    RenderDevice&                                     real;
    std::map<const RenderTexture*, RenderTextureDesc> textures;
};

NativeTextureDesc SampledDesc(std::uint32_t size, NativeTextureFormat format = NativeTextureFormat::Rgba8, std::uint16_t slices = 1)
{
    NativeTextureDesc desc;
    desc.width     = size;
    desc.height    = size;
    desc.arraySize = slices;
    desc.format    = format;
    desc.usage     = kNativeTextureSampled | kNativeTextureCopyDest;
    return desc;
}

const RecordingSet* Recorded(const RenderDescriptorSet* set)
{
    return dynamic_cast<const RecordingSet*>(set);
}

// The shape of a set's slots, independent of which resources instance made its fillers: each
// slot is -1 when it is wholly null, else the number of the first slot of the same (texture,
// layout, view-is-null) triple. Two sets that a draw reads the same way have the same shape.
std::vector<int> Shape(const RecordingSet& set, std::uint32_t count)
{
    std::vector<int> shape;
    for (std::uint32_t slot = 0; slot < count; ++slot)
    {
        const auto found = set.current.find(slot);
        REQUIRE(found != set.current.end());
        const auto& value = found->second;
        if (!value.texture && !value.view)
        {
            shape.push_back(-1);
            continue;
        }
        int first = int(slot);
        for (std::uint32_t other = 0; other < slot; ++other)
        {
            const auto& candidate = set.current.at(other);
            if (candidate.texture == value.texture && candidate.layout == value.layout && (candidate.view == nullptr) == (value.view == nullptr))
            {
                first = int(other);
                break;
            }
        }
        shape.push_back(first);
    }
    return shape;
}

// What a slot reads as: the layout, whether it has a view, and the kind of texture it names (a
// null, a float or integer filler, or a cube differ here). The view's own description is made
// by the backend from the texture and cannot be seen through the set interface.
using Kind = std::vector<std::uint32_t>;

Kind KindOf(const RecordingSet& set, std::uint32_t slot)
{
    const auto& value = set.current.at(slot);
    Kind        kind  = { static_cast<std::uint32_t>(value.layout), value.view ? 1U : 0U, value.texture ? 1U : 0U };
    if (value.texture)
    {
        const auto found = set.textures.find(value.texture);
        REQUIRE(found != set.textures.end());
        const auto& desc = found->second;
        for (const auto field : { static_cast<std::uint32_t>(desc.dimension), desc.width, desc.height, desc.depth, desc.mipLevels, desc.arraySize, static_cast<std::uint32_t>(desc.format), static_cast<std::uint32_t>(desc.flags), static_cast<std::uint32_t>(desc.textureArrangement) })
            kind.push_back(field);
    }
    return kind;
}

struct Rig
{
    std::unique_ptr<RenderInterface>    iface;
    std::unique_ptr<RenderDevice>       device;
    std::unique_ptr<RecordingDevice>    recording;
    std::unique_ptr<RenderCommandQueue> queue;

    void Open()
    {
        iface = CreateD3D12Interface();
        REQUIRE(iface);
        device = iface->createDevice();
        REQUIRE(device);
        queue = device->createCommandQueue(RenderCommandListType::DIRECT);
        REQUIRE(queue);
        recording = std::make_unique<RecordingDevice>(*device);
    }

    std::unique_ptr<NativePlumeFrameResources> Resources(bool fillers, bool shared)
    {
        NativePlumeFrameResourcesOptions options;
        options.fillerViews   = fillers;
        options.sharedCubeSet = shared;
        auto created          = NativePlumeFrameResources::Create(*recording, *queue, options);
        REQUIRE(created.object);
        return std::move(created.object);
    }
};

} // namespace

TEST_CASE("native_plume_shared_cube_set_contents_gpu", "[ctest][native-plume-frame-resources][native_gpu][timeout-180]")
{
    if (!rerevved::tests::plume_probe::D3D12Present())
        SKIP("no D3D12 device is present");
    Rig rig;
    rig.Open();
    for (const bool fillers : { false, true })
    {
        INFO(std::format("filler views {}", fillers));
        auto baseline = rig.Resources(fillers, false);
        auto shared   = rig.Resources(fillers, true);

        auto plainTexture   = baseline->TakeTexture(SampledDesc(16), 0);
        auto cubeTexture    = baseline->TakeTexture(SampledDesc(16, NativeTextureFormat::Rgba8, 6), 0);
        auto integerTexture = baseline->TakeTexture(SampledDesc(16, NativeTextureFormat::R32Uint), 0);
        REQUIRE((plainTexture.texture && cubeTexture.texture && integerTexture.texture));
        NativePlumeTableSlot plainSlot;
        plainSlot.texture = plainTexture.texture.get();
        plainSlot.desc    = SampledDesc(16);
        NativePlumeTableSlot cubeSlot;
        cubeSlot.texture = cubeTexture.texture.get();
        cubeSlot.desc    = SampledDesc(16, NativeTextureFormat::Rgba8, 6);
        cubeSlot.cube    = true;
        // An integer slot: its cube set holds an integer filler with fillers, a null view without.
        NativePlumeTableSlot integerSlot;
        integerSlot.texture = integerTexture.texture.get();
        integerSlot.desc    = SampledDesc(16, NativeTextureFormat::R32Uint);
        auto swizzled       = plainSlot;
        swizzled.swizzle    = { 2, 1, 0, 3 };

        using Slots = std::vector<NativePlumeTableSlot>;
        // 0..: one slot, one slot again, two slots, a cube slot, an integer slot, the integer slot
        // again, a float slot with an integer slot behind it, the same pair again, a swizzled slot.
        const std::vector<Slots> sequence = {
            { plainSlot },
            { plainSlot },
            { plainSlot, plainSlot },
            { plainSlot, cubeSlot },
            { integerSlot },
            { integerSlot },
            { plainSlot, integerSlot },
            { plainSlot, integerSlot },
            { swizzled },
            { integerSlot, plainSlot },
        };

        const auto add = [&](NativePlumeFrameResources& resources)
        {
            std::vector<NativePlumeTables> sets;
            for (std::uint32_t index = 0; index < sequence.size(); ++index)
            {
                INFO(std::format("table {}", index));
                const auto added = resources.AddTable(sequence[index]);
                REQUIRE(added.id == index);
                NativeDrawPlan draw;
                draw.tableId = added.id;
                sets.push_back(resources.Tables(draw, 1));
            }
            return sets;
        };

        baseline->BeginBatch(0);
        shared->BeginBatch(0);
        const auto baseBefore   = baseline->Stats().viewDescriptors;
        const auto sharedBefore = shared->Stats().viewDescriptors;
        const auto baseSets     = add(*baseline);
        const auto sharedSets   = add(*shared);
        const auto baseWrites   = baseline->Stats().viewDescriptors - baseBefore;
        const auto sharedWrites = shared->Stats().viewDescriptors - sharedBefore;

        UNSCOPED_INFO("every slot of every table reads the same way with the option on and off");
        for (std::size_t index = 0; index < sequence.size(); ++index)
        {
            INFO(std::format("table {}", index));
            const auto  count      = static_cast<std::uint32_t>(sequence[index].size());
            const auto* baseView   = Recorded(baseSets[index].views);
            const auto* baseCube   = Recorded(baseSets[index].cubes);
            const auto* sharedView = Recorded(sharedSets[index].views);
            const auto* sharedCube = Recorded(sharedSets[index].cubes);
            REQUIRE((baseView && baseCube && sharedView && sharedCube));
            CHECK(Shape(*baseView, count) == Shape(*sharedView, count));
            CHECK(Shape(*baseCube, count) == Shape(*sharedCube, count));
            for (std::uint32_t slot = 0; slot < count; ++slot)
            {
                const auto& base = baseCube->current.at(slot);
                const auto& mine = sharedCube->current.at(slot);
                CHECK(base.layout == mine.layout);
                UNSCOPED_INFO("the texture each set names has the same format, dimension and flags: a float filler is not an integer one");
                CHECK(KindOf(*baseCube, slot) == KindOf(*sharedCube, slot));
                CHECK(KindOf(*baseView, slot) == KindOf(*sharedView, slot));
                // A cube slot names its own texture and a view of its own; every other slot is a
                // null or a filler, which the shape above tells apart.
                if (sequence[index][slot].cube)
                {
                    CHECK(base.texture == mine.texture);
                    CHECK((base.view != nullptr) == (mine.view != nullptr));
                }
            }
        }

        if (fillers)
        {
            UNSCOPED_INFO("an integer slot's cube entry is an integer filler, a float slot's a float one");
            const auto integerKind = KindOf(*Recorded(sharedSets[4].cubes), 0);
            const auto floatKind   = KindOf(*Recorded(sharedSets[0].cubes), 0);
            CHECK(integerKind != floatKind);
            CHECK(KindOf(*Recorded(sharedSets[6].cubes), 1) == integerKind);
            CHECK(KindOf(*Recorded(sharedSets[6].cubes), 0) == floatKind);
            CHECK(KindOf(*Recorded(sharedSets[9].cubes), 0) == integerKind);
            CHECK(KindOf(*Recorded(sharedSets[9].cubes), 1) == floatKind);
        }

        UNSCOPED_INFO("tables of one shape share a cube set; a cube slot, another count or other integer slots do not");
        CHECK(sharedSets[0].cubes == sharedSets[1].cubes);
        CHECK(sharedSets[4].cubes == sharedSets[5].cubes);
        CHECK(sharedSets[6].cubes == sharedSets[7].cubes);
        CHECK(sharedSets[3].cubes != sharedSets[0].cubes);
        CHECK(sharedSets[3].cubes != sharedSets[2].cubes);
        CHECK(sharedSets[2].cubes != sharedSets[0].cubes);
        if (fillers)
        {
            UNSCOPED_INFO("with fillers the integer slots are part of the shape");
            CHECK(sharedSets[4].cubes != sharedSets[0].cubes);
            CHECK(sharedSets[6].cubes != sharedSets[9].cubes);
            CHECK(sharedSets[8].cubes == sharedSets[0].cubes);
        }
        else
        {
            UNSCOPED_INFO("without fillers the cube set is a null per slot whatever the slot holds");
            CHECK(sharedSets[4].cubes == sharedSets[0].cubes);
            CHECK(sharedSets[8].cubes == sharedSets[0].cubes);
            CHECK(sharedSets[6].cubes == sharedSets[2].cubes);
            CHECK(sharedSets[9].cubes == sharedSets[2].cubes);
        }
        for (std::size_t first = 0; first < sequence.size(); ++first)
            for (std::size_t second = first + 1; second < sequence.size(); ++second)
            {
                CHECK(baseSets[first].cubes != baseSets[second].cubes);
                CHECK(sharedSets[first].views != sharedSets[second].views);
            }

        UNSCOPED_INFO("the shared run writes fewer descriptors; the baseline writes two per slot of every table");
        std::uint64_t slots = 0;
        for (const auto& table : sequence)
            slots += table.size();
        CHECK(baseWrites == 2 * slots);
        CHECK(sharedWrites < baseWrites);
        UNSCOPED_INFO("a shared cube set was written once per slot, when its first table was added");
        for (const auto* set : { sharedSets[0].cubes, sharedSets[2].cubes, sharedSets[3].cubes })
            CHECK(Recorded(set)->writes == Recorded(set)->current.size());

        UNSCOPED_INFO("a batch still in flight keeps its sets: the next batch does not rewrite them");
        shared->EndBatch(1);
        baseline->EndBatch(1);
        shared->BeginBatch(0);
        std::map<const RenderDescriptorSet*, std::uint64_t> before;
        for (const auto& table : sharedSets)
            if (const auto* recorded = Recorded(table.cubes))
                before[table.cubes] = recorded->writes;
        const auto next = add(*shared);
        for (std::size_t index = 0; index < sequence.size(); ++index)
        {
            INFO(std::format("table {} of the next batch", index));
            for (const auto& old : sharedSets)
            {
                CHECK(next[index].cubes != old.cubes);
                CHECK(next[index].views != old.views);
            }
        }
        for (const auto& [set, writes] : before)
            CHECK(Recorded(set)->writes == writes);
        CHECK(next[0].cubes == next[1].cubes);

        UNSCOPED_INFO("once the first batch completes its sets are reused, and a shared one is written again for its new batch");
        shared->EndBatch(2);
        shared->Reclaim(1);
        shared->BeginBatch(1);
        const auto third = add(*shared);
        CHECK(third[0].cubes == third[1].cubes);
        const auto* reused = Recorded(third[0].cubes);
        REQUIRE(reused);
        CHECK(reused->writes >= 2);
        CHECK(Shape(*reused, 1) == Shape(*Recorded(baseSets[0].cubes), 1));
        shared->AbandonBatch();
        shared->Reclaim(2);
        baseline->Reclaim(1);
    }
}
