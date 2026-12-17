#include "native_corpus_fixture.h"

#include "gpu/guest_d3d/native_draw_families.h"
#include "gpu/guest_d3d/scene_input_epoch.h"

#include <iostream>
#include <memory>

#include <catch2/catch_test_macros.hpp>

using namespace rerevved::gpu;
using namespace corpus_fixture;

namespace
{

struct Loaded
{
    bool             ok = false;
    std::string      error;
    NativeCorpusPack pack;
};

int admitCalls = 0;

// Stands in for a family's admission: the n-th call builds a family that
// reports n and a summary naming it.
bool admitCounting(std::shared_ptr<const NativeCorpusPack>, gd::ReadMemory, gd::NativeDrawFamily& family, std::string& summary, std::string&)
{
    const auto n = ++admitCalls;
    summary      = "n" + std::to_string(n);
    family       = [n](const gd::NativeDrawSubmission&, NativeDrawReplayRecipe&, std::string& detail)
    {
        detail = std::to_string(n);
        return gd::NativeDrawFamilyResult::Built;
    };
    return true;
}

bool admitRefusing(std::shared_ptr<const NativeCorpusPack>, gd::ReadMemory, gd::NativeDrawFamily&, std::string&, std::string& error)
{
    error = "synthetic refusal";
    return false;
}

NativeCorpusPackOptions optionsFor(NativeShaderFormat format = NativeShaderFormat::Dxil)
{
    NativeCorpusPackOptions options;
    options.format        = format;
    options.prepareVertex = &gd::PrepareCorpusVertexStage;
    return options;
}

Loaded load(const Pack& pack, const NativeCorpusPackOptions& options)
{
    Loaded loaded;
    loaded.ok = LoadNativeCorpusPack(pack.root, loaded.pack, loaded.error, options);
    return loaded;
}

void replaceOnce(const std::filesystem::path& path, const std::string& from, const std::string& to)
{
    auto       text = readText(path);
    const auto at   = text.find(from);
    UNSCOPED_INFO("fixture text is missing: " + from);
    REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
    writeText(path, text);
}

// Applies `mutate` to a fresh pack and requires the load to refuse with
// `reason` in its error and to leave the pack empty.
template <typename Mutate>
void refuses(const char* name, const std::string& reason, Mutate mutate, NativeShaderFormat format = NativeShaderFormat::Dxil, bool withSpirv = true)
{
    const auto pack = writePack("rerevved-corpus-pack-refusal", withSpirv);
    mutate(pack);
    const auto loaded = load(pack, optionsFor(format));
    if (loaded.ok || loaded.error.find(reason) == std::string::npos || loaded.pack.loaded() || !loaded.pack.stages().empty())
    {
        std::cerr << name << ": " << (loaded.ok ? "accepted" : loaded.error) << '\n';
        UNSCOPED_INFO(name);
        REQUIRE(false);
    }
}

std::filesystem::path stageFile(const Pack& pack, const std::string& id)
{
    return pack.root / "stages" / id / "stage.toml";
}

} // namespace

// A pack's load is counted as a scene input change (scene_input_epoch.h), whether it succeeds or refuses,
// and does not move the epoch word: the scene lane checks the entry's pack on every root.
TEST_CASE("native_corpus_pack_scene_input_epoch", "[ctest][native-corpus-pack]")
{
    const auto pack = writePack("rerevved-corpus-pack-epoch");
    {
        const auto epoch  = gd::SceneInputEpoch();
        const auto bumps  = gd::SceneInputBumps(gd::SceneInputSource::Pack);
        auto       loaded = load(pack, optionsFor());
        UNSCOPED_INFO(loaded.error);
        REQUIRE(loaded.ok);
        UNSCOPED_INFO("a pack loaded is counted and leaves the epoch");
        REQUIRE((gd::SceneInputEpoch() == epoch && gd::SceneInputBumps(gd::SceneInputSource::Pack) > bumps));
    }
    {
        auto       options            = optionsFor();
        const auto epoch              = gd::SceneInputEpoch();
        const auto bumps              = gd::SceneInputBumps(gd::SceneInputSource::Pack);
        options.expected.corpusDigest = "not the pack's digest";
        const auto loaded             = load(pack, options);
        UNSCOPED_INFO("a pack the load refuses is counted too");
        REQUIRE((!loaded.ok && gd::SceneInputEpoch() == epoch && gd::SceneInputBumps(gd::SceneInputSource::Pack) > bumps));
    }
}

TEST_CASE("native_corpus_pack", "[ctest][native-corpus-pack]")
{
    {
        const auto pack   = writePack("rerevved-corpus-pack");
        auto       loaded = load(pack, optionsFor());
        UNSCOPED_INFO(loaded.error);
        REQUIRE(loaded.ok);
        const auto& value = loaded.pack;
        UNSCOPED_INFO("a pack keeps its pinned identity, stage index and families");
        REQUIRE((value.loaded() && value.identity().corpusDigest == kCorpusDigest && value.identity().adapterDigest == kAdapterDigest &&
                 value.identity().compiler == "synthetic-compiler 1" && value.stages().size() == 2 && value.families().size() == 1));
        const auto* vertex = value.FindStage("vs-main");
        const auto* pixel  = value.FindStage("ps-main");
        UNSCOPED_INFO("stages carry kind, original word digest and artifact bytes of the requested format");
        REQUIRE((vertex && pixel && !vertex->pixel && pixel->pixel && vertex->wordDigest == pack.vertexWordDigest && pixel->wordDigest == pack.pixelWordDigest &&
                 vertex->variants.size() == 1 && vertex->variants[0].dxil && *vertex->variants[0].dxil == textBytes("synthetic dxil body") &&
                 vertex->variants[0].dxilDigest == pack.dxilDigest && !vertex->variants[0].spirv && vertex->variants[0].spirvDigest == pack.spirvDigest));
        UNSCOPED_INFO("equal artifacts share one loaded object");
        REQUIRE(vertex->variants[0].dxil == pixel->variants[0].dxil);
        UNSCOPED_INFO("the vertex stage keeps its static requirements");
        REQUIRE((vertex->requirements.fetchSites.size() == 3 && vertex->requirements.fetchSites[1].slot == 6 &&
                 vertex->requirements.fetchSites[2].destinationRegister == 3 && vertex->requirements.exportSites.size() == 2 &&
                 vertex->requirements.exportSites[0].slot == 8 && vertex->requirements.exportSites[1].originalDestination == 6 &&
                 vertex->requirements.fetchDestinationRegisters == std::vector<std::uint32_t>{ 1, 2, 3 }));
        UNSCOPED_INFO("the pixel stage keeps its static requirements");
        REQUIRE((pixel->requirements.inputs == std::vector<std::uint32_t>{ 0, 3 } && pixel->requirements.alphaTestApplicable &&
                 pixel->requirements.supportedAlphaFunctions == std::vector<std::uint32_t>{ 4, 6 } && !pixel->requirements.effectivePsC0xBits));
        UNSCOPED_INFO("a pixel stage resolves by its original word digest");
        bool ambiguous = true;
        REQUIRE((value.FindPixelStage(pack.pixelWordDigest, &ambiguous) == pixel && !ambiguous && !value.FindPixelStage(pack.vertexWordDigest) && !value.FindPixelStage("0")));
        UNSCOPED_INFO("the pack digest covers pack.toml, each stage and each family");
        REQUIRE((value.identity().packDigest == expectedPackDigest(pack.root, { "vs-main", "ps-main" }, { "panel" }) && value.identity().packDigest.size() == 64));
        UNSCOPED_INFO("vertex stages arrive prepared for the resolver, in pack order");
        REQUIRE((value.PreparedVertexStages().size() == 1 && value.PreparedVertexStages()[0].prepared() &&
                 value.PreparedVertexStages()[0].manifest().id == "vs-main" && value.VertexStage(0) == vertex && !value.VertexStage(1) &&
                 vertex->preparedIndex == 0));
        const auto* family = value.FindFamily("panel");
        UNSCOPED_INFO("families reference stage ids and carry their admission contract");
        REQUIRE((family && family->contract == "panel.v1" && family->stages.size() == 2 && family->pairs.size() == 1 && family->pairs[0].pixel == "ps-main"));

        // Loading is a move into a fresh object; a refused load empties it.
        NativeCorpusPack moved = std::move(loaded.pack);
        UNSCOPED_INFO("a moved pack keeps its stages");
        REQUIRE((moved.loaded() && moved.FindStage("ps-main")));

        auto options                   = optionsFor();
        options.expected.corpusDigest  = kCorpusDigest;
        options.expected.adapterDigest = kAdapterDigest;
        options.expected.compiler      = "synthetic-compiler 1";
        options.expected.packDigest    = expectedPackDigest(pack.root, { "vs-main", "ps-main" }, { "panel" });
        options.requiredFamilies       = { "panel" };
        UNSCOPED_INFO("a pack that carries the pinned identity and required families loads");
        REQUIRE(load(pack, options).ok);
        std::cout << "Corpus pack: identity, stage requirements, prepared resolver corpus and families load from a synthetic pack\n";
    }
    {
        // SPIR-V selects the other artifact and needs it present.
        const auto pack  = writePack("rerevved-corpus-pack-spirv");
        auto       spirv = load(pack, optionsFor(NativeShaderFormat::Spirv));
        UNSCOPED_INFO(spirv.error);
        REQUIRE((spirv.ok && spirv.pack.FindStage("vs-main")->variants[0].spirv && !spirv.pack.FindStage("vs-main")->variants[0].dxil &&
                 *spirv.pack.FindStage("ps-main")->variants[0].spirv == textBytes("synthetic spirv body")));
    }
    refuses("the SPIR-V format with only DXIL artifacts", "shader_format_missing: vs-main", [](const Pack&)
            {
            },
            NativeShaderFormat::Spirv,
            false);

    refuses("a newer pack schema", "corpus_pack_schema: pack.toml", [](const Pack& pack)
            {
                replaceOnce(pack.root / "pack.toml", "schema_version = 1", "schema_version = 2");
            });
    refuses("another control ABI", "corpus_pack_abi", [](const Pack& pack)
            {
                replaceOnce(pack.root / "pack.toml", "control_abi_version = 1", "control_abi_version = 2");
            });
    refuses("another metadata schema", "corpus_pack_metadata_schema", [](const Pack& pack)
            {
                replaceOnce(pack.root / "pack.toml", "metadata_schema_version = 1", "metadata_schema_version = 2");
            });
    refuses("an unknown pack key", "corpus_pack_unknown_key: pack.toml: extra", [](const Pack& pack)
            {
                replaceOnce(pack.root / "pack.toml", "families =", "extra = 1\nfamilies =");
            });
    refuses("a stage with an unknown key", "corpus_pack_unknown_key: vs-main: extra", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "vs-main"), "stage = \"vs\"", "stage = \"vs\"\nextra = 1");
            });
    refuses("a stage id that is not a plain name", "corpus_pack_id", [](const Pack& pack)
            {
                replaceOnce(pack.root / "pack.toml", "\"vs-main\", \"ps-main\"", "\"../outside\", \"ps-main\"");
            });
    refuses("a stage id with a dot-dot", "corpus_pack_id", [](const Pack& pack)
            {
                replaceOnce(pack.root / "pack.toml", "\"vs-main\", \"ps-main\"", "\"a..b\", \"ps-main\"");
            });
    refuses("a stage indexed twice", "corpus_pack_id: ps-main is indexed twice", [](const Pack& pack)
            {
                replaceOnce(pack.root / "pack.toml", "\"vs-main\", \"ps-main\"", "\"vs-main\", \"ps-main\", \"ps-main\"");
            });
    refuses("a stage whose id differs from its directory", "id differs from its directory", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "id = \"ps-main\"", "id = \"vs-main\"");
            });
    refuses("an indexed stage without a directory", "ps-missing", [](const Pack& pack)
            {
                replaceOnce(pack.root / "pack.toml", "\"ps-main\"]", "\"ps-main\", \"ps-missing\"]");
            });

    {
        const auto pack               = writePack("rerevved-corpus-pack-identity");
        auto       options            = optionsFor();
        options.expected.corpusDigest = std::string(64, 'd');
        UNSCOPED_INFO("another corpus identity is refused");
        REQUIRE((!load(pack, options).ok && load(pack, options).error.find("corpus_pack_identity") != std::string::npos));
        options.expected.corpusDigest  = kCorpusDigest;
        options.expected.adapterDigest = std::string(64, 'e');
        UNSCOPED_INFO("another translator identity is refused");
        REQUIRE((!load(pack, options).ok && load(pack, options).error.find("corpus_pack_identity") != std::string::npos));
        options.expected.adapterDigest = kAdapterDigest;
        options.expected.compiler      = "another compiler";
        UNSCOPED_INFO("another compiler identity is refused");
        REQUIRE((!load(pack, options).ok && load(pack, options).error.find("corpus_pack_identity") != std::string::npos));
        options.expected.compiler   = {};
        options.expected.packDigest = std::string(64, 'f');
        UNSCOPED_INFO("another pack digest is refused");
        REQUIRE((!load(pack, options).ok && load(pack, options).error.find("corpus_pack_identity") != std::string::npos));
        options.expected.packDigest = {};
        options.requiredFamilies    = { "panel", "label" };
        UNSCOPED_INFO("a required family the pack lacks is refused");
        REQUIRE((!load(pack, options).ok && load(pack, options).error.find("corpus_pack_family: label is missing") != std::string::npos));
        options.requiredFamilies = {};
        options.prepareVertex    = nullptr;
        UNSCOPED_INFO("a load without a vertex preparer is refused");
        REQUIRE((!load(pack, options).ok && load(pack, options).error.find("corpus_pack_options") != std::string::npos));
    }

    refuses("a tampered artifact", "does not match its digest", [](const Pack& pack)
            {
                const auto bad = textBytes("tampered artifact body");
                writeFile(pack.root / "objects" / (pack.dxilDigest + ".dxil"), bad.data(), bad.size());
            });
    refuses("a missing artifact", "dxil", [](const Pack& pack)
            {
                std::filesystem::remove(pack.root / "objects" / (pack.dxilDigest + ".dxil"));
            });
    refuses("an oversize artifact", "outside the byte bound", [](const Pack& pack)
            {
                const Bytes big(4U * 1024U * 1024U + 1U, 0);
                writeFile(pack.root / "objects" / (pack.dxilDigest + ".dxil"), big.data(), big.size());
            });
    refuses("microcode that does not match its word digest", "the microcode does not match word_sha256", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "word_sha256 = \"" + pack.pixelWordDigest + "\"", "word_sha256 = \"" + std::string(64, '3') + "\"");
            });
    refuses("microcode that is not whole instructions", "the microcode does not match word_sha256", [](const Pack& pack)
            {
                const auto odd    = textBytes("0123456789abcdef");
                const auto digest = putObject(pack.root, odd, ".ucode.be.bin");
                replaceOnce(stageFile(pack, "ps-main"), pack.pixelCodeDigest, digest);
            });
    refuses("a digest field that is not a digest", "must be a SHA-256 digest", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "word_sha256 = \"" + pack.pixelWordDigest + "\"", "word_sha256 = \"ABC\"");
            });
    refuses("a stage kind that is neither vs nor ps", "stage must be vs or ps", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "stage = \"ps\"", "stage = \"gs\"");
            });
    refuses("a vertex stage that fails its resolver preparation", "corpus_stage_prepare: vs-main", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "vs-main"), "fetch_records = [3, 1064966, 1093639]", "fetch_records = [3, 1064966]");
            });
    refuses("a pixel stage with a reconstruction", "corpus_pack_unknown_key: ps-main: reconstruction", [](const Pack& pack)
            {
                auto text = readText(stageFile(pack, "ps-main"));
                writeText(stageFile(pack, "ps-main"), text + "[reconstruction]\nheader = []\n");
            });

    // Requirement fields.
    refuses("a texture of an unknown dimension", "corpus_pack_texture_dimension", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "textures = []", "textures = [{ slot = 0, dimension = \"4d\" }]");
            });
    refuses("texture slots out of order", "texture slots must ascend", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "textures = []", "textures = [{ slot = 3, dimension = \"2d\" }, { slot = 1, dimension = \"2d\" }]");
            });
    refuses("a zero-bias slot that is not a texture", "a zero-bias slot is not a texture slot", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "zero_descriptor_bias_slots = []", "zero_descriptor_bias_slots = [2]");
            });
    refuses("another effective c0.x", "effective_ps_c0_x_bits must be 1069547520", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "inputs = [0, 3]", "effective_ps_c0_x_bits = 1065353216\ninputs = [0, 3]");
            });
    refuses("an unimplemented alpha function", "supported_alpha_functions admits only 4 and 6", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "supported_alpha_functions = [4, 6]", "supported_alpha_functions = [4, 5]");
            });
    refuses("an interpolator input beyond the sixteen", "inputs: expected ascending unique values below 16", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "inputs = [0, 3]", "inputs = [0, 16]");
            });
    refuses("a fetch destination outside the switch set", "a fetch destination is not in fetch_destination_registers", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "vs-main"), "fetch_destination_registers = [1, 2, 3]", "fetch_destination_registers = [1, 2]");
            });
    refuses("a fetch slot listed twice", "a fetch slot is listed twice", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "vs-main"), "slot = 6, destination_register = 2", "slot = 3, destination_register = 2");
            });
    refuses("an export destination beyond the interpolators", "an export destination exceeds the interpolators", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "vs-main"), "original_destination = 6", "original_destination = 16");
            });

    // Variants.
    refuses("a variant without an artifact", "a variant needs a dxil or spirv artifact", [](const Pack& pack)
            {
                auto text = readText(stageFile(pack, "ps-main"));
                text.replace(text.find("dxil = \"" + pack.dxilDigest + "\"\n"), std::string("dxil = \"" + pack.dxilDigest + "\"\n").size(), "");
                text.replace(text.find("spirv = \"" + pack.spirvDigest + "\"\n"), std::string("spirv = \"" + pack.spirvDigest + "\"\n").size(), "");
                writeText(stageFile(pack, "ps-main"), text);
            });
    refuses("a centroid input the stage does not declare", "a centroid input is not declared", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "centroid_inputs = []", "centroid_inputs = [1]");
            });
    refuses("a pixel variant without its centroid set", "centroid_inputs", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "centroid_inputs = []\n", "");
            });
    refuses("a vertex variant with a centroid set", "corpus_pack_unknown_key: vs-main: variant: centroid_inputs", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "vs-main"), "texture_bindings = []", "centroid_inputs = []\ntexture_bindings = []");
            });
    refuses("a screen-space user-clip wrapper", "a user clip plane requires guest clipping", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "vs-main"), "texture_bindings = []", "screen_space_position = true\nuser_clip_plane = true\ntexture_bindings = []");
            });
    refuses("a repeated variant", "duplicate_stage_variant: ps-main", [](const Pack& pack)
            {
                auto       text    = readText(stageFile(pack, "ps-main"));
                const auto variant = text.substr(text.find("[[variants]]"), text.find("[requirements]") - text.find("[[variants]]"));
                writeText(stageFile(pack, "ps-main"), text + variant);
            });
    refuses("a binding table that omits the stage's texture", "the table omits a texture of the stage", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "textures = []", "textures = [{ slot = 0, dimension = \"2d\" }]");
            });
    refuses("a 1d texture whose table row says 2d", "the table omits a texture of the stage", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "textures = []", "textures = [{ slot = 4, dimension = \"1d\" }]");
                replaceOnce(stageFile(pack, "ps-main"), "texture_bindings = []", "texture_bindings = [{ slot = 4, descriptor_index = 0, dimension = \"2d\" }]");
            });
    refuses("a binding table with a wrong descriptor index", "descriptor_index equal the rank", [](const Pack& pack)
            {
                replaceOnce(stageFile(pack, "ps-main"), "textures = []", "textures = [{ slot = 4, dimension = \"2d\" }]");
                replaceOnce(stageFile(pack, "ps-main"), "texture_bindings = []", "texture_bindings = [{ slot = 4, descriptor_index = 1, dimension = \"2d\" }]");
            });
    {
        // The table holds this stage's texture and, scoped to a pair, another slot.
        const auto pack = writePack("rerevved-corpus-pack-bindings");
        replaceOnce(stageFile(pack, "ps-main"), "textures = []", "textures = [{ slot = 4, dimension = \"cube\" }]");
        replaceOnce(stageFile(pack, "ps-main"), "zero_descriptor_bias_slots = []", "zero_descriptor_bias_slots = [4]");
        replaceOnce(stageFile(pack, "ps-main"), "texture_bindings = []", "texture_bindings = [{ slot = 1, descriptor_index = 0, dimension = \"2d\" }, { slot = 4, descriptor_index = 1, dimension = \"cube\" }]");
        const auto loaded = load(pack, optionsFor());
        UNSCOPED_INFO(loaded.error);
        REQUIRE(loaded.ok);
        const auto& variant = loaded.pack.FindStage("ps-main")->variants[0];
        UNSCOPED_INFO("a pair-scoped table keeps its slots, ranks and dimensions");
        REQUIRE((variant.textureBindings.size() == 2 && variant.textureBindings[1].slot == 4 && variant.textureBindings[1].descriptorIndex == 1 &&
                 variant.textureBindings[1].dimension == NativeDrawReplayTextureDimension::TextureCube &&
                 loaded.pack.FindStage("ps-main")->requirements.zeroDescriptorBiasSlots == std::vector<std::uint32_t>{ 4 }));
    }

    {
        // A 1d slot is its own dimension in the stage and in the pair's table.
        const auto pack = writePack("rerevved-corpus-pack-one-d");
        replaceOnce(stageFile(pack, "ps-main"), "textures = []", "textures = [{ slot = 4, dimension = \"1d\" }]");
        replaceOnce(stageFile(pack, "ps-main"), "zero_descriptor_bias_slots = []", "zero_descriptor_bias_slots = [4]");
        replaceOnce(stageFile(pack, "ps-main"), "texture_bindings = []", "texture_bindings = [{ slot = 1, descriptor_index = 0, dimension = \"2d\" }, { slot = 4, descriptor_index = 1, dimension = \"1d\" }]");
        const auto loaded = load(pack, optionsFor());
        UNSCOPED_INFO(loaded.error);
        REQUIRE(loaded.ok);
        const auto* stage = loaded.pack.FindStage("ps-main");
        UNSCOPED_INFO("a 1d slot is kept as 1d, not 2d, in the requirements and the table");
        REQUIRE((stage->requirements.textures.size() == 1 && stage->requirements.textures[0].dimension == NativeDrawReplayTextureDimension::Texture1D &&
                 stage->requirements.textures[0].dimension != NativeDrawReplayTextureDimension::Texture2D && stage->requirements.volumeTextureSlots.empty() &&
                 stage->variants[0].textureBindings.size() == 2 && stage->variants[0].textureBindings[0].dimension == NativeDrawReplayTextureDimension::Texture2D &&
                 stage->variants[0].textureBindings[1].descriptorIndex == 1 && stage->variants[0].textureBindings[1].dimension == NativeDrawReplayTextureDimension::Texture1D));
    }

    {
        // A translated 3D pixel texture keeps the stage in the pack, outside the
        // descriptor table; the draw that uses it refuses.
        const auto pack = writePack("rerevved-corpus-pack-volume");
        replaceOnce(stageFile(pack, "ps-main"), "textures = []", "textures = [{ slot = 1, dimension = \"2d\" }, { slot = 4, dimension = \"3d\" }]");
        replaceOnce(stageFile(pack, "ps-main"), "zero_descriptor_bias_slots = []", "zero_descriptor_bias_slots = [1, 4]");
        replaceOnce(stageFile(pack, "ps-main"), "texture_bindings = []", "texture_bindings = [{ slot = 1, descriptor_index = 0, dimension = \"2d\" }]");
        const auto loaded = load(pack, optionsFor());
        UNSCOPED_INFO(loaded.error);
        REQUIRE(loaded.ok);
        const auto& requirements = loaded.pack.FindStage("ps-main")->requirements;
        UNSCOPED_INFO("the 3d slot is recorded apart from the descriptor textures and may be a zero-bias slot");
        REQUIRE((requirements.volumeTextureSlots == std::vector<std::uint32_t>{ 4 } && requirements.textures.size() == 1 && requirements.textures[0].slot == 1 &&
                 requirements.zeroDescriptorBiasSlots == std::vector<std::uint32_t>{ 1, 4 }));
    }
    {
        // A vertex stage with no fetch records stays in the pack too.
        const auto pack = writePack("rerevved-corpus-pack-no-fetch");
        replaceOnce(stageFile(pack, "vs-main"), "header = [0, 132, 1245185, 0, 0, 2113, 1, 3, 1]", "header = [0, 132, 1245185, 0, 0, 2113, 1, 0, 1]");
        replaceOnce(stageFile(pack, "vs-main"), "fetch_records = [3, 1064966, 1093639]", "fetch_records = []");
        replaceOnce(stageFile(pack, "vs-main"), "fetch_destination_registers = [1, 2, 3]", "fetch_destination_registers = []");
        auto text = readText(stageFile(pack, "vs-main"));
        text.replace(text.find("fetch_sites = ["), text.find("export_sites") - text.find("fetch_sites = ["), "fetch_sites = []\n");
        writeText(stageFile(pack, "vs-main"), text);
        const auto loaded = load(pack, optionsFor());
        UNSCOPED_INFO(loaded.error);
        REQUIRE(loaded.ok);
        UNSCOPED_INFO("the stage keeps no fetch sites and is still prepared for the resolver");
        REQUIRE((loaded.pack.FindStage("vs-main")->requirements.fetchSites.empty() && loaded.pack.PreparedVertexStages()[0].fetchSlots().empty()));
    }
    {
        // Two pixel stages with one microcode cannot be told apart by a draw.
        PackSpec spec;
        spec.twinPixel  = true;
        const auto root = freshRoot("rerevved-corpus-pack-twin");
        writeSpecPack(root, spec);
        NativeCorpusPack pack;
        std::string      error;
        UNSCOPED_INFO(error);
        REQUIRE(LoadNativeCorpusPack(root, pack, error, optionsFor()));
        const auto digest    = pack.FindStage("ps-main")->wordDigest;
        bool       ambiguous = false;
        UNSCOPED_INFO("the lookup refuses the shared microcode and says why");
        REQUIRE((!pack.FindPixelStage(digest, &ambiguous) && ambiguous && !pack.FindPixelStage(digest)));
        UNSCOPED_INFO("both stages stay addressable by id");
        REQUIRE((pack.FindStage("ps-main") && pack.FindStage("ps-twin") && pack.FindStage("ps-twin")->translationDigest != pack.FindStage("ps-main")->translationDigest));
    }
    {
        // Stage requirements are bound by the pack digest: dropping a stage's
        // LOD-bias guard keeps every object digest valid, and only the pin sees it.
        const auto pack = writePack("rerevved-corpus-pack-tamper");
        replaceOnce(stageFile(pack, "ps-main"), "textures = []", "textures = [{ slot = 4, dimension = \"2d\" }]");
        replaceOnce(stageFile(pack, "ps-main"), "zero_descriptor_bias_slots = []", "zero_descriptor_bias_slots = [4]");
        replaceOnce(stageFile(pack, "ps-main"), "texture_bindings = []", "texture_bindings = [{ slot = 4, descriptor_index = 0, dimension = \"2d\" }]");
        auto options                = optionsFor();
        options.expected.packDigest = expectedPackDigest(pack.root, { "vs-main", "ps-main" }, { "panel" });
        UNSCOPED_INFO("the pack that carries the pinned digest loads");
        REQUIRE(load(pack, options).ok);
        replaceOnce(stageFile(pack, "ps-main"), "zero_descriptor_bias_slots = [4]", "zero_descriptor_bias_slots = []");
        const auto without = load(pack, optionsFor());
        UNSCOPED_INFO("without the pin the tampered stage loads with its guard gone");
        REQUIRE((without.ok && without.pack.FindStage("ps-main")->requirements.zeroDescriptorBiasSlots.empty()));
        const auto pinned = load(pack, options);
        UNSCOPED_INFO("with the pin the tampered stage is refused");
        REQUIRE((!pinned.ok && pinned.error.find("corpus_pack_identity") != std::string::npos));
    }
    {
        // The startup loader pins the whole identity and every registered family.
        const auto pack = writePack("rerevved-corpus-pack-startup");
        writeAllFamilies(pack);
        NativeCorpusPackIdentity pinned;
        pinned.corpusDigest  = kCorpusDigest;
        pinned.adapterDigest = kAdapterDigest;
        pinned.compiler      = "synthetic-compiler 1";
        pinned.packDigest    = expectedPackDigest(pack.root, { "vs-main", "ps-main" }, registeredFamilies());
        std::shared_ptr<const NativeCorpusPack> loaded;
        std::string                             error;
        UNSCOPED_INFO(error);
        REQUIRE((gd::LoadNativeShaderPack(pack.root, loaded, error, NativeShaderFormat::Dxil, pinned) && loaded && loaded->families().size() == 8));
        for (const auto field : { 0, 1, 2, 3 })
        {
            auto partial = pinned;
            (field == 0 ? partial.corpusDigest : field == 1 ? partial.adapterDigest
                                             : field == 2   ? partial.compiler
                                                            : partial.packDigest)
                .clear();
            std::shared_ptr<const NativeCorpusPack> refused;
            UNSCOPED_INFO("an unpinned field is refused: " + std::to_string(field));
            REQUIRE((!gd::LoadNativeShaderPack(pack.root, refused, error, NativeShaderFormat::Dxil, partial) && !refused &&
                     error.find("corpus_pack_identity_unpinned") != std::string::npos));
        }
        std::shared_ptr<const NativeCorpusPack> refused;
        UNSCOPED_INFO("an empty identity pins nothing and is refused");
        REQUIRE((!gd::LoadNativeShaderPack(pack.root, refused, error, NativeShaderFormat::Dxil, {}) && !refused));

        // A pack that lists only the panel family has no manifest for the other
        // seven, migrated or not.
        const auto partialPack = writePack("rerevved-corpus-pack-startup-partial");
        auto       partialPins = pinned;
        partialPins.packDigest = expectedPackDigest(partialPack.root, { "vs-main", "ps-main" }, { "panel" });
        UNSCOPED_INFO("a pack missing registered families is refused");
        REQUIRE((!gd::LoadNativeShaderPack(partialPack.root, refused, error, NativeShaderFormat::Dxil, partialPins) && !refused &&
                 error.find("corpus_pack_family:") != std::string::npos && error.find("is missing") != std::string::npos));
        // The player only needs the translations and the pinned manifests.
        for (const auto& digest : { pack.vertexCodeDigest, pack.pixelCodeDigest })
            REQUIRE(std::filesystem::remove(pack.root / "objects" / (digest + ".ucode.be.bin")));
        for (const auto format : { NativeShaderFormat::Dxil, NativeShaderFormat::Spirv })
        {
            REQUIRE(gd::LoadNativeShaderPack(pack.root, loaded, error, format, pinned, NativeShaderSource::Guest));
            REQUIRE(loaded->PreparedVertexStages().size() == 1);
            CHECK_FALSE(loaded->PreparedVertexStages().front().active());
            CHECK(loaded->FindPixelStage(pack.pixelWordDigest) != nullptr);
        }
        REQUIRE_FALSE(gd::LoadNativeShaderPack(pack.root, refused, error, NativeShaderFormat::Dxil, pinned));
        pinned.packDigest = std::string(64, '0');
        UNSCOPED_INFO("a pack that is not the pinned build is refused");
        REQUIRE((!gd::LoadNativeShaderPack(pack.root, refused, error, NativeShaderFormat::Dxil, pinned, NativeShaderSource::Guest) && !refused && error.find("corpus_pack_identity") != std::string::npos));
    }
    {
        // Startup's admission: one pack load, then every registered family from it.
        const auto pack = writePack("rerevved-corpus-pack-admission");
        writeAllFamilies(pack);
        NativeCorpusPackIdentity pinned;
        pinned.corpusDigest  = kCorpusDigest;
        pinned.adapterDigest = kAdapterDigest;
        pinned.compiler      = "synthetic-compiler 1";
        pinned.packDigest    = expectedPackDigest(pack.root, { "vs-main", "ps-main" }, registeredFamilies());
        std::vector<gd::NativeDrawFamilyRegistration> counting(gd::NativeDrawFamilyRegistry().begin(), gd::NativeDrawFamilyRegistry().end());
        for (auto& registration : counting)
            registration.admitPack = &admitCounting;
        std::vector<gd::NativeDrawFamily> families;
        std::vector<std::string>          summaries;
        std::string                       error;

        admitCalls = 0;
        UNSCOPED_INFO(error);
        REQUIRE(gd::AdmitNativeDrawFamiliesFromPack(pack.root, {}, NativeShaderFormat::Dxil, pinned, families, summaries, error, counting));
        UNSCOPED_INFO("every registered family is admitted, in registry order");
        REQUIRE((families.size() == counting.size() && summaries.size() == counting.size() && admitCalls == int(counting.size())));
        for (std::size_t index = 0; index < families.size(); ++index)
        {
            gd::NativeDrawSubmission submission;
            NativeDrawReplayRecipe   recipe;
            std::string              detail;
            REQUIRE((families[index](submission, recipe, detail) == gd::NativeDrawFamilyResult::Built && detail == std::to_string(index + 1) && summaries[index] == "n" + std::to_string(index + 1)));
        }

        auto wrong       = pinned;
        wrong.packDigest = std::string(64, '0');
        admitCalls       = 0;
        UNSCOPED_INFO("a pack that is not the pinned build is refused before any family is admitted");
        REQUIRE((!gd::AdmitNativeDrawFamiliesFromPack(pack.root, {}, NativeShaderFormat::Dxil, wrong, families, summaries, error, counting) && families.empty() &&
                 summaries.empty() && admitCalls == 0 && error.find("corpus_pack_identity") != std::string::npos));

        auto refusing         = counting;
        refusing[3].admitPack = &admitRefusing;
        admitCalls            = 0;
        UNSCOPED_INFO("a family refusal refuses startup and names the family");
        REQUIRE((!gd::AdmitNativeDrawFamiliesFromPack(pack.root, {}, NativeShaderFormat::Dxil, pinned, families, summaries, error, refusing) && families.empty() && summaries.empty() &&
                 admitCalls == 3 && error.find(std::string(refusing[3].name)) != std::string::npos && error.find("synthetic refusal") != std::string::npos));

        auto unmigrated         = counting;
        unmigrated[5].admitPack = nullptr;
        UNSCOPED_INFO("a family without a pack admission refuses startup and names the family");
        REQUIRE((!gd::AdmitNativeDrawFamiliesFromPack(pack.root, {}, NativeShaderFormat::Dxil, pinned, families, summaries, error, unmigrated) && families.empty() &&
                 error.find(std::string(unmigrated[5].name)) != std::string::npos));

        UNSCOPED_INFO("the registered families refuse a pack whose manifests state other contracts, naming the first");
        REQUIRE((!gd::AdmitNativeDrawFamiliesFromPack(pack.root, {}, NativeShaderFormat::Dxil, pinned, families, summaries, error, gd::NativeDrawFamilyRegistry()) && families.empty() &&
                 error.find(std::string(gd::NativeDrawFamilyRegistry()[0].name)) != std::string::npos));
    }

    {
        // The translation numbers its sites in its own order; a stage whose clauses
        // run slots out of numeric order keeps the whole pack.
        const auto pack   = writePack("rerevved-corpus-pack-site-order");
        auto       text   = readText(stageFile(pack, "vs-main"));
        const auto first  = text.find("{ slot = 3, ");
        const auto second = text.find("{ slot = 6, ");
        const auto third  = text.find("{ slot = 7, ");
        REQUIRE((first != std::string::npos && first < second && second < third));
        const auto firstSite  = text.substr(first, second - first);
        const auto secondSite = text.substr(second, third - second);
        text.replace(first, third - first, secondSite + firstSite);
        writeText(stageFile(pack, "vs-main"), text);
        const auto loaded = load(pack, optionsFor());
        UNSCOPED_INFO(loaded.error);
        REQUIRE(loaded.ok);
        const auto& sites = loaded.pack.FindStage("vs-main")->requirements.fetchSites;
        UNSCOPED_INFO("the sites keep the translation's order");
        REQUIRE((sites.size() == 3 && sites[0].slot == 6 && sites[1].slot == 3 && sites[2].slot == 7));
    }

    // Families.
    refuses("a family naming an unindexed stage", "corpus_pack_family: panel: stage ps-gone is unindexed or repeated", [](const Pack& pack)
            {
                replaceOnce(pack.root / "panel" / "family.toml", "stages = [\"vs-main\", \"ps-main\"]", "stages = [\"vs-main\", \"ps-gone\"]");
            });
    refuses("a family whose name differs from its directory", "family differs from its directory", [](const Pack& pack)
            {
                replaceOnce(pack.root / "panel" / "family.toml", "family = \"panel\"", "family = \"label\"");
            });
    refuses("a family pair of the wrong kinds", "a pair names a missing or mis-kinded stage", [](const Pack& pack)
            {
                replaceOnce(pack.root / "panel" / "family.toml", "{ vertex = \"vs-main\", pixel = \"ps-main\" }", "{ vertex = \"ps-main\", pixel = \"vs-main\" }");
            });
    refuses("a family without stages", "corpus_pack_family: panel: no stages", [](const Pack& pack)
            {
                replaceOnce(pack.root / "panel" / "family.toml", "stages = [\"vs-main\", \"ps-main\"]\npairs = [{ vertex = \"vs-main\", pixel = \"ps-main\" }]\n", "stages = []\n");
            });
    refuses("a family directory with no manifest", "family.toml", [](const Pack& pack)
            {
                std::filesystem::remove(pack.root / "panel" / "family.toml");
            });
    std::cout << "Corpus pack: schema, ABI, identity, digest, path, format, requirement, variant and family refusals\n";
}
