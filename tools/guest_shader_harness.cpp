// Known limit: __fastfail and a fault before the exception filter is installed still
// reach Windows LocalDumps (WER), which only the registry can disable.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fmt/format.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "game_content.h"
#include "gpu/guest_d3d/guest_memory.h"
#include "gpu/offline/guest_shader_generator.h"

#include <rex/audio/audio_driver.h>
#include <rex/audio/audio_system.h>
#include <rex/crypto/sha256.h>
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/filesystem/vfs.h>
#include <rex/input/input_system.h>
#include <rex/kernel/init.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/string/utf8.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/gpu_plugin.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/system/xthread.h>

REXCVAR_DEFINE_STRING(shader_harness_out, "", "ShaderHarness", "Fresh output directory for HLSL, containers and summary.json");
REXCVAR_DEFINE_STRING(shader_harness_descriptors, "unlit", "ShaderHarness", "Comma-separated built-in descriptor names to generate in order; none skips them");
REXCVAR_DEFINE_STRING(shader_harness_generation, "direct", "ShaderHarness", "direct runs the material pass loop of 82383C90 per descriptor; stock calls the material generate slot 82383460; run takes nothing over, lets the guest continue to the limit and records every shader create (descriptor, NIF, GR2, prepared and passthrough options are refused)");
REXCVAR_DEFINE_BOOL(shader_harness_passthrough, false, "ShaderHarness", "Skip the descriptor batch and let the guest continue; library registrations are traced until the wall-clock limit");
REXCVAR_DEFINE_STRING(shader_harness_nif, "", "ShaderHarness", "Comma-separated FPK entry names of effect NIFs to load through the guest stream loader at takeover and generate from");
REXCVAR_DEFINE_STRING(shader_harness_light_rig, "", "ShaderHarness", "FPK entry name of the light rig NIF whose lights are attached to every loaded effect NIF");
REXCVAR_DEFINE_STRING(shader_harness_gr2, "", "ShaderHarness", "Comma-separated FPK entry names of GR2 models to load through the guest's own Granny loader (82E45078) and generate from");
REXCVAR_DEFINE_STRING(shader_harness_prepared, "", "ShaderHarness", "Also describe skinned geometry after renderer preparation: traversal runs the guest's 821D0C68 on each root, release calls 823A5A68 on each skin's first partition; empty keeps the fresh state only");
REXCVAR_DEFINE_INT32(shader_harness_limit_seconds, 120, "ShaderHarness", "Wall-clock limit before the process exits nonzero (run mode: exits 0 and writes its results when the guest was resumed before the limit); at most 120");

extern const rex::PPCImageInfo PPCImageConfig;

REX_EXTERN(__imp__sub_82E78808);
REX_EXTERN(__imp__sub_823809E0);
REX_EXTERN(sub_82361040);
REX_EXTERN(sub_823629F8);
REX_EXTERN(sub_8238F590);
REX_EXTERN(sub_8235DC90);
REX_EXTERN(sub_8235DB28);
REX_EXTERN(sub_821CAA40);
REX_EXTERN(sub_8238F508);
REX_EXTERN(sub_82353CC0);
REX_EXTERN(sub_8234B828);
REX_EXTERN(sub_8234BB98);
REX_EXTERN(sub_8236FAF8);
REX_EXTERN(__imp__sub_8257EE38);
REX_EXTERN(__imp__sub_8257EDC8);
REX_EXTERN(__imp__sub_8257EC58);
REX_EXTERN(__imp____savegprlr_27);
REX_EXTERN(__imp__sub_8238CB60);
REX_EXTERN(sub_82E45078);
REX_EXTERN(sub_821D0C68);
REX_EXTERN(sub_82381EF0);
REX_EXTERN(sub_823A5A68);
REX_EXTERN(__imp__sub_82C92950);
REX_EXTERN(__imp__sub_822DF8A0);

namespace
{

namespace offline = rerevved::offline;

constexpr uint32_t kRendererGlobal         = 0x82F8E270;
constexpr uint32_t kRendererMaterialOffset = 24;
constexpr uint32_t kMaterialVtable         = 0x82131788;
constexpr uint32_t kMaterialLibraryArray   = 928;
constexpr uint32_t kMaterialLibraryCount   = 934;
constexpr uint32_t kMaterialPolicyBytes    = 956;
constexpr uint32_t kGenerateShaderSlot     = 19;
constexpr uint32_t kTakeoverReturn         = 0x82E2E104;

constexpr uint32_t bit(uint32_t index)
{
    return 1u << index;
}

struct DescriptorSpec
{
    std::string_view        name;
    std::string_view        reason;
    std::array<uint32_t, 4> words;
};

constexpr std::array<DescriptorSpec, 3> kDescriptors = { {
    { "unlit",
      "No maps, no streams, lit bit clear (+4 b9: no texturing means unlit), no lights, no fog, no skin, no alpha test",
      { 0, 0, 0, 0 } },
    { "vertex_color_stream",
      "Unlit descriptor with the colour stream present (+4 b5); vertex colour source and mode bits stay clear",
      { bit(5), 0, 0, 0 } },
    { "alpha_test",
      "Unlit descriptor with alpha test and a nonzero function (+16 b30)",
      { 0, 0, 0, bit(30) } },
} };

struct Takeover
{
    std::atomic<bool>            armed{ true };
    std::atomic<std::thread::id> thread{};
};

Takeover takeover;

offline::GenerationMode generationMode = offline::GenerationMode::kDirect;

struct Outcome
{
    std::mutex              mutex;
    std::condition_variable changed;
    bool                    done = false;
    int                     code = 1;
    std::string             message;
};

Outcome outcome;

std::filesystem::path outputRoot;

void publish(int code, std::string message)
{
    std::lock_guard lock(outcome.mutex);
    if (outcome.done)
    {
        return;
    }
    outcome.done    = true;
    outcome.code    = code;
    outcome.message = std::move(message);
    outcome.changed.notify_all();
}

using offline::GuestCaller;
using offline::Accessible;
using offline::AddRef;
using offline::Hex32;
using offline::Hex64;
using offline::IsWellFormedUtf8;
using offline::JsonQuote;
using offline::Load16;
using offline::Load32;
using offline::Load8;
using offline::ReadBytes;
using offline::ReadCString;
using offline::RecordFailure;
using offline::ResolveFunction;

using ContainerSummary = offline::ContainerDigests;

constexpr size_t kMaxContainerBytes = offline::kMaxContainerBytes;

bool writeFile(const std::filesystem::path& path, const void* data, size_t size)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file)
    {
        return false;
    }
    file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    // Buffered data reaches the disk at close, so its failure shows only here.
    file.close();
    return !file.fail();
}

} // namespace

REX_HOOK_RAW(sub_8257EE38)
{
    offline::ObserveCompile(ctx, base, __imp__sub_8257EE38, offline::CompileEntry::kBuffer);
}

REX_HOOK_RAW(sub_8257EDC8)
{
    offline::ObserveCompile(ctx, base, __imp__sub_8257EDC8, offline::CompileEntry::kFile);
}

REX_HOOK_RAW(sub_8257EC58)
{
    offline::ObserveCompileCore(ctx, base, __imp__sub_8257EC58);
}

REX_HOOK_RAW(sub_8238CB60)
{
    offline::ObserveEmit(ctx, base, __imp__sub_8238CB60);
}

// The shader create calls 826945E8 (vertex) and 826944D8 (pixel) carry the title's
// census hooks, so they are observed one call deeper, at the register-save helper entered
// with the create's return address in r12 and the container pointer in r3.
constexpr uint32_t kVertexCreateSave = 0x826945F0;
constexpr uint32_t kPixelCreateSave  = 0x826944E0;

REX_HOOK_RAW(__savegprlr_27)
{
    if (generationMode != offline::GenerationMode::kRun)
    {
        __imp____savegprlr_27(ctx, base);
    }
    else if (ctx.lr == kVertexCreateSave)
    {
        offline::ObserveCreate(ctx, base, __imp____savegprlr_27, offline::CreateStage::kVertex);
    }
    else if (ctx.lr == kPixelCreateSave)
    {
        offline::ObserveCreate(ctx, base, __imp____savegprlr_27, offline::CreateStage::kPixel);
    }
    else
    {
        __imp____savegprlr_27(ctx, base);
    }
}

namespace
{

std::mutex traceMutex;

void appendTraceLine(const char* file, const std::string& line)
{
    std::lock_guard             lock(traceMutex);
    const std::filesystem::path folder = outputRoot / "boot";
    std::error_code             error;
    std::filesystem::create_directories(folder, error);
    std::ofstream out(folder / file, std::ios::binary | std::ios::app);
    out << line << '\n';
    out.flush();
    if (!out)
    {
        RecordFailure(std::string("cannot append to ") + (folder / file).string());
    }
}

std::atomic<bool>        resourceTracing{ false };
std::vector<std::string> resourceLines;

void noteResource(const char* file, std::string line)
{
    appendTraceLine(file, line);
    if (resourceLines.size() < 64)
    {
        resourceLines.push_back(std::move(line));
    }
}

bool tracingResources()
{
    return resourceTracing.load() && takeover.thread.load() == std::this_thread::get_id();
}

constexpr size_t kArgumentTextLimit = 160;

std::string argumentJson(const uint8_t* base, uint64_t raw)
{
    std::string    json  = fmt::format("{{\"raw\":{}", JsonQuote(Hex64(raw)));
    const uint32_t value = static_cast<uint32_t>(raw);
    if (static_cast<uint32_t>(raw) >= 0x10000 && ((raw >> 32) == 0 || (raw >> 31) == 0x1FFFFFFFFull))
    {
        std::string text;
        bool        terminated = false;
        bool        truncated  = false;
        bool        printable  = true;
        // Copy by page through the guarded reader: a page can go away after the access check.
        std::vector<uint8_t> chunk;
        size_t               used = 0;
        for (size_t index = 0;; ++index)
        {
            if (index >= kArgumentTextLimit)
            {
                truncated = true;
                break;
            }
            if (used >= chunk.size())
            {
                const uint64_t address = uint64_t{ value } + index;
                const uint64_t pageEnd = (address | 0xFFF) + 1;
                const uint64_t size    = std::min<uint64_t>(pageEnd - address, kArgumentTextLimit - index);
                if (pageEnd > 0xFFFFF000ull || !offline::ReadBytes(base, static_cast<uint32_t>(address), static_cast<uint32_t>(size), chunk))
                {
                    break;
                }
                used = 0;
            }
            const char character = static_cast<char>(chunk[used++]);
            if (character == 0)
            {
                terminated = true;
                break;
            }
            if (character < 0x20 || character >= 0x7F)
            {
                printable = false;
                break;
            }
            text.push_back(character);
        }
        if (printable && !text.empty())
        {
            json += fmt::format(",\"text\":{},\"truncated\":{},\"unterminated\":{}", JsonQuote(text), truncated ? "true" : "false", !terminated && !truncated ? "true" : "false");
        }
    }
    return json + "}";
}

constexpr uint32_t kLogStub = 0x822DF8A0;

// 822DF8A0 returns zero, so indirect calls through virtual slots also reach it. A guest
// log is a direct call: the instruction before the return address is a bl to the stub.
bool isLogCallSite(const uint8_t* base, uint32_t lr)
{
    const uint32_t site = lr - 4;
    uint8_t        bytes[4];
    if (site >= PPCImageConfig.code_base && site - PPCImageConfig.code_base < PPCImageConfig.code_size)
    {
        if (!rerevved::gpu::guest_d3d::CopyGuestGuarded(bytes, base + site, sizeof(bytes)))
        {
            return false;
        }
    }
    else
    {
        std::vector<uint8_t> copy;
        if (!offline::ReadBytes(base, site, sizeof(bytes), copy))
        {
            return false;
        }
        std::memcpy(bytes, copy.data(), sizeof(bytes));
    }
    const uint32_t word = uint32_t{ bytes[0] } << 24 | uint32_t{ bytes[1] } << 16 | uint32_t{ bytes[2] } << 8 | bytes[3];
    if ((word & 0xFC000003) != 0x48000001)
    {
        return false;
    }
    const int32_t offset = static_cast<int32_t>((word & 0x03FFFFFC) << 6) >> 6;
    return lr - 4 + static_cast<uint32_t>(offset) == kLogStub;
}

uint32_t           rawStubCalls = 0;
uint32_t           rawStubLines = 0;
constexpr uint32_t kMaxRawStubLines = 512;

void noteRawStubCall(const PPCContext& ctx)
{
    ++rawStubCalls;
    if (rawStubLines++ < kMaxRawStubLines)
    {
        appendTraceLine("rawcalls.jsonl", fmt::format("{{\"lr\":{},\"r3\":{},\"r4\":{},\"r5\":{},\"r6\":{},\"r7\":{},\"r8\":{}}}", JsonQuote(Hex32(ctx.lr)), JsonQuote(Hex64(ctx.r3.u64)), JsonQuote(Hex64(ctx.r4.u64)), JsonQuote(Hex64(ctx.r5.u64)), JsonQuote(Hex64(ctx.r6.u64)), JsonQuote(Hex64(ctx.r7.u64)), JsonQuote(Hex64(ctx.r8.u64))));
    }
}

std::string libraryState(const uint8_t* base, uint32_t object)
{
    const uint32_t array = Load32(base, object + kMaterialLibraryArray);
    const uint32_t count = Load16(base, object + kMaterialLibraryCount);
    std::string    list  = "[";
    for (uint32_t index = 0; index < count && index < 64 && array; ++index)
    {
        list += (index ? "," : "") + JsonQuote(Hex32(Load32(base, array + index * 4)));
    }
    return fmt::format("{{\"count\":{},\"libraries\":{}]}}", count, list);
}

std::string className(const uint8_t* base, GuestCaller& caller, uint32_t object)
{
    const uint32_t vtable   = Load32(base, object);
    const uint32_t getRtti  = vtable ? Load32(base, vtable + 8) : 0;
    PPCFunc*       function = ResolveFunction(getRtti);
    if (!function)
    {
        return {};
    }
    const uint32_t rtti = caller.Call(function, object);
    return ReadCString(base, Load32(base, rtti));
}

constexpr uint32_t kGeometryRtti     = 0x82F8E32C;
constexpr uint32_t kNodeRtti         = 0x82F8E10C;
constexpr uint32_t kLightRtti        = 0x82F8E550;
constexpr uint32_t kNodeChildArray   = 180;
constexpr uint32_t kNodeChildCount   = 186;
constexpr uint32_t kGeometryProperty = 176;
constexpr uint32_t kGeometryEffect   = 180;
constexpr uint32_t kGeometryData     = 184;
constexpr uint32_t kGeometrySkin     = 188;

bool plausibleObject(const uint8_t* base, uint32_t object)
{
    if (object < 0x40000000 || object >= 0x80000000 || (object & 3))
    {
        return false;
    }
    const uint32_t vtable = Load32(base, object);
    if (vtable < 0x82000000 || vtable >= 0x83000000 || (vtable & 3))
    {
        return false;
    }
    const uint32_t getRtti = Load32(base, vtable + 8);
    return getRtti >= 0x82000000 && getRtti < 0x83000000 && ResolveFunction(getRtti) != nullptr;
}

bool isKind(GuestCaller& caller, uint32_t object, uint32_t rtti)
{
    return object != 0 && (caller.Call(sub_821CAA40, object, rtti) & 0xFF) != 0;
}

constexpr uint32_t kScratchPathOffset   = 0x1000;
constexpr uint32_t kScratchPathCapacity = 0x400;
constexpr uint32_t kScratchBlockBytes   = 0x2000;
constexpr uint32_t kScratchStackBytes   = 0x40000;
constexpr uint32_t kRefCountOffset      = 4;

// The caller owns one reference on the returned root.
uint32_t nifLoad(uint8_t* base, GuestCaller& caller, uint32_t block, const std::string& name, std::string& json)
{
    const uint32_t stream = block;
    const uint32_t path   = block + kScratchPathOffset;
    uint32_t       loaded = 0;
    uint32_t       count  = 0;
    uint32_t       root   = 0;
    if (name.size() >= kScratchPathCapacity)
    {
        RecordFailure(fmt::format("NIF name of {} bytes exceeds the guest path capacity of {}", name.size(), kScratchPathCapacity - 1));
    }
    else
    {
        for (size_t index = 0; index <= name.size(); ++index)
        {
            base[path + index] = static_cast<uint8_t>(index < name.size() ? name[index] : 0);
        }
        caller.Call(sub_82361040, stream);
        loaded = caller.Call(sub_8235DC90, stream, path) & 0xFF;
        count  = loaded ? Load32(base, stream + 356) : 0;
        root   = count ? caller.Call(sub_8235DB28, stream, 0) : 0;
        if (root && !plausibleObject(base, root))
        {
            root = 0;
        }
        if (root)
        {
            AddRef(base, root);
        }
        caller.Call(sub_823629F8, stream, 0);
        if (!loaded || !root)
        {
            RecordFailure("NIF did not load: " + name);
        }
    }
    json += fmt::format("\"nif\":{},\"loaded\":{},\"top_level_count\":{},\"root\":{},\"root_class\":{}", JsonQuote(name.substr(0, 128)), loaded, count, JsonQuote(Hex32(root)), JsonQuote(root ? className(base, caller, root) : std::string()));
    return root;
}

struct SceneNode
{
    uint32_t object;
    bool     geometry;
    bool     light;
    bool     container;
};

void walkScene(uint8_t* base, GuestCaller& caller, uint32_t object, std::vector<SceneNode>& out, uint32_t& truncated, uint32_t depth = 0)
{
    if (!plausibleObject(base, object))
    {
        return;
    }
    if (depth > 64)
    {
        ++truncated;
        return;
    }
    const bool geometry  = isKind(caller, object, kGeometryRtti);
    const bool light     = isKind(caller, object, kLightRtti);
    const bool container = isKind(caller, object, kNodeRtti);
    out.push_back({ object, geometry, light, container });
    if (container)
    {
        const uint32_t count = Load16(base, object + kNodeChildCount);
        const uint32_t array = Load32(base, object + kNodeChildArray);
        for (uint32_t index = 0; index < count && array; ++index)
        {
            walkScene(base, caller, Load32(base, array + index * 4), out, truncated, depth + 1);
        }
    }
}

std::vector<std::string> splitList(const std::string& list)
{
    std::vector<std::string> items;
    for (size_t begin = 0; begin <= list.size();)
    {
        const size_t end = std::min(list.find(',', begin), list.size());
        if (end > begin)
        {
            items.push_back(list.substr(begin, end - begin));
        }
        begin = end + 1;
    }
    return items;
}

// Collects every light node in the rig's tree, as 82C80608 does (822F2038). The rig
// root keeps nifLoad's reference for the whole run.
std::vector<uint32_t> loadLightRig(uint8_t* base, GuestCaller& caller, uint32_t block, const std::string& name, std::string& json)
{
    std::vector<uint32_t>  lights;
    std::string            load;
    const uint32_t         root = nifLoad(base, caller, block, name, load);
    std::vector<SceneNode> nodes;
    uint32_t               truncated = 0;
    walkScene(base, caller, root, nodes, truncated);
    json += "{" + load + fmt::format(",\"depth_truncated\":{}", truncated) + ",\"lights\":[";
    for (const SceneNode& node : nodes)
    {
        if (node.light)
        {
            json += fmt::format("{}{{\"object\":{},\"class\":{}}}", lights.empty() ? "" : ",", JsonQuote(Hex32(node.object)), JsonQuote(className(base, caller, node.object)));
            lights.push_back(node.object);
        }
    }
    json += "]}";
    return lights;
}

// NiPSysMeshUpdateModifier slot 19 (824E43E0) clones the template at modifier+28[i]
// (82353CC0), then calls UpdateProperties (+116) and UpdateEffects (+120) with the target's
// (+16) state at +176 and +180. The RTTI is the one 824F9DE8 passes to IsKindOf.
constexpr uint32_t kMeshUpdateModifierRtti = 0x82F8F964;
constexpr uint32_t kModifierTarget         = 16;
constexpr uint32_t kModifierMeshArray      = 28;
constexpr uint32_t kModifierMeshCount      = 34;
constexpr uint32_t kUpdatePropertiesSlot   = 29;
constexpr uint32_t kUpdateEffectsSlot      = 30;

struct SpawnedMesh
{
    uint32_t modifier;
    uint32_t target;
    uint32_t templateMesh;
    uint32_t clone;
};

std::vector<SpawnedMesh> spawnParticleMeshes(uint8_t* base, GuestCaller& caller, uint32_t meshSystem)
{
    std::vector<SpawnedMesh> spawned;
    uint32_t                 node = Load32(base, meshSystem + 232);
    for (uint32_t guard = 0; node && guard < 64; ++guard, node = Load32(base, node))
    {
        const uint32_t modifier = Load32(base, node + 8);
        if (!plausibleObject(base, modifier) || !isKind(caller, modifier, kMeshUpdateModifierRtti))
        {
            continue;
        }
        const uint32_t target = Load32(base, modifier + kModifierTarget);
        const uint32_t array  = Load32(base, modifier + kModifierMeshArray);
        const uint32_t count  = Load16(base, modifier + kModifierMeshCount);
        for (uint32_t index = 0; index < count && array && plausibleObject(base, target); ++index)
        {
            const uint32_t templateMesh = Load32(base, array + index * 4);
            if (!plausibleObject(base, templateMesh))
            {
                continue;
            }
            const uint32_t clone = caller.Call(sub_82353CC0, templateMesh);
            if (!plausibleObject(base, clone))
            {
                RecordFailure(fmt::format("clone of mesh template {} failed", Hex32(templateMesh)));
                continue;
            }
            AddRef(base, clone);
            caller.CallVirtual(clone, kUpdatePropertiesSlot, Load32(base, target + kGeometryProperty));
            caller.CallVirtual(clone, kUpdateEffectsSlot, Load32(base, target + kGeometryEffect));
            spawned.push_back({ modifier, target, templateMesh, clone });
        }
    }
    return spawned;
}

constexpr uint32_t kPixelShaderVtable  = 0x8204B268;
constexpr uint32_t kVertexShaderVtable = 0x8204B2D0;
constexpr uint32_t kShaderContainerLen = 20;
constexpr uint32_t kShaderContainerPtr = 24;

constexpr uint32_t kProgramVtable = 0x8203ECC4;
constexpr uint32_t kProgramPixel  = 68;
constexpr uint32_t kProgramVertex = 88;

// The shaders the guest's library lookup selects for a descriptor (82381EF0), compiled
// just now or cached. Its words, or a heap block they point to, reference the program
// object (vtable 8203ECC4) holding the pixel shader at +68 and the vertex shader at +88.
std::string effectiveShaders(uint8_t* base, GuestCaller& caller, uint32_t material, uint32_t descriptor)
{
    const uint32_t                  entry = caller.Call(sub_82381EF0, material, descriptor);
    std::map<uint32_t, std::string> programs;
    const auto                      heapPointer = [&](uint32_t value)
    {
        return value >= 0x40000000 && value < 0x80000000 && !(value & 3) && Accessible(value, 32);
    };
    const auto note = [&](uint32_t value, const std::string& via)
    {
        if (heapPointer(value) && Load32(base, value) == kProgramVtable)
        {
            programs.emplace(value, via);
            return true;
        }
        return false;
    };
    if (heapPointer(entry) && Accessible(entry, 128))
    {
        for (uint32_t word = 1; word < 32; ++word)
        {
            const uint32_t value = Load32(base, entry + word * 4);
            if (!heapPointer(value) || note(value, fmt::format("w{}", word)))
            {
                continue;
            }
            const uint32_t vtable = Load32(base, value);
            if (vtable >= 0x82000000 && vtable < 0x83000000)
            {
                continue;
            }
            for (uint32_t inner = 0; inner < 8; ++inner)
            {
                note(Load32(base, value + inner * 4), fmt::format("w{}.{}", word, inner));
            }
        }
    }
    std::string list;
    for (const auto& [program, via] : programs)
    {
        for (const uint32_t offset : { kProgramPixel, kProgramVertex })
        {
            const uint32_t       object = Load32(base, program + offset);
            const uint32_t       vtable = heapPointer(object) ? Load32(base, object) : 0;
            std::vector<uint8_t> bytes;
            ContainerSummary     summary;
            uint32_t             length = 0;
            if (vtable == kPixelShaderVtable || vtable == kVertexShaderVtable)
            {
                length = Load32(base, object + kShaderContainerLen);
                if (length && length <= kMaxContainerBytes && ReadBytes(base, Load32(base, object + kShaderContainerPtr), length, bytes))
                {
                    summary = offline::SummarizeContainer(bytes);
                }
            }
            list += fmt::format("{}{{\"program\":{},\"via\":{},\"slot\":{},\"object\":{},\"object_vtable\":{},\"container_length\":{},\"stage\":{},\"microcode_size\":{},\"microcode_word_sha256\":{}}}", list.empty() ? "" : ",", JsonQuote(Hex32(program)), JsonQuote(via), JsonQuote(offset == kProgramPixel ? "ps" : "vs"), JsonQuote(Hex32(object)), JsonQuote(Hex32(vtable)), length, JsonQuote(summary.layoutOk ? summary.stage : std::string()), summary.microcodeSize, JsonQuote(summary.layoutOk ? summary.microcodeWordSha256 : std::string()));
        }
    }
    return fmt::format("{{\"lookup\":{},\"programs\":{},\"shaders\":[{}]}}", JsonQuote(Hex32(entry)), programs.size(), list);
}

// The per-slot texture coordinate fields as setter 823E8EC8 packs them: slots 0-5 in word
// +12 from bit 8, slots 6-11 in word +16 from bit 0, each a 3-bit index then a transform bit.
std::string pixelSlots(const std::array<uint32_t, 4>& key)
{
    std::string list;
    for (uint32_t slot = 0; slot < 12; ++slot)
    {
        const uint32_t word  = slot < 6 ? key[2] : key[3];
        const uint32_t shift = slot < 6 ? 8 + 4 * slot : 4 * (slot - 6);
        list += fmt::format("{}[{},{}]", slot ? "," : "", (word >> shift) & 7, (word >> (shift + 3)) & 1);
    }
    return "[" + list + "]";
}

std::string sceneFromRoot(uint8_t* base, GuestCaller& caller, uint32_t material, const std::string& label, uint32_t root, std::string json, const std::vector<uint32_t>& rigLights)
{
    std::vector<SceneNode> nodes;
    uint32_t               truncated = 0;
    walkScene(base, caller, root, nodes, truncated);
    uint32_t ownLights = 0;
    for (const SceneNode& node : nodes)
    {
        if (node.light)
        {
            ++ownLights;
        }
    }
    for (const uint32_t light : rigLights)
    {
        caller.Call(sub_8238F508, light, root);
    }
    for (const SceneNode& node : nodes)
    {
        if (node.light)
        {
            caller.Call(sub_8238F508, node.object, root);
        }
    }
    caller.Call(sub_8234B828, root);
    caller.Call(sub_8234BB98, root);
    std::string otherLeaves;
    for (const SceneNode& node : nodes)
    {
        if (!node.geometry && !node.light && !node.container)
        {
            otherLeaves += fmt::format("{}{{\"object\":{},\"class\":{}}}", otherLeaves.empty() ? "" : ",", JsonQuote(Hex32(node.object)), JsonQuote(className(base, caller, node.object)));
        }
    }
    json += fmt::format(",\"rig_lights_attached\":{},\"own_lights_attached\":{},\"node_count\":{},\"other_leaves\":[{}],\"geometries\":[", rigLights.size(), ownLights, nodes.size(), otherLeaves);
    int        lastSkinMode     = -1;
    const auto describeGeometry = [&](uint32_t geometry, const std::string& header, const std::string& suffix)
    {
        lastSkinMode            = -1;
        const uint32_t skin     = Load32(base, geometry + kGeometrySkin);
        const uint32_t property = Load32(base, geometry + kGeometryProperty);
        const uint32_t effect   = Load32(base, geometry + kGeometryEffect);
        std::string    entry    = fmt::format("{{{},\"object\":{},\"class\":{},\"skin\":{},\"property_state\":{},\"effect_state\":{},\"data\":{}", header, JsonQuote(Hex32(geometry)), JsonQuote(className(base, caller, geometry)), JsonQuote(Hex32(skin)), JsonQuote(Hex32(property)), JsonQuote(Hex32(effect)), JsonQuote(Hex32(Load32(base, geometry + kGeometryData))));
        if (property)
        {
            offline::GuestDescriptor descriptor(caller);
            if (!descriptor.valid())
            {
                RecordFailure(fmt::format("no descriptor storage for geometry {}", Hex32(geometry)));
                return entry + "}";
            }
            caller.Call(sub_8236FAF8, material, geometry, skin, property, effect, descriptor.address());
            const std::array<uint32_t, 4> key = descriptor.Words();
            lastSkinMode                      = static_cast<int>(key[0] & 3);
            if (skin)
            {
                // The words 8236FAF8 reads to pick the skin mode: the instance, its +12
                // object and that object's +12 array.
                const auto wordList = [&](uint32_t address, uint32_t count)
                {
                    std::string list;
                    for (uint32_t index = 0; index < count && address; ++index)
                    {
                        list += (index ? "," : "") + JsonQuote(Hex32(Load32(base, address + index * 4)));
                    }
                    return "[" + list + "]";
                };
                const uint32_t partition = Load32(base, skin + 12);
                entry += fmt::format(",\"skin_words\":{},\"skin_partition_words\":{},\"skin_partition_array_words\":{}", wordList(skin, 8), wordList(partition, 6), wordList(partition ? Load32(base, partition + 12) : 0, 6));
            }
            const offline::GenerationOutcome generated = offline::GenerateFromDescriptor(caller, material, descriptor, label + "/" + suffix, generationMode);
            entry += fmt::format(",\"skin_mode\":{},\"descriptor_words\":[{},{},{},{}],\"descriptor_index\":{},\"duplicate_of_earlier\":{},\"generation_ok\":{}", key[0] & 3, JsonQuote(Hex32(key[0])), JsonQuote(Hex32(key[1])), JsonQuote(Hex32(key[2])), JsonQuote(Hex32(key[3])), generated.index, generated.duplicate ? "true" : "false", generated.ok ? "true" : "false");
            if (!REXCVAR_GET(shader_harness_prepared).empty())
            {
                entry += fmt::format(",\"pixel_slots\":{},\"effective\":{}", pixelSlots(key), effectiveShaders(base, caller, material, descriptor.address()));
            }
        }
        else
        {
            RecordFailure(fmt::format("geometry {} has no property state", Hex32(geometry)));
        }
        return entry + "}";
    };
    bool                         first         = true;
    uint32_t                     geometryIndex = 0;
    std::vector<uint32_t>        meshSystems;
    std::map<uint32_t, int>      freshModes;
    std::map<uint32_t, uint32_t> geometryIndices;
    for (const SceneNode& node : nodes)
    {
        if (!node.geometry)
        {
            continue;
        }
        if (className(base, caller, node.object) == "NiMeshParticleSystem")
        {
            meshSystems.push_back(node.object);
        }
        json += (first ? "" : ",") + describeGeometry(node.object, fmt::format("\"index\":{}", geometryIndex), fmt::format("geometry{}", geometryIndex));
        freshModes[node.object]      = lastSkinMode;
        geometryIndices[node.object] = geometryIndex;
        first                        = false;
        ++geometryIndex;
    }
    json += "],\"mesh_particle_geometries\":[";
    first = true;
    for (size_t ordinal = 0; ordinal < meshSystems.size(); ++ordinal)
    {
        const uint32_t meshSystem = meshSystems[ordinal];
        uint32_t       meshIndex  = 0;
        for (const SpawnedMesh& mesh : spawnParticleMeshes(base, caller, meshSystem))
        {
            std::vector<SceneNode> found;
            walkScene(base, caller, mesh.clone, found, truncated);
            for (const SceneNode& node : found)
            {
                if (!node.geometry)
                {
                    continue;
                }
                const std::string header = fmt::format("\"synthetic\":true,\"mesh_system\":{},\"modifier\":{},\"modifier_target\":{},\"template\":{},\"clone\":{},\"index\":{}", JsonQuote(Hex32(meshSystem)), JsonQuote(Hex32(mesh.modifier)), JsonQuote(Hex32(mesh.target)), JsonQuote(Hex32(mesh.templateMesh)), JsonQuote(Hex32(mesh.clone)), meshIndex);
                json += (first ? "" : ",") + describeGeometry(node.object, header, fmt::format("meshsystem{}/mesh{}", ordinal, meshIndex));
                first = false;
                ++meshIndex;
            }
            offline::ReleaseRef(caller, mesh.clone);
        }
    }
    json += "]";
    if (const std::string route = REXCVAR_GET(shader_harness_prepared); !route.empty())
    {
        // Skinned geometry again after the renderer strips the CPU index arrays
        // (8250B668 -> 823A5A68). "traversal" runs the guest's scene traversal 821D0C68;
        // "release" calls 823A5A68 on each skin's first partition.
        if (route == "traversal")
        {
            caller.Call(sub_821D0C68, root, 0);
        }
        std::string prepared;
        for (const SceneNode& node : nodes)
        {
            const uint32_t skin = node.geometry ? Load32(base, node.object + kGeometrySkin) : 0;
            if (!skin)
            {
                continue;
            }
            const uint32_t partitionObject = Load32(base, skin + 12);
            const uint32_t count           = partitionObject ? Load32(base, partitionObject + 8) : 0;
            const uint32_t array           = partitionObject ? Load32(base, partitionObject + 12) : 0;
            std::string    released        = "null";
            if (route == "release" && count && array && Accessible(array, 24, true))
            {
                caller.Call(sub_823A5A68, array);
                released = JsonQuote(Hex32(array));
            }
            const std::string header = fmt::format("\"index\":{},\"route\":{},\"fresh_skin_mode\":{},\"partition_count\":{},\"released_partition\":{},\"data_word52\":{}", geometryIndices[node.object], JsonQuote(route), freshModes[node.object], count, released, JsonQuote(Hex32(Load32(base, Load32(base, node.object + kGeometryData) + 52))));
            prepared += (prepared.empty() ? "" : ",") + describeGeometry(node.object, header, fmt::format("geometry{}-prepared", geometryIndices[node.object]));
        }
        json += ",\"prepared_geometries\":[" + prepared + "]";
    }
    return json + fmt::format(",\"depth_truncated\":{}}}", truncated);
}

std::string sceneBatch(uint8_t* base, GuestCaller& caller, uint32_t block, uint32_t material, const std::string& nif, const std::vector<uint32_t>& lights)
{
    std::string    json = "{";
    const uint32_t root = nifLoad(base, caller, block, nif, json);
    if (!root)
    {
        return json + ",\"geometries\":[],\"depth_truncated\":0}";
    }
    std::string scene = sceneFromRoot(base, caller, material, "nif:" + nif, root, std::move(json), lights);
    // The rig lights drop their affected-node entries (8238F590) before the scene's last
    // reference goes.
    for (const uint32_t light : lights)
    {
        caller.Call(sub_8238F590, light);
    }
    offline::ReleaseRef(caller, root);
    return scene;
}

constexpr uint32_t kConverterRootsFirst = 136;
constexpr uint32_t kConverterRootsEnd   = 140;

constexpr uint32_t kMaxGr2Roots    = 64;
constexpr uint32_t kMaxRootEntries = 1u << 16;

// Each root is held for its scene and released afterwards; the converter owns the models.
void gr2Batch(uint8_t* base, GuestCaller& caller, uint32_t block, uint32_t material, const std::string& name, const std::vector<uint32_t>& lights, const std::function<void(const std::string&)>& emit)
{
    if (name.size() >= kScratchPathCapacity)
    {
        RecordFailure(fmt::format("GR2 name of {} bytes exceeds the guest path capacity of {}", name.size(), kScratchPathCapacity - 1));
        return;
    }
    // The scene identifier is the name as JSON text, which is exact only for UTF-8.
    if (!IsWellFormedUtf8(name))
    {
        RecordFailure("GR2 name is not well-formed UTF-8: " + JsonQuote(name));
        return;
    }
    const uint32_t path = block + kScratchPathOffset;
    for (size_t index = 0; index <= name.size(); ++index)
    {
        base[path + index] = static_cast<uint8_t>(index < name.size() ? name[index] : 0);
    }
    resourceLines.clear();
    rawStubCalls = 0;
    resourceTracing.store(true);
    const uint32_t converter = caller.Call(sub_82E45078, block, path, 0);
    resourceTracing.store(false);
    std::string calls;
    for (const std::string& line : resourceLines)
    {
        calls += (calls.empty() ? "" : ",") + line;
    }
    std::vector<std::pair<uint32_t, uint32_t>> roots;
    uint32_t                                   total   = 0;
    uint32_t                                   scanned = 0;
    uint32_t                                   invalid = 0;
    uint32_t                                   omitted = 0;
    uint32_t                                   skipped = 0;
    std::string loadFailure;
    if (!converter)
    {
        loadFailure = "the loader returned no converter";
    }
    else if (!Accessible(converter + kConverterRootsFirst, 8))
    {
        loadFailure = fmt::format("the converter {} root vector fields are not accessible", Hex32(converter));
    }
    if (loadFailure.empty())
    {
        const uint32_t first = Load32(base, converter + kConverterRootsFirst);
        const uint32_t end   = Load32(base, converter + kConverterRootsEnd);
        if (first || end)
        {
            if (end < first || (first | end) & 3)
            {
                loadFailure = fmt::format("the converter root vector is malformed: first {}, end {}", Hex32(first), Hex32(end));
                RecordFailure(fmt::format("GR2 {} converter root vector is malformed: first {}, end {}", name, Hex32(first), Hex32(end)));
            }
            else
            {
                total             = (end - first) / 4;
                const bool mapped = !total || Accessible(first, end - first);
                if (!mapped)
                {
                    loadFailure = fmt::format("the converter root vector of {} entries is not mapped", total);
                    RecordFailure(fmt::format("GR2 {} converter root vector of {} entries is not mapped: first {}, end {}", name, total, Hex32(first), Hex32(end)));
                }
                scanned = mapped ? std::min(total, kMaxRootEntries) : 0;
                skipped = total - scanned;
                std::string invalidList;
                for (uint32_t entry = 0; entry < scanned; ++entry)
                {
                    const uint32_t root = Load32(base, first + entry * 4);
                    if (!plausibleObject(base, root) || !Accessible(root + kRefCountOffset, 4, true))
                    {
                        if (++invalid <= 8)
                        {
                            invalidList += fmt::format("{}{}:{}", invalidList.empty() ? "" : ", ", entry, Hex32(root));
                        }
                    }
                    else if (roots.size() < kMaxGr2Roots)
                    {
                        roots.emplace_back(entry, root);
                    }
                    else
                    {
                        ++omitted;
                    }
                }
                if (invalid)
                {
                    RecordFailure(fmt::format("GR2 {} has {} invalid roots of {} (index:value, first 8): {}", name, invalid, total, invalidList));
                }
                if (mapped && (omitted || skipped))
                {
                    RecordFailure(fmt::format("GR2 {} has {} roots: {} valid beyond the cap of {} and {} past the scan limit of {} were not processed", name, total, omitted, kMaxGr2Roots, skipped, kMaxRootEntries));
                }
            }
        }
    }
    omitted += skipped;
    const std::string header = fmt::format("\"gr2\":{},\"converter\":{},\"root_count\":{},\"root_total\":{},\"roots_invalid\":{},\"roots_omitted\":{},\"unlogged_stub_calls\":{},\"resource_calls\":[{}]", JsonQuote(name), JsonQuote(Hex32(converter)), roots.size(), total, invalid, omitted, rawStubCalls, calls);
    if (roots.empty())
    {
        RecordFailure(loadFailure.empty() ? "GR2 produced no models: " + name : fmt::format("GR2 failed to load: {} ({})", name, loadFailure));
        emit("{" + header + ",\"geometries\":[],\"depth_truncated\":0}");
        return;
    }
    for (const auto& [position, root] : roots)
    {
        AddRef(base, root);
        std::string json  = fmt::format("{{{},\"root_index\":{},\"root\":{},\"root_class\":{}", header, position, JsonQuote(Hex32(root)), JsonQuote(className(base, caller, root)));
        std::string scene = sceneFromRoot(base, caller, material, fmt::format("gr2:{}/root{}", name, position), root, std::move(json), lights);
        for (const uint32_t light : lights)
        {
            caller.Call(sub_8238F590, light);
        }
        offline::ReleaseRef(caller, root);
        emit(scene);
    }
}

void takeoverBatch(PPCContext& ctx, uint8_t* base, std::string& summaryJson)
{
    const uint32_t renderer      = Load32(base, kRendererGlobal);
    const uint32_t material      = renderer ? Load32(base, renderer + kRendererMaterialOffset) : 0;
    const uint32_t vtable        = material ? Load32(base, material) : 0;
    const uint32_t installReturn = ctx.r3.u32;
    const uint32_t libArray      = material ? Load32(base, material + kMaterialLibraryArray) : 0;
    const uint32_t libCount      = material ? Load16(base, material + kMaterialLibraryCount) : 0;

    // The batch runs on its own guest stack and scratch block, allocated from
    // the system heap, so it never touches the intercepted thread's stack.
    auto*          memory  = REX_KERNEL_MEMORY();
    const uint32_t scratch = memory ? memory->SystemHeapAlloc(kScratchBlockBytes + kScratchStackBytes) : 0;
    if (!scratch)
    {
        throw std::runtime_error("cannot allocate guest scratch memory");
    }

    struct ScratchRelease
    {
        rex::memory::Memory* memory;
        uint32_t             address;

        ~ScratchRelease()
        {
            memory->SystemHeapFree(address);
        }
    } scratchRelease{ memory, scratch };

    GuestCaller caller(ctx, base, scratch + kScratchBlockBytes + kScratchStackBytes, kTakeoverReturn);

    std::string libraries = "[";
    for (uint32_t index = 0; index < libCount && index < 64 && libArray; ++index)
    {
        libraries += (index ? "," : "") + JsonQuote(Hex32(Load32(base, libArray + index * 4)));
    }
    libraries += "]";
    const uint32_t generateTarget = vtable ? Load32(base, vtable + kGenerateShaderSlot * 4) : 0;
    const bool     preconditions  = renderer != 0 && material != 0 && vtable == kMaterialVtable && installReturn == 1 && generateTarget == 0x82383460;

    summaryJson += fmt::format("\"takeover\":{{\"reached\":true,\"install_return\":{},\"compiles_before\":{},\"renderer\":{},\"material\":{},\"material_vtable\":{},\"generate_slot_target\":{},\"library_count\":{},\"libraries\":{},\"policy_bytes\":[{},{},{}],\"preconditions_hold\":{}}},",
                               installReturn,
                               static_cast<uint32_t>(offline::Captures().size()),
                               JsonQuote(Hex32(renderer)),
                               JsonQuote(Hex32(material)),
                               JsonQuote(Hex32(vtable)),
                               JsonQuote(Hex32(generateTarget)),
                               libCount,
                               libraries,
                               unsigned{ Load8(base, material + kMaterialPolicyBytes) },
                               unsigned{ Load8(base, material + kMaterialPolicyBytes + 1) },
                               unsigned{ Load8(base, material + kMaterialPolicyBytes + 2) },
                               preconditions ? "true" : "false");
    if (!preconditions)
    {
        throw std::runtime_error("takeover preconditions do not hold");
    }

    takeover.thread.store(std::this_thread::get_id());
    offline::BeginTakeover(std::this_thread::get_id());

    const std::vector<std::string> nifs = splitList(REXCVAR_GET(shader_harness_nif));
    const std::vector<std::string> gr2s = splitList(REXCVAR_GET(shader_harness_gr2));
    if (!nifs.empty() || !gr2s.empty())
    {
        summaryJson += fmt::format("\"scene_classes\":{{\"geometry\":{},\"node\":{},\"light\":{}}},", JsonQuote(ReadCString(base, Load32(base, kGeometryRtti))), JsonQuote(ReadCString(base, Load32(base, kNodeRtti))), JsonQuote(ReadCString(base, Load32(base, kLightRtti))));
        std::vector<uint32_t> lights;
        std::string           rig = "null";
        if (const std::string rigName = REXCVAR_GET(shader_harness_light_rig); !rigName.empty())
        {
            rig    = {};
            lights = loadLightRig(base, caller, scratch, rigName, rig);
            if (lights.empty())
            {
                RecordFailure("light rig has no lights: " + rigName);
            }
        }
        summaryJson += "\"light_rig\":" + rig + ",\"scenes\":[";
        uint32_t   sceneIndex = 0;
        const auto emit       = [&](const std::string& scene)
        {
            summaryJson += (sceneIndex ? "," : "") + scene;
            appendTraceLine("scenes.jsonl", scene);
            ++sceneIndex;
        };
        for (const std::string& nif : nifs)
        {
            emit(sceneBatch(base, caller, scratch, material, nif, lights));
        }
        for (const std::string& gr2 : gr2s)
        {
            gr2Batch(base, caller, scratch, material, gr2, lights, emit);
        }
        summaryJson += "],";
    }

    std::vector<const DescriptorSpec*> selected;
    std::deque<std::pair<std::string, DescriptorSpec>> explicitSpecs;
    for (const std::string& name : splitList(REXCVAR_GET(shader_harness_descriptors)))
    {
        if (name == "none")
        {
            continue;
        }
        if (name.starts_with("words:"))
        {
            DescriptorSpec     spec{ {}, "Explicit descriptor words", {} };
            std::istringstream fields(name.substr(6));
            std::string        text;
            for (uint32_t& word : spec.words)
            {
                size_t used = 0;
                if (!std::getline(fields, text, ':') || text.empty())
                {
                    throw std::runtime_error("bad descriptor words " + name);
                }
                word = static_cast<uint32_t>(std::stoul(text, &used, 16));
                if (used != text.size())
                {
                    throw std::runtime_error("bad descriptor words " + name);
                }
            }
            if (std::getline(fields, text, ':'))
            {
                throw std::runtime_error("bad descriptor words " + name);
            }
            std::string folder = name;
            std::replace(folder.begin(), folder.end(), ':', '-');
            auto& stored       = explicitSpecs.emplace_back(folder, spec);
            stored.second.name = stored.first;
            selected.push_back(&stored.second);
            continue;
        }
        const auto found = std::find_if(kDescriptors.begin(), kDescriptors.end(), [&](const DescriptorSpec& spec)
                                        {
                                            return spec.name == name;
                                        });
        if (found == kDescriptors.end())
        {
            throw std::runtime_error("unknown descriptor " + name);
        }
        selected.push_back(&*found);
    }

    summaryJson += "\"descriptors\":[";
    bool first = true;
    for (const DescriptorSpec* spec : selected)
    {
        offline::GuestDescriptor descriptor(caller);
        if (!descriptor.valid())
        {
            RecordFailure("no descriptor storage for " + std::string(spec->name));
            continue;
        }
        // The name word comes from the material's own name, as GenerateDescriptor
        // (8236FAF8) does.
        descriptor.AssignMaterialName(material);
        descriptor.SetWords(spec->words);
        const offline::GenerationOutcome generated = offline::GenerateFromDescriptor(caller, material, descriptor, std::string(spec->name), generationMode);
        std::string                      body      = fmt::format("\"descriptor_index\":{},\"duplicate\":{},\"generation_ok\":{},\"words\":[{},{},{},{}]", generated.index, generated.duplicate ? "true" : "false", generated.ok ? "true" : "false", JsonQuote(Hex32(spec->words[0])), JsonQuote(Hex32(spec->words[1])), JsonQuote(Hex32(spec->words[2])), JsonQuote(Hex32(spec->words[3])));
        if (!REXCVAR_GET(shader_harness_prepared).empty())
        {
            body += fmt::format(",\"pixel_slots\":{},\"effective\":{}", pixelSlots(spec->words), effectiveShaders(base, caller, material, descriptor.address()));
        }
        summaryJson += fmt::format("{}{{\"name\":{},\"reason\":{},{}}}", first ? "" : ",", JsonQuote(spec->name), JsonQuote(spec->reason), body);
        first = false;
        REXLOG_INFO("Shader harness: descriptor {} generated, ok={}", spec->name, generated.ok);
    }
    summaryJson += fmt::format("],\"generation_mode\":{},\"lifetime\":{},\"library_state_after_batch\":{}", JsonQuote(offline::GenerationModeName(generationMode)), offline::LifetimeJson(), libraryState(base, material));
}

// Set before any thread that can write the summary starts.
std::string archivesJson;

bool hashArchives(const std::filesystem::path& root, std::string& json, std::string& problem)
{
    std::vector<std::pair<std::string, std::string>> found;
    std::error_code                                  error;
    std::filesystem::recursive_directory_iterator    iterator(root, error);
    for (; !error && iterator != std::filesystem::recursive_directory_iterator(); iterator.increment(error))
    {
        const std::filesystem::directory_entry& entry = *iterator;
        std::error_code                         status;
        const bool                              directory = entry.is_directory(status);
        if (status)
        {
            problem = "cannot inspect " + entry.path().string() + ": " + status.message();
            return false;
        }
        if (directory)
        {
            continue;
        }
        const std::u8string name = entry.path().filename().u8string();
        const std::string   text(reinterpret_cast<const char*>(name.data()), name.size());
        if (text.size() < 4 || !std::equal(text.end() - 4, text.end(), ".fpk", [](char left, char right)
                                           {
                                               return (left >= 'A' && left <= 'Z' ? left + ('a' - 'A') : left) == right;
                                           }))
        {
            continue;
        }
        const std::u8string relative = entry.path().lexically_relative(root).generic_u8string();
        const std::string   digest   = rex::crypto::sha256_file(entry.path());
        if (digest.size() != 64)
        {
            problem = "cannot hash archive " + entry.path().string();
            return false;
        }
        found.emplace_back(std::string(reinterpret_cast<const char*>(relative.data()), relative.size()), digest);
    }
    if (error)
    {
        problem = "cannot list archives under " + root.string() + ": " + error.message();
        return false;
    }
    std::sort(found.begin(), found.end());
    std::string list;
    for (const auto& [path, digest] : found)
    {
        list += fmt::format("{}{{\"path\":{},\"sha256\":{}}}", list.empty() ? "" : ",", JsonQuote(path), JsonQuote(digest));
    }
    json = "[" + list + "]";
    return true;
}

std::atomic<bool> summaryClaimed{ false };

// The first caller wins, so a watchdog write never interleaves with the normal one. The
// file appears whole or not at all. True only when this call wrote it.
bool writeSummary(const std::string& result, int code, const std::string& body)
{
    if (summaryClaimed.exchange(true))
    {
        return false;
    }
    std::string failureList;
    for (const std::string& text : offline::Failures())
    {
        failureList += (failureList.empty() ? "" : ",") + JsonQuote(text);
    }
    std::string json = fmt::format("{{\"schema\":1,\"result\":{},\"exit_code\":{},", JsonQuote(result), code);
    json += body;
    if (json.back() == ',')
    {
        json.pop_back();
    }
    if (!archivesJson.empty())
    {
        json += ",\"archives\":" + archivesJson;
    }
    json += fmt::format(",\"failures\":[{}]}}\n", failureList);
    const std::filesystem::path temporary = outputRoot / "summary.json.tmp";
    std::error_code             error;
    if (!writeFile(temporary, json.data(), json.size()))
    {
        return false;
    }
    std::filesystem::rename(temporary, outputRoot / "summary.json", error);
    return !error;
}

bool isRunMode()
{
    return generationMode == offline::GenerationMode::kRun;
}

int runLimitSeconds = 0;

// Milliseconds on the steady clock, -1 until recorded.
std::atomic<int64_t> runResumeMs{ -1 };
std::atomic<int64_t> runExitMs{ -1 };
std::atomic<int64_t> runDeadlineMs{ -1 };

std::atomic<bool>     runCrashed{ false };
std::atomic<uint32_t> runCrashCode{ 0 };
std::atomic<uint64_t> runCrashAddress{ 0 };

int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Set by the limit thread before it signals the main thread, which wakes on an
// event so that no mutex stands between the watchdog and termination.
std::atomic<bool> runLimitFired{ false };
HANDLE            runWake = nullptr;

offline::RunTimes runTimes()
{
    return { runResumeMs.load(), runDeadlineMs.load(), runExitMs.load() };
}

std::atomic<uint64_t> runStubCalls{ 0 };

constexpr uint32_t kMaxRunLogLines = 20000;
constexpr size_t   kRunLogTail     = 64;

std::mutex              runLogMutex;
std::ofstream           runLogFile;
uint32_t                runLogCalls = 0;
std::deque<std::string> runLogTail;

void noteRunLog(const std::string& line)
{
    std::lock_guard lock(runLogMutex);
    if (++runLogCalls <= kMaxRunLogLines)
    {
        if (!runLogFile.is_open())
        {
            std::error_code error;
            std::filesystem::create_directories(outputRoot / "boot", error);
            runLogFile.open(outputRoot / "boot" / "guestlog.jsonl", std::ios::binary | std::ios::trunc);
        }
        runLogFile << line << '\n';
        runLogFile.flush();
    }
    runLogTail.push_back(line);
    if (runLogTail.size() > kRunLogTail)
    {
        runLogTail.pop_front();
    }
}

std::string runBody(const offline::RunSnapshot& snapshot)
{
    std::string tail;
    uint32_t    calls = 0;
    {
        std::lock_guard lock(runLogMutex);
        calls = runLogCalls;
        for (const std::string& line : runLogTail)
        {
            tail += (tail.empty() ? "" : ",") + line;
        }
    }
    return fmt::format("\"run\":{{\"limit_seconds\":{},\"point_reached\":{},\"compiles_before_point\":{},\"compiles\":{},\"creates\":{},\"late_compiles\":{},\"late_creates\":{},\"log_stub_calls\":{},\"guest_log_calls\":{},\"guest_log_tail\":[{}]}},", runLimitSeconds, snapshot.pointReached ? "true" : "false", snapshot.pointCompiles, snapshot.captures.size(), snapshot.creates.size(), snapshot.lateEntries, snapshot.lateCreates, runStubCalls.load(), calls, tail);
}

// A manifest or summary this run did not write fails it. Returns the exit code.
int finishRun(int code, std::string message)
{
    offline::SealCaptures(std::chrono::seconds(10));
    const offline::RunSnapshot snapshot = offline::SnapshotRun();
    const bool                 manifest = offline::WriteManifest(outputRoot / "capture-manifest.json", generationMode, snapshot);
    if (!manifest)
    {
        RecordFailure("cannot write capture-manifest.json");
    }
    if (const size_t count = offline::Failures().size(); !manifest || (code == offline::kRunCompleted && count != 0))
    {
        code    = offline::kRunFailed;
        message = fmt::format("failed: {} required step(s) failed", count);
    }
    const bool summary = writeSummary(message, code, runBody(snapshot));
    return offline::RunExitCode(code, manifest, summary);
}

} // namespace

REX_HOOK_RAW(sub_823809E0)
{
    const uint32_t    self   = ctx.r3.u32;
    const uint32_t    lr     = ctx.lr;
    const std::string before = libraryState(base, self);
    __imp__sub_823809E0(ctx, base);
    std::ostringstream thread;
    thread << std::this_thread::get_id();
    appendTraceLine("slot13.jsonl", fmt::format("{{\"self\":{},\"lr\":{},\"vtable\":{},\"thread\":{},\"armed\":{},\"before\":{},\"after\":{}}}", JsonQuote(Hex32(self)), JsonQuote(Hex32(lr)), JsonQuote(Hex32(Load32(base, self))), JsonQuote(thread.str()), takeover.armed.load() ? "true" : "false", before, libraryState(base, self)));
}

REX_HOOK_RAW(sub_82C92950)
{
    if (!tracingResources())
    {
        __imp__sub_82C92950(ctx, base);
        return;
    }
    const uint32_t    manager    = ctx.r3.u32;
    const uint32_t    slot       = ctx.r4.u32;
    const uint32_t    kind       = ctx.r5.u32;
    const uint32_t    flags      = ctx.r7.u32;
    const uint32_t    extra      = ctx.r8.u32;
    const uint32_t    lr         = ctx.lr;
    const std::string path       = ReadCString(base, ctx.r6.u32);
    const uint32_t    slotBefore = slot ? Load32(base, slot) : 0;
    __imp__sub_82C92950(ctx, base);
    const uint32_t result    = ctx.r3.u32 & 0xFF;
    const uint32_t slotAfter = slot ? Load32(base, slot) : 0;
    noteResource("resource.jsonl", fmt::format("{{\"call\":\"82C92950\",\"lr\":{},\"manager\":{},\"kind\":{},\"path\":{},\"flags\":{},\"extra\":{},\"slot_before\":{},\"slot_after\":{},\"return\":{}}}", JsonQuote(Hex32(lr)), JsonQuote(Hex32(manager)), kind, JsonQuote(path), JsonQuote(Hex32(flags)), extra, JsonQuote(Hex32(slotBefore)), JsonQuote(Hex32(slotAfter)), result));
}

// 822DF8A0 is empty in the retail image. Direct calls are logs; any other call to the
// stub is a raw event.
REX_HOOK_RAW(sub_822DF8A0)
{
    if (tracingResources())
    {
        if (isLogCallSite(base, ctx.lr))
        {
            noteResource("guestlog.jsonl", fmt::format("{{\"lr\":{},\"level\":{},\"format\":{},\"args\":[{},{},{},{}]}}", JsonQuote(Hex32(ctx.lr)), ctx.r3.u64, argumentJson(base, ctx.r4.u64), argumentJson(base, ctx.r5.u64), argumentJson(base, ctx.r6.u64), argumentJson(base, ctx.r7.u64), argumentJson(base, ctx.r8.u64)));
        }
        else
        {
            noteRawStubCall(ctx);
        }
    }
    else if (isRunMode())
    {
        runStubCalls.fetch_add(1, std::memory_order_relaxed);
        if (isLogCallSite(base, ctx.lr))
        {
            const rex::system::XThread* thread = rex::system::XThread::GetCurrentThread();
            noteRunLog(fmt::format("{{\"ms\":{},\"thread\":{},\"lr\":{},\"level\":{},\"format\":{},\"args\":[{},{},{},{}]}}", offline::MillisecondsSinceProcessStart(), thread ? thread->thread_id() : 0, JsonQuote(Hex32(ctx.lr)), ctx.r3.u64, argumentJson(base, ctx.r4.u64), argumentJson(base, ctx.r5.u64), argumentJson(base, ctx.r6.u64), argumentJson(base, ctx.r7.u64), argumentJson(base, ctx.r8.u64)));
        }
    }
    __imp__sub_822DF8A0(ctx, base);
}

// The wrapped call is the one 82E2E104 returns to, so the batch starts at the takeover
// point on the guest's own thread.
REX_HOOK_RAW(sub_82E78808)
{
    __imp__sub_82E78808(ctx, base);
    if (!takeover.armed.exchange(false))
    {
        return;
    }
    if (isRunMode())
    {
        const uint32_t compiles = offline::BeginRun();
        REXLOG_INFO("Shader harness: run point reached at {} ms with {} compiles", offline::MillisecondsSinceProcessStart(), compiles);
        return;
    }
    if (REXCVAR_GET(shader_harness_passthrough))
    {
        const uint32_t renderer = Load32(base, kRendererGlobal);
        const uint32_t material = renderer ? Load32(base, renderer + kRendererMaterialOffset) : 0;
        appendTraceLine("slot13.jsonl", fmt::format("{{\"takeover_point\":true,\"material\":{},\"state\":{}}}", JsonQuote(Hex32(material)), libraryState(base, material)));
        return;
    }
    std::string body;
    int         code = 0;
    std::string result;
    try
    {
        takeoverBatch(ctx, base, body);
        result = "completed";
    }
    catch (const std::exception& error)
    {
        code   = 2;
        result = std::string("failed: ") + error.what();
    }
    catch (...)
    {
        code   = 2;
        result = "failed: unknown exception";
    }
    offline::SealCaptures(std::chrono::seconds(10));
    if (!offline::WriteManifest(outputRoot / "capture-manifest.json", generationMode))
    {
        RecordFailure("cannot write capture-manifest.json");
    }
    if (const size_t count = offline::Failures().size(); code == 0 && count != 0)
    {
        code   = 2;
        result = fmt::format("failed: {} required step(s) failed", count);
    }
    writeSummary(result, code, body);
    publish(code, result);
    for (;;)
    {
        std::this_thread::sleep_for(std::chrono::hours(1));
    }
}

namespace
{

void debugMessage(const std::string& message)
{
    OutputDebugStringA(("guest_shader_harness: " + message + "\n").c_str());
}

int fail(int code, const std::string& message)
{
    debugMessage(message);
    writeSummary("failed: " + message, code, "");
    return code;
}

bool isReparsePoint(const std::filesystem::path& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

// The output directory must not exist yet, and neither it nor any existing parent may
// be a reparse point.
std::string prepareOutputRoot(const std::filesystem::path& root)
{
    if (GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        return "output directory already exists: " + root.string();
    }
    for (std::filesystem::path parent = root.parent_path(); !parent.empty() && parent != parent.parent_path(); parent = parent.parent_path())
    {
        if (isReparsePoint(parent))
        {
            return "output path passes through a reparse point: " + parent.string();
        }
    }
    std::error_code error;
    if (!std::filesystem::create_directory(root, error) || error)
    {
        return "cannot create output directory: " + root.string();
    }
    if (isReparsePoint(root))
    {
        return "output directory is a reparse point: " + root.string();
    }
    std::filesystem::create_directory(root / "boot", error);
    if (error)
    {
        return "cannot create boot directory under " + root.string();
    }
    return {};
}

std::filesystem::path fullPathName(const std::filesystem::path& path)
{
    std::wstring buffer(MAX_PATH, L'\0');
    DWORD        length = GetFullPathNameW(path.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    if (length >= buffer.size())
    {
        buffer.resize(length);
        length = GetFullPathNameW(path.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    }
    if (!length || length >= buffer.size())
    {
        return std::filesystem::absolute(path);
    }
    buffer.resize(length);
    return buffer;
}

std::optional<std::wstring> finalPath(const std::filesystem::path& path)
{
    const HANDLE handle = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return std::nullopt;
    }
    std::wstring buffer(MAX_PATH, L'\0');
    DWORD        length = GetFinalPathNameByHandleW(handle, buffer.data(), static_cast<DWORD>(buffer.size()), VOLUME_NAME_DOS);
    if (length >= buffer.size())
    {
        buffer.resize(length);
        length = GetFinalPathNameByHandleW(handle, buffer.data(), static_cast<DWORD>(buffer.size()), VOLUME_NAME_DOS);
    }
    CloseHandle(handle);
    if (!length || length >= buffer.size())
    {
        return std::nullopt;
    }
    buffer.resize(length);
    if (buffer.rfind(L"\\\\?\\UNC\\", 0) == 0)
    {
        buffer = L"\\\\" + buffer.substr(8);
    }
    else if (buffer.rfind(L"\\\\?\\", 0) == 0)
    {
        buffer = buffer.substr(4);
    }
    return buffer;
}

std::optional<std::wstring> plannedPath(const std::filesystem::path& path)
{
    std::filesystem::path     current = fullPathName(path);
    std::vector<std::wstring> missing;
    for (;;)
    {
        if (current.filename().empty() && current.has_relative_path())
        {
            current = current.parent_path();
            continue;
        }
        if (const auto physical = finalPath(current))
        {
            std::wstring result = *physical;
            while (!result.empty() && result.back() == L'\\' && result.size() > 3)
            {
                result.pop_back();
            }
            for (auto it = missing.rbegin(); it != missing.rend(); ++it)
            {
                result += (result.back() == L'\\' ? L"" : L"\\") + *it;
            }
            return result;
        }
        const std::wstring name = current.filename().wstring();
        if (name.empty() || name == L"." || name == L"..")
        {
            return std::nullopt;
        }
        missing.push_back(name);
        const std::filesystem::path parent = current.parent_path();
        if (parent == current)
        {
            return std::nullopt;
        }
        current = parent;
    }
}

using FileIdentity = std::pair<uint64_t, std::array<uint8_t, 16>>;

std::optional<FileIdentity> identityOf(const std::filesystem::path& path)
{
    const HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return std::nullopt;
    }
    FILE_ID_INFO info{};
    const BOOL   ok = GetFileInformationByHandleEx(handle, FileIdInfo, &info, sizeof(info));
    CloseHandle(handle);
    if (!ok)
    {
        return std::nullopt;
    }
    FileIdentity identity{ info.VolumeSerialNumber, {} };
    std::memcpy(identity.second.data(), &info.FileId, identity.second.size());
    return identity;
}

bool isUnderIdentity(const std::filesystem::path& path, const FileIdentity& root)
{
    for (std::filesystem::path current = fullPathName(path);;)
    {
        if (const auto identity = identityOf(current); identity && *identity == root)
        {
            return true;
        }
        const std::filesystem::path parent = current.parent_path();
        if (parent.empty() || parent == current)
        {
            return false;
        }
        current = parent;
    }
}

bool isUnderRoot(const std::filesystem::path& path, const FileIdentity& root)
{
    if (isUnderIdentity(path, root))
    {
        return true;
    }
    const auto planned = plannedPath(path);
    return planned && isUnderIdentity(*planned, root);
}

std::string reparseAlong(const std::filesystem::path& path)
{
    for (std::filesystem::path current = path; !current.empty() && current != current.parent_path(); current = current.parent_path())
    {
        if (isReparsePoint(current))
        {
            return current.string();
        }
    }
    return {};
}

using rex::X_STATUS;

// The guest's audio middleware fails its init unless a render driver accepts
// its client and pumps the callback. The SDK's SDL build has no dummy driver and
// the nop system refuses clients, so this sink consumes frames at the hardware
// rate (256 samples at 48 kHz) and plays nothing.
class SilentAudioDriver final : public rex::audio::AudioDriver
{
public:
    SilentAudioDriver(rex::memory::Memory* memory, rex::thread::Semaphore* semaphore)
    : AudioDriver(memory)
    , semaphore_(semaphore)
    , pacer_([this]
             {
                 pace();
             })
    {
    }

    ~SilentAudioDriver() override
    {
        running_ = false;
        pacer_.join();
    }

    void SubmitFrame(uint32_t) override
    {
        pending_.fetch_add(1);
    }

private:
    void pace()
    {
        while (running_)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(5333));
            int expected = pending_.load();
            if (expected > 0 && pending_.compare_exchange_strong(expected, expected - 1))
            {
                semaphore_->Release(1, nullptr);
            }
        }
    }

    rex::thread::Semaphore* semaphore_;
    std::atomic<int>        pending_{ 0 };
    std::atomic<bool>       running_{ true };
    std::thread             pacer_;
};

class SilentAudioSystem final : public rex::audio::AudioSystem
{
public:
    explicit SilentAudioSystem(rex::runtime::FunctionDispatcher* dispatcher)
    : AudioSystem(dispatcher)
    {
    }

    static std::unique_ptr<rex::audio::AudioSystem> Create(rex::runtime::FunctionDispatcher* dispatcher)
    {
        return std::make_unique<SilentAudioSystem>(dispatcher);
    }

    X_STATUS CreateDriver(size_t, rex::thread::Semaphore* semaphore, rex::audio::AudioDriver** out) override
    {
        *out = new SilentAudioDriver(memory_, semaphore);
        return X_STATUS_SUCCESS;
    }

    void DestroyDriver(rex::audio::AudioDriver* driver) override
    {
        delete driver;
    }
};

LPTOP_LEVEL_EXCEPTION_FILTER sdkFilter = nullptr;

void noteCrash(const EXCEPTION_POINTERS* info)
{
    runCrashCode.store(static_cast<uint32_t>(info->ExceptionRecord->ExceptionCode));
    runCrashAddress.store(reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress));
    runCrashed.store(true);
}

// Installed over the SDK crash reporter in run mode. It stores fixed-size facts
// in atomics, takes no lock, allocates nothing and waits for nothing, so a fault
// inside any lock cannot stall it; the reporter then runs.
LONG WINAPI registerCrash(EXCEPTION_POINTERS* info)
{
    noteCrash(info);
    return sdkFilter ? sdkFilter(info) : EXCEPTION_CONTINUE_SEARCH;
}

// End of the filter chain: ends the process with kRunCrashed. Output already written may
// remain.
LONG WINAPI endProcessWithoutWer(EXCEPTION_POINTERS* info)
{
    if (isRunMode())
    {
        noteCrash(info);
        TerminateProcess(GetCurrentProcess(), offline::kRunCrashed);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

bool optionSupplied(std::string_view name)
{
    for (const rex::cvar::FlagEntry& entry : rex::cvar::GetRegistry())
    {
        if (entry.name == name)
        {
            return entry.source != rex::cvar::Source::kDefault && entry.source != rex::cvar::Source::kApplicationDefault;
        }
    }
    return false;
}

} // namespace

static int run(int argc, char** argv)
{
    rex::cvar::Init(argc, argv);
    rex::cvar::ApplyEnvironment();
    rex::InitLoggingEarly();

    const std::string out = REXCVAR_GET(shader_harness_out);
    if (out.empty())
    {
        debugMessage("--shader_harness_out is required");
        return 1;
    }
    if (const std::string route = REXCVAR_GET(shader_harness_prepared); !route.empty() && route != "traversal" && route != "release")
    {
        debugMessage("--shader_harness_prepared must be empty, traversal or release");
        return 1;
    }
    if (const std::string mode = REXCVAR_GET(shader_harness_generation); mode == "direct" || mode == "stock" || mode == "run")
    {
        generationMode = mode == "direct" ? offline::GenerationMode::kDirect : mode == "stock" ? offline::GenerationMode::kStock
                                                                                               : offline::GenerationMode::kRun;
    }
    else
    {
        debugMessage("--shader_harness_generation must be direct, stock or run");
        return 1;
    }
    if (isRunMode())
    {
        for (const std::string_view name : { "shader_harness_descriptors", "shader_harness_nif", "shader_harness_light_rig", "shader_harness_gr2", "shader_harness_prepared", "shader_harness_passthrough" })
        {
            if (optionSupplied(name))
            {
                debugMessage(fmt::format("run mode refuses --{}: the descriptor, NIF, light rig, GR2, prepared and passthrough options", name));
                return 1;
            }
        }
    }
    outputRoot = fullPathName(std::filesystem::path(out));
    // Nothing may be created inside the game folder, so every ancestor of the output path is
    // compared with it by identity before the output directory exists.
    if (!plannedPath(outputRoot))
    {
        debugMessage("cannot resolve shader_harness_out: " + outputRoot.string());
        return 1;
    }
    if (const std::filesystem::path game{ std::string(REXCVAR_GET(game_data_root)) }; !game.empty())
    {
        const auto gameIdentity = identityOf(game);
        if (!gameIdentity)
        {
            debugMessage("cannot identify game_data_root: " + game.string());
            return 1;
        }
        if (isUnderRoot(outputRoot, *gameIdentity))
        {
            debugMessage("shader_harness_out must not be inside game_data_root");
            return 1;
        }
    }
    if (const std::string problem = prepareOutputRoot(outputRoot); !problem.empty())
    {
        debugMessage(problem);
        return 1;
    }
    offline::ConfigureCapture(outputRoot);
    if (isRunMode())
    {
        offline::ConfigureRun(PPCImageConfig.image_base, PPCImageConfig.image_size);
    }
    const std::optional<FileIdentity> outputIdentity = identityOf(outputRoot);
    if (!outputIdentity)
    {
        debugMessage("cannot identify the output root: " + outputRoot.string());
        return 1;
    }
    if (const std::filesystem::path game{ std::string(REXCVAR_GET(game_data_root)) }; !isRunMode() && !game.empty())
    {
        // Before the run clock and any guest code: hashing the archives takes longer than
        // the limit allows.
        std::string problem;
        if (!hashArchives(game, archivesJson, problem))
        {
            return fail(1, problem);
        }
    }

    // Own wall-clock limit, independent of the boot and the guest thread. The summary is
    // attempted on a helper thread, then the process is terminated outright.
    const int limit = std::clamp<int>(REXCVAR_GET(shader_harness_limit_seconds), 1, 120);
    runLimitSeconds = limit;
    if (isRunMode())
    {
        runDeadlineMs = nowMs() + int64_t{ limit } * 1000;
        runWake       = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!runWake)
        {
            debugMessage("cannot create the run wake event");
            return 1;
        }
        std::thread([limit]
                    {
                        std::this_thread::sleep_for(std::chrono::seconds(limit + 33));
                        TerminateProcess(GetCurrentProcess(), 124);
                    })
            .detach();
    }
    std::thread([limit]
                {
                    std::this_thread::sleep_for(std::chrono::seconds(limit));
                    if (isRunMode() && offline::DecideRun(runTimes()).code != offline::kRunTimeout)
                    {
                        // Reaching the limit is the normal end of a run: the main thread decides from
                        // the recorded times. A guest not resumed before the deadline falls through
                        // to the watchdog.
                        runLimitFired.store(true);
                        SetEvent(runWake);
                        std::this_thread::sleep_for(std::chrono::seconds(30));
                    }
                    std::thread([]
                                {
                                    writeSummary("timeout", 124, "");
                                })
                        .detach();
                    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                    TerminateProcess(GetCurrentProcess(), 124);
                })
        .detach();

    const std::filesystem::path gameRoot = std::filesystem::path(std::string(REXCVAR_GET(game_data_root)));
    if (gameRoot.empty())
    {
        return fail(1, "--game_data_root is required");
    }
    // The runtime keeps its user data and cache under these roots, so they live inside the
    // output root; an explicit value must already point inside it.
    std::filesystem::path userRoot  = std::filesystem::path(std::string(REXCVAR_GET(user_data_root)));
    std::filesystem::path cacheRoot = std::filesystem::path(std::string(REXCVAR_GET(cache_root)));
    if (userRoot.empty())
    {
        userRoot = outputRoot / "user";
    }
    if (cacheRoot.empty())
    {
        cacheRoot = outputRoot / "cache";
    }
    userRoot  = fullPathName(userRoot);
    cacheRoot = fullPathName(cacheRoot);
    for (const std::filesystem::path* root : { &userRoot, &cacheRoot })
    {
        if (!isUnderRoot(*root, *outputIdentity))
        {
            return fail(1, "user_data_root and cache_root must be omitted or inside the output root: " + root->string());
        }
    }
    if (const auto content = rerevved::VerifyContentRoot(gameRoot, rerevved::ContentDepth::Full); !content.ok)
    {
        return fail(1, "game_data_root is not the supported content: " + (content.errors.empty() ? std::string("unknown") : content.errors.front()));
    }
    std::error_code error;
    std::filesystem::create_directories(userRoot, error);
    std::filesystem::create_directories(cacheRoot, error);
    for (const std::filesystem::path* root : { &userRoot, &cacheRoot })
    {
        if (const std::string reparse = reparseAlong(*root); !reparse.empty())
        {
            return fail(1, "user_data_root or cache_root passes through a reparse point: " + reparse);
        }
        const auto physical = finalPath(*root);
        if (!physical || !isUnderIdentity(*physical, *outputIdentity))
        {
            return fail(1, "user_data_root or cache_root is not physically inside the output root: " + root->string());
        }
    }

    // Environment and the command line cannot move the log outside the output root or
    // make the game mount writable.
    REXCVAR_SET(allow_game_relative_writes, false);
    REXCVAR_SET(log_file, (outputRoot / "harness.log").string());
    const std::string logFile   = REXCVAR_GET(log_file);
    auto              logConfig = rex::BuildLogConfig(logFile.c_str(), REXCVAR_GET(log_level), {});
    logConfig.log_to_console    = false;
    rex::InitLogging(logConfig);
    if (isRunMode())
    {
        sdkFilter = SetUnhandledExceptionFilter(registerCrash);
    }

    rex::Runtime       runtime(gameRoot, userRoot, userRoot, {}, cacheRoot, {});
    rex::RuntimeConfig config;
    config.game_version  = "shader-harness";
    config.kernel_init   = rex::kernel::InitializeKernel;
    config.audio_factory = REX_AUDIO_BACKEND(SilentAudioSystem);
    config.input_factory = REX_INPUT_BACKEND(rex::input::CreateDefaultInputSystem);
    config.gpu_plugin = "xenos";
    config.graphics   = rex::system::LoadGpuPlugin("xenos");
    if (!config.graphics)
    {
        return fail(1, "Xenos GPU plugin did not load");
    }
    if (const auto status = runtime.Setup(PPCImageConfig, std::move(config)); XFAILED(status))
    {
        return fail(1, fmt::format("Runtime setup failed: {:08X}", static_cast<uint32_t>(status)));
    }
    if (const auto status = runtime.LoadXexImage("game:\\default.xex"); XFAILED(status))
    {
        return fail(1, fmt::format("Failed to load default.xex: {:08X}", static_cast<uint32_t>(status)));
    }
    auto thread = runtime.PrepareModuleLaunch();
    if (!thread)
    {
        return fail(1, "Failed to prepare the guest module");
    }
    const auto resumeStatus = thread->Resume();
    if (isRunMode())
    {
        if (XFAILED(resumeStatus))
        {
            return fail(1, fmt::format("Failed to resume the guest module: {:08X}", static_cast<uint32_t>(resumeStatus)));
        }
        runResumeMs = nowMs();
    }
    REXLOG_INFO("Shader harness: guest resumed, waiting for {}", isRunMode() ? "the limit" : "takeover");
    std::thread([thread]() mutable
                {
                    thread->Wait(0, 0, 0, nullptr);
                    if (isRunMode())
                    {
                        runExitMs = nowMs();
                        SetEvent(runWake);
                    }
                    else
                    {
                        publish(3, "guest main thread exited before takeover");
                    }
                })
        .detach();

    int         code = 0;
    std::string message;
    if (!isRunMode())
    {
        std::unique_lock lock(outcome.mutex);
        outcome.changed.wait(lock, []
                             {
                                 return outcome.done;
                             });
        code    = outcome.code;
        message = outcome.message;
    }
    else
    {
        WaitForSingleObject(runWake, INFINITE);
        // Decided from the recorded event times, not from which waiter ran first. At the
        // deadline the guest is asked directly whether it has ended, since its exit waiter may not
        // have run.
        offline::RunTimes times = runTimes();
        if (runLimitFired.load())
        {
            uint64_t poll  = 0;
            times.exitSeen = thread->Wait(0, 0, 0, &poll) == X_STATUS_SUCCESS;
        }
        const offline::RunVerdict verdict = offline::DecideRun(times);
        if (verdict.code == offline::kRunTimeout)
        {
            std::this_thread::sleep_for(std::chrono::hours(1));
        }
        code    = verdict.code;
        message = verdict.message;
    }
    int exitCode = code;
    if (isRunMode())
    {
        exitCode = finishRun(code, message);
    }
    else if (message.rfind("guest main thread exited", 0) == 0)
    {
        writeSummary(message, code, "\"takeover\":{\"reached\":false}");
    }
    if (const uint32_t late = offline::LateEntries(); late != 0 && !isRunMode())
    {
        // The count can grow after the snapshots; the final value is recorded here.
        const std::string note = fmt::format("{} compile(s) entered after the captures were sealed\n", late);
        writeFile(outputRoot / "late-compile.txt", note.data(), note.size());
        exitCode = exitCode ? exitCode : 2;
    }
    debugMessage(fmt::format("{} (exit {})", message, exitCode));
    rex::FlushLogging();
    // A crash registered at any time before this point wins. The filter chain
    // may still be running the SDK reporter, so it is given time to end the
    // process. Limit: a crash after this read, or after summary.json was written
    // as completed, can still leave a completed summary and exit 0.
    if (isRunMode() && runCrashed.load())
    {
        debugMessage(fmt::format("guest crash {:08X} at {}", runCrashCode.load(), runCrashAddress.load()));
        std::this_thread::sleep_for(std::chrono::seconds(40));
        std::_Exit(offline::kRunCrashed);
    }
    std::_Exit(exitCode);
}

// The SDK reads the program path through _get_wpgmptr, which only exists after a
// wide-character startup, so the entry point must be wmain.
int wmain(int argc, wchar_t** argv)
{
    // The SDK crash reporter, installed later, chains to this filter, which ends the process
    // without handing the fault to Windows Error Reporting.
    SetUnhandledExceptionFilter(endProcessWithoutWer);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    std::vector<std::string> narrow;
    std::vector<char*>       pointers;
    narrow.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i)
    {
        narrow.push_back(rex::string::to_utf8(std::u16string_view(reinterpret_cast<const char16_t*>(argv[i]))));
    }
    for (auto& argument : narrow)
    {
        pointers.push_back(argument.data());
    }
    pointers.push_back(nullptr);
    return run(argc, pointers.data());
}
