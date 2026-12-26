// Admission of an assembled native shader pack by the production code. The
// check loads a candidate pack root written by scripts/assemble-native-shader-pack.py
// with the identity in identity.candidate.toml (every field required), runs every
// registered family's pack admission, and runs the vertex admission of
// MakeNativeCorpusDraw on each vertex stage's own words (no declaration, no pixel
// stage). Every refusal is printed with its stage id or family. On zero refusals
// the env-gated test writes admission.result.toml into the candidate, naming the
// pack digest and identity it loaded; the assembler's --promote reads it.
// native_pack_admission_registration runs the same check on a small synthetic
// candidate.
#include "gpu/d3d12/native_gameplay_draw.h"
#include "gpu/d3d12/native_gameplay_shaders.h"
#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"
#include "native_corpus_fixture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <toml++/toml.hpp>

using namespace rerevved::gpu;
using namespace rerevved::gpu::guest_d3d;

namespace
{

namespace fs = std::filesystem;

// A directory made fresh for one check and removed with it, pass or fail.
class TempRoot
{
public:
    TempRoot()
    {
        static std::atomic<unsigned> counter;
        path_ = fs::temp_directory_path() /
                std::format("rerevved-pack-admission-{}-{}", std::chrono::steady_clock::now().time_since_epoch().count(), counter++);
        std::error_code error;
        created_ = fs::create_directory(path_, error) && !error;
    }

    ~TempRoot()
    {
        std::error_code error;
        if (created_)
            fs::remove_all(path_, error);
    }

    TempRoot(const TempRoot&)            = delete;
    TempRoot& operator=(const TempRoot&) = delete;

    const fs::path& path() const noexcept
    {
        return path_;
    }

    bool created() const noexcept
    {
        return created_;
    }

private:
    fs::path path_;
    bool     created_ = false;
};

bool isReparsePoint(const fs::path& path)
{
    std::error_code error;
    if (fs::is_symlink(fs::symlink_status(path, error)) || error)
        return true;
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    return false;
#endif
}

bool inside(const fs::path& base, const fs::path& path)
{
    std::error_code error;
    const auto      relative = fs::weakly_canonical(path, error).lexically_relative(fs::weakly_canonical(base, error));
    return !error && !relative.empty() && *relative.begin() != "..";
}

// The candidate names its manifest pack.candidate.toml so that no loader can
// take it for a published pack; the check loads it from a root of links to the
// same files under the name the loader reads. A reparse point, an entry that
// resolves outside the candidate, or a target that already exists is refused.
bool linkedRoot(const fs::path& candidate, const fs::path& root, std::string& error)
{
    if (isReparsePoint(candidate))
    {
        error = "the candidate root is a reparse point";
        return false;
    }
    for (const auto& entry : fs::recursive_directory_iterator(candidate))
    {
        if (isReparsePoint(entry.path()) || !inside(candidate, entry.path()))
        {
            error = std::format("{} is a reparse point or leaves the candidate", entry.path().string());
            return false;
        }
        if (!entry.is_regular_file())
            continue;
        auto relative = fs::relative(entry.path(), candidate);
        if (relative == "pack.candidate.toml")
            relative = "pack.toml";
        else if (relative == "pack.toml" || relative == "admission.result.toml")
            continue;
        const auto target = root / relative;
        if (fs::exists(fs::symlink_status(target)))
        {
            error = std::format("{} already exists in the check root", target.string());
            return false;
        }
        fs::create_directories(target.parent_path());
        std::error_code linked;
        fs::create_hard_link(entry.path(), target, linked);
        if (linked)
            fs::copy_file(entry.path(), target);
    }
    return true;
}

// Every identity field is required: an empty one would be a wildcard to the raw loader.
bool readIdentity(const fs::path& candidate, NativeCorpusPackIdentity& identity, std::string& error)
{
    toml::table table;
    try
    {
        table = toml::parse_file((candidate / "identity.candidate.toml").string());
    }
    catch (const toml::parse_error& failure)
    {
        error = std::string("identity.candidate.toml: ") + std::string(failure.description());
        return false;
    }
    const auto field = [&](const char* name, std::string& out)
    {
        out = table[name].value_or(std::string());
        if (out.empty())
            error += std::format("{} ", name);
    };
    field("corpus_sha256", identity.corpusDigest);
    field("adapter_sha256", identity.adapterDigest);
    field("compiler", identity.compiler);
    field("pack_digest", identity.packDigest);
    if (!error.empty())
        error = "identity.candidate.toml lacks " + error;
    return error.empty();
}

// The vertex admission of a draw built from the stage's own original words:
// the identity is what the guest would hold with no fetch patch applied.
std::string vertexRefusal(const NativeCorpusPack& pack, std::size_t index)
{
    const auto&          prepared = *pack.PreparedVertexStages()[index].active();
    CorpusVertexIdentity identity;
    identity.vertexCode = prepared.manifest().code;
    identity.vertexMetadata.assign(prepared.metadata().begin(), prepared.metadata().end());
    for (const auto record : prepared.manifest().fetchRecords)
        for (int shift = 24; shift >= 0; shift -= 8)
            identity.fetchRecords.push_back(static_cast<std::uint8_t>(record >> shift));
    identity.fetchTemplates.assign(prepared.fetchTemplates().begin(), prepared.fetchTemplates().end());
    identity.definitions     = prepared.manifest().definitions;
    identity.definitionsRead = true;

    SolidDrawInputs inputs;
    inputs.arguments.stride = 12;
    inputs.vertexObject     = 0x50000000;
    NativeCorpusDraw draw;
    std::string      error;
    if (!MakeNativeCorpusDraw(pack, inputs, identity, draw, error))
        return error;
    // A later creation must never invalidate an already cached draw. Disable
    // every export so stages differing only at linkage sites collide here.
    constexpr std::array<std::uint8_t, 12> disabled{ 0xC8, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0 };
    for (const auto slot : prepared.linkageSlots())
        std::ranges::copy(disabled, identity.vertexCode.begin() + slot * 12);
    CorpusVertexResolution resolution;
    if (!ResolveCorpusVertexShader(inputs, identity, pack.PreparedVertexStages(), {}, inputs.arguments.stride, resolution))
        return resolution.error;
    return resolution.candidate == index ? std::string() : "wrong vertex after linkage";
}

struct Checked
{
    std::vector<std::string> refusals;
    NativeCorpusPackIdentity loaded;
    std::size_t              stages = 0;
};

// The one check both tests run: identity, load, the registered admissions, and
// the vertex admission of every vertex stage.
Checked checkCandidate(const fs::path& candidate)
{
    Checked                 checked;
    auto&                   refusals = checked.refusals;
    std::string             error;
    NativeCorpusPackOptions options;
    options.prepareVertex = &PrepareCorpusVertexStage;
    if (!readIdentity(candidate, options.expected, error))
    {
        refusals.push_back("identity: " + error);
        return checked;
    }
    const TempRoot temp;
    if (!temp.created())
    {
        refusals.push_back("the check root could not be created");
        return checked;
    }
    if (!linkedRoot(candidate, temp.path(), error))
    {
        refusals.push_back("candidate: " + error);
        return checked;
    }
    auto pack = std::make_shared<NativeCorpusPack>();
    if (!LoadNativeCorpusPack(temp.path(), *pack, error, options))
    {
        refusals.push_back("pack: " + error);
        return checked;
    }
    checked.loaded = pack->identity();
    checked.stages = pack->stages().size();
    for (const auto& registration : NativeDrawFamilyRegistry())
    {
        if (!registration.admitPack)
            continue;
        if (!pack->FindFamily(registration.directory))
        {
            refusals.push_back(std::format("family {}: the candidate has no family manifest", registration.directory));
            continue;
        }
        NativeDrawFamily family;
        std::string      summary;
        if (!registration.admitPack(pack, {}, family, summary, error))
            refusals.push_back(std::format("family {}: {}", registration.directory, error));
    }
    for (const auto& stage : pack->stages())
    {
        if (stage.pixel || stage.preparedIndex == kNativeCorpusNoPrepared)
            continue;
        if (const auto reason = vertexRefusal(*pack, stage.preparedIndex); !reason.empty())
            refusals.push_back(std::format("stage {}: {}", stage.id, reason));
    }
    return checked;
}

bool mentions(const Checked& checked, std::string_view text)
{
    return std::ranges::any_of(checked.refusals, [&](const std::string& line)
                               {
                                   return line.find(text) != std::string::npos;
                               });
}

} // namespace

TEST_CASE("native_pack_admission", "[.][renderer-research][native-pack-admission]")
{
    const char* variable = std::getenv("REREVVED_NATIVE_PACK_CANDIDATE");
    if (!variable || !*variable)
    {
        SKIP("Set REREVVED_NATIVE_PACK_CANDIDATE to a candidate pack root to run this check");
    }
    const fs::path candidate = variable;
    REQUIRE(fs::exists(candidate / "identity.candidate.toml"));
    REQUIRE_FALSE(isReparsePoint(candidate));
    std::error_code stale;
    fs::remove(candidate / "admission.result.toml", stale);

    const auto  checked = checkCandidate(candidate);
    std::string text;
    for (const auto& line : checked.refusals)
    {
        std::fprintf(stderr, "refused: %s\n", line.c_str());
        text += line + "\n";
    }
    if (const char* report = std::getenv("REREVVED_NATIVE_PACK_REPORT"); report && *report)
        std::ofstream(report) << text;
    std::fprintf(stderr, "native pack admission: %zu refusals, %zu stages\n", checked.refusals.size(), checked.stages);
    if (checked.refusals.empty())
    {
        const auto& id = checked.loaded;
        std::ofstream(candidate / "admission.result.toml", std::ios::binary)
            << std::format("result = \"passed\"\npack_digest = \"{}\"\ncorpus_sha256 = \"{}\"\nadapter_sha256 = \"{}\"\ncompiler = \"{}\"\n", id.packDigest, id.corpusDigest, id.adapterDigest, id.compiler);
    }
    UNSCOPED_INFO(std::to_string(checked.refusals.size()) + " refusals; see the refused lines above");
    REQUIRE(checked.refusals.empty());
}

// What native startup does with a published pack: the pinned identity, the
// load and every registered family's admission.
TEST_CASE("native_pack_startup", "[.][renderer-research][native-pack-admission]")
{
    const char* variable = std::getenv("REREVVED_NATIVE_PACK_PUBLISHED");
    if (!variable || !*variable)
    {
        SKIP("Set REREVVED_NATIVE_PACK_PUBLISHED to a published pack root to run this check");
    }
    const NativeCorpusPackIdentity          trusted{ std::string(kPublishedShaderPackCorpusDigest), std::string(kPublishedShaderPackAdapterDigest), std::string(kPublishedShaderPackCompiler), std::string(kPublishedShaderPackDigest) };
    std::vector<NativeDrawFamily>           families;
    std::vector<std::string>                summaries;
    std::string                             error;
    std::shared_ptr<const NativeCorpusPack> player;
    const bool                              admitted = AdmitNativeDrawFamiliesFromPack(variable, {}, NativeShaderFormat::Dxil, trusted, families, summaries, error, NativeDrawFamilyRegistry(), &player, NativeShaderSource::Guest);
    for (std::size_t index = 0; index < summaries.size(); ++index)
        std::fprintf(stderr, "admitted: %s %s\n", std::string(NativeDrawFamilyRegistry()[index].name).c_str(), summaries[index].c_str());
    UNSCOPED_INFO(error);
    REQUIRE(admitted);
    REQUIRE(families.size() == NativeDrawFamilyRegistry().size());

    // A private reference pack can supply the guest inputs for an offline
    // replay of every stage, without putting those inputs in the player pack.
    const char* reference = std::getenv("REREVVED_NATIVE_PACK_REFERENCE");
    if (!reference || !*reference)
        return;
    std::shared_ptr<const NativeCorpusPack> offline;
    REQUIRE(LoadNativeShaderPack(reference, offline, error, NativeShaderFormat::Dxil, trusted));
    REQUIRE(offline->PreparedVertexStages().size() == player->PreparedVertexStages().size());
    for (const auto& prepared : offline->PreparedVertexStages())
    {
        const auto&               code = prepared.manifest().code;
        std::vector<std::uint8_t> container(72);
        const auto                put = [&](std::size_t at, std::uint32_t word)
        {
            for (unsigned j = 0; j < 4; ++j)
                container[at + j] = static_cast<std::uint8_t>(word >> (24 - j * 8));
        };
        put(0, 0x102A1101);
        put(4, 72);
        put(8, static_cast<std::uint32_t>(code.size()));
        put(24, 36);
        put(40, static_cast<std::uint32_t>(code.size()));
        container.insert(container.end(), code.begin(), code.end());
        const ReadMemory read = [&](std::uint64_t at, std::uint64_t size, bool physical) -> GuestBytes
        {
            if (physical || at < 0x1000 || at - 0x1000 + size > container.size())
                return {};
            const auto begin = container.begin() + static_cast<std::ptrdiff_t>(at - 0x1000);
            return std::vector<std::uint8_t>(begin, begin + static_cast<std::ptrdiff_t>(size));
        };
        INFO(prepared.manifest().id);
        REQUIRE(BindGuestVertexShader(0x1000, read, player->PreparedVertexStages(), error));
    }
    for (std::size_t i = 0; i < player->PreparedVertexStages().size(); ++i)
    {
        const auto* stage = player->PreparedVertexStages()[i].active();
        REQUIRE(stage);
        CHECK(stage->manifest().code == offline->PreparedVertexStages()[i].manifest().code);
        CHECK(vertexRefusal(*player, i).empty());
    }
}

// A synthetic candidate whose mesh family lists a vertex stage that samples a
// texture: the registered mesh admission refuses it through the same check.
TEST_CASE("native_pack_admission_registration", "[ctest][native-pack-admission][timeout-300]")
{
    using namespace corpus_fixture;
    const TempRoot temp;
    REQUIRE(temp.created());
    const auto candidate = temp.path() / "candidate";
    PackSpec   spec;
    spec.vsRequirements = replaceText(replaceText(vertexRequirements(), "textures = []", "textures = [{ slot = 16, dimension = \"2d\" }]"),
                                      "vertex_texture_fetch = false",
                                      "vertex_texture_fetch = true");
    spec.vsVariants     = { { textBytes("VSXX"), {}, false, false, "[{ slot = 16, descriptor_index = 0, dimension = \"2d\" }]" } };
    writeSpecPack(candidate, spec);
    writeText(candidate / "mesh" / "family.toml",
              "schema_version = 1\nfamily = \"mesh\"\ncontract = \"mesh.corpus.v1\"\nstages = [\"vs-main\", \"ps-main\"]\n"
              "pairs = [{ vertex = \"vs-main\", pixel = \"ps-main\" }]\n");
    const std::vector<std::string> stages{ "vs-main", "ps-main" }, families{ "panel", "mesh" };
    writeText(candidate / "pack.toml", packToml("[\"vs-main\", \"ps-main\"]", "[\"panel\", \"mesh\"]"));
    const auto digest = expectedPackDigest(candidate, stages, families);
    fs::rename(candidate / "pack.toml", candidate / "pack.candidate.toml");
    const std::string identity = std::format("corpus_sha256 = \"{}\"\nadapter_sha256 = \"{}\"\ncompiler = \"synthetic-compiler 1\"\npack_digest = \"{}\"\n",
                                             kCorpusDigest,
                                             kAdapterDigest,
                                             digest);
    writeText(candidate / "identity.candidate.toml", identity);

    const auto checked = checkCandidate(candidate);
    for (const auto& line : checked.refusals)
        UNSCOPED_INFO("refused: " + line);
    REQUIRE(checked.loaded.packDigest == digest);
    REQUIRE(mentions(checked, "family mesh: mesh_family_texture_slot: vs-main"));

    writeText(candidate / "identity.candidate.toml", replaceText(identity, "compiler = \"synthetic-compiler 1\"\n", ""));
    const auto unpinned = checkCandidate(candidate);
    REQUIRE((unpinned.refusals.size() == 1 && mentions(unpinned, "identity.candidate.toml lacks compiler")));
}
