#pragma once

// Synthetic corpus pack fixtures: no retail bytes. The vertex stage follows the
// resolver tests' layout (control flow in slots 0..2, vertex fetches at slots
// 3, 6 and 7, linkage-listed exports at 8 and 9); its other words are filler.

#include "gpu/d3d12/native_gameplay_shaders.h"
#include "gpu/guest_d3d/indexed_buffer_draw_inputs.h"
#include "gpu/guest_d3d/native_draw_shader_words.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <rex/crypto/sha256.h>

namespace corpus_fixture
{

using Bytes  = std::vector<std::uint8_t>;
namespace gd = rerevved::gpu::guest_d3d;

inline void putBE(Bytes& bytes, std::size_t offset, std::uint32_t value)
{
    for (unsigned c = 0; c < 4; ++c)
        bytes[offset + c] = static_cast<std::uint8_t>(value >> (24 - c * 8));
}

inline void setSlot(Bytes& code, unsigned slot, std::array<std::uint32_t, 3> words)
{
    for (unsigned lane = 0; lane < 3; ++lane)
        putBE(code, slot * 12 + lane * 4, words[lane]);
}

inline std::uint64_t execClause(std::uint32_t address, std::uint32_t count, std::uint32_t sequence)
{
    return (std::uint64_t(1) << 44) | (std::uint64_t(sequence) << 16) | (std::uint64_t(count) << 12) | address;
}

inline void setPair(Bytes& code, unsigned slot, std::uint64_t first, std::uint64_t second)
{
    setSlot(code, slot, { std::uint32_t(first), std::uint32_t(first >> 32) | std::uint32_t(second) << 16, std::uint32_t(second >> 16) });
}

inline std::array<std::uint32_t, 3> fetchTemplate(std::uint32_t destination, std::uint32_t swizzle)
{
    return { (1U << 19) | (destination << 12), swizzle, 0 };
}

constexpr std::uint32_t kXyzw = 0x688;

// The vertex stage's original words: fetches at slots 3, 6, 7 writing r1, r2
// and r3, exports at slots 8 and 9 writing interpolators 5 and 6.
inline Bytes vertexCode()
{
    Bytes code(132);
    setPair(code, 0, execClause(3, 1, 1), execClause(4, 2, 0));
    setPair(code, 1, execClause(6, 2, 5), execClause(8, 3, 0));
    setSlot(code, 3, fetchTemplate(1, kXyzw));
    setSlot(code, 4, { 0x11111111, 0x22222222, 0x33333333 });
    setSlot(code, 5, { 0xC8004444, 0x55555555, 0x66666666 });
    setSlot(code, 6, fetchTemplate(2, 0x6A8));
    setSlot(code, 7, fetchTemplate(3, kXyzw));
    setSlot(code, 8, { 0xC80A8005, 0x0B0B0B01, 0x0C0C0C01 });
    setSlot(code, 9, { 0xC80C8006, 0x0B0B0B02, 0x0C0C0C02 });
    // The filler ALU words at slots 4, 5 and 10 neither read nor write r0.
    setSlot(code, 10, { 0x00007777, 0x88888888, 0x99999999 });
    return code;
}

inline Bytes pixelCode()
{
    Bytes code(24);
    setSlot(code, 0, { 0xA0A0A0A0, 0xA1A1A1A1, 0xA2A2A2A2 });
    setSlot(code, 1, { 0xB0B0B0B0, 0xB1B1B1B1, 0xB2B2B2B2 });
    return code;
}

inline gd::CorpusVertexStage vertexManifest(std::string id, const Bytes& code = vertexCode())
{
    gd::CorpusVertexStage stage;
    stage.id                  = std::move(id);
    stage.code                = code;
    stage.wordDigest          = gd::IndexedBufferMicrocodeWordDigest(code);
    stage.header              = { 0, std::uint32_t(code.size()), 0x00130001, 0, 0, 0x0841, 1, 3, 1 };
    stage.fieldWords          = { 0x290 };
    stage.fetchRecords        = { 0x00000003, 0x00104006, 0x0010B007 };
    stage.interpolators       = { 0x00000350, 0x000202B0 };
    stage.linkageLists        = { { 0x1008 }, { 0x1009 } };
    stage.definitions.present = true;
    stage.definitions.header  = { 0x10, 0x20, 0x30, 0x40 };
    stage.definitions.floats.push_back({ 4, { 0x3F800000, 0, 0, 0 } });
    return stage;
}

inline std::filesystem::path freshRoot(std::string_view name)
{
    const auto root = std::filesystem::temp_directory_path() /
                      (std::string(name) + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    UNSCOPED_INFO("test directory must be fresh");
    REQUIRE(std::filesystem::create_directories(root));
    return root;
}

inline void writeFile(const std::filesystem::path& path, const void* data, std::size_t size)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    UNSCOPED_INFO("could not write test fixture");
    REQUIRE(bool(file));
}

inline void writeText(const std::filesystem::path& path, const std::string& text)
{
    writeFile(path, text.data(), text.size());
}

// Writes objects/<digest><extension> and returns the digest.
inline std::string putObject(const std::filesystem::path& root, const Bytes& bytes, std::string_view extension)
{
    const auto digest = rex::crypto::sha256(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    writeFile(root / "objects" / (digest + std::string(extension)), bytes.data(), bytes.size());
    return digest;
}

inline Bytes textBytes(std::string_view text)
{
    return { text.begin(), text.end() };
}

inline std::string list(const std::vector<std::uint32_t>& values)
{
    std::string text = "[";
    for (std::size_t index = 0; index < values.size(); ++index)
        text += (index ? ", " : "") + std::to_string(values[index]);
    return text + "]";
}

// The stage's fetch sites and exports as the translator's metadata reports
// them for vertexCode().
inline std::string vertexRequirements()
{
    return "[requirements]\nuses_loops = false\ntextures = []\nzero_descriptor_bias_slots = []\n"
           "vertex_texture_fetch = false\nfetch_destination_registers = [1, 2, 3]\n"
           "fetch_sites = [{ slot = 3, destination_register = 1, mini_fetch = false, predicated = false, predicate_condition = false }, "
           "{ slot = 6, destination_register = 2, mini_fetch = false, predicated = false, predicate_condition = false }, "
           "{ slot = 7, destination_register = 3, mini_fetch = false, predicated = false, predicate_condition = false }]\n"
           "export_sites = [{ slot = 8, original_destination = 5 }, { slot = 9, original_destination = 6 }]\n";
}

inline std::string pixelRequirements(const std::string& extra = {})
{
    return "[requirements]\nuses_loops = false\ntextures = []\nzero_descriptor_bias_slots = []\n" + extra +
           "inputs = [0, 3]\ncolor_targets = [0]\ndepth = false\nalpha_test_applicable = true\nsupported_alpha_functions = [4, 6]\n";
}

inline std::string reconstruction(const gd::CorpusVertexStage& stage)
{
    std::string text = "[reconstruction]\nheader = [";
    for (std::size_t index = 0; index < stage.header.size(); ++index)
        text += (index ? ", " : "") + std::to_string(stage.header[index]);
    text += "]\nfield_words = " + list(stage.fieldWords) + "\nfetch_records = " + list(stage.fetchRecords) +
            "\ninterpolators = " + list(stage.interpolators) + "\nlinkage_lists = [";
    for (std::size_t index = 0; index < stage.linkageLists.size(); ++index)
        text += (index ? ", " : "") + list(stage.linkageLists[index]);
    text += "]\n[reconstruction.definitions]\npresent = true\nheader = " +
            list({ stage.definitions.header.begin(), stage.definitions.header.end() }) + "\ntrailing_words = []\nfloats = [";
    for (std::size_t index = 0; index < stage.definitions.floats.size(); ++index)
        text += (index ? ", " : "") + std::string("{ register = ") + std::to_string(stage.definitions.floats[index].registerIndex) +
                ", values = " + list(stage.definitions.floats[index].values) + " }";
    return text + "]\nint4 = []\n";
}

inline const std::string kCorpusDigest(64, 'c');
inline const std::string kAdapterDigest(64, 'a');

// Writes a one-VS, one-PS pack and returns its stage ids. `spirv` adds a
// SPIR-V artifact beside the DXIL one.
struct Pack
{
    std::filesystem::path root;
    std::string           vertexId = "vs-main";
    std::string           pixelId  = "ps-main";
    std::string           dxilDigest, spirvDigest, vertexCodeDigest, pixelCodeDigest;
    std::string           vertexWordDigest, pixelWordDigest;
};

inline std::string packToml(const std::string& stages = "[\"vs-main\", \"ps-main\"]", const std::string& families = "[\"panel\"]")
{
    return "schema_version = 1\ncontrol_abi_version = 1\nmetadata_schema_version = 1\ncorpus_sha256 = \"" + kCorpusDigest +
           "\"\nstages = " + stages + "\nfamilies = " + families + "\n[toolchain]\nadapter_sha256 = \"" + kAdapterDigest +
           "\"\ncompiler = \"synthetic-compiler 1\"\n";
}

inline std::string variantToml(const Pack& pack, bool pixel, bool withSpirv, const std::string& extra = {})
{
    return std::string("[[variants]]\n") + "dxil = \"" + pack.dxilDigest + "\"\n" + (withSpirv ? "spirv = \"" + pack.spirvDigest + "\"\n" : "") +
           (pixel ? "centroid_inputs = []\n" : "") + "texture_bindings = []\n" + extra;
}

inline Pack writePack(std::string_view name, bool withSpirv = true)
{
    Pack pack;
    pack.root                  = freshRoot(name);
    const auto vsCode          = vertexCode();
    const auto psCode          = pixelCode();
    pack.vertexCodeDigest      = putObject(pack.root, vsCode, ".ucode.be.bin");
    pack.pixelCodeDigest       = putObject(pack.root, psCode, ".ucode.be.bin");
    pack.dxilDigest            = putObject(pack.root, textBytes("synthetic dxil body"), ".dxil");
    pack.spirvDigest           = putObject(pack.root, textBytes("synthetic spirv body"), ".spv");
    pack.vertexWordDigest      = gd::IndexedBufferMicrocodeWordDigest(vsCode);
    pack.pixelWordDigest       = gd::IndexedBufferMicrocodeWordDigest(psCode);
    const auto        manifest = vertexManifest(pack.vertexId);
    const std::string identity = "schema_version = 1\ncontainer_sha256 = \"" + std::string(64, '1') + "\"\ntranslation_sha256 = \"" + std::string(64, '2') + "\"\n";
    writeText(pack.root / "pack.toml", packToml());
    writeText(pack.root / "stages" / pack.vertexId / "stage.toml",
              identity + "id = \"" + pack.vertexId + "\"\nstage = \"vs\"\nword_sha256 = \"" + pack.vertexWordDigest + "\"\ncode_sha256 = \"" + pack.vertexCodeDigest +
                  "\"\n" + variantToml(pack, false, withSpirv) + vertexRequirements() + reconstruction(manifest));
    writeText(pack.root / "stages" / pack.pixelId / "stage.toml",
              identity + "id = \"" + pack.pixelId + "\"\nstage = \"ps\"\nword_sha256 = \"" + pack.pixelWordDigest + "\"\ncode_sha256 = \"" + pack.pixelCodeDigest +
                  "\"\n" + variantToml(pack, true, withSpirv) + pixelRequirements());
    writeText(pack.root / "panel" / "family.toml",
              "schema_version = 1\nfamily = \"panel\"\ncontract = \"panel.v1\"\nstages = [\"vs-main\", \"ps-main\"]\npairs = [{ vertex = \"vs-main\", pixel = \"ps-main\" }]\n");
    return pack;
}

// ---------------------------------------------------------------------------
// A pack written from a description, for tests that need stages other than the
// default pair. Each stage's artifacts are distinct objects named by their body.

struct VariantSpec
{
    Bytes                      body;
    std::vector<std::uint32_t> centroid;
    bool                       screenSpace = false;
    bool                       userClip    = false;
    std::string                bindings    = "[]";
};

struct PackSpec
{
    Bytes                                       vsCode = vertexCode();
    std::function<void(gd::CorpusVertexStage&)> mutateManifest;
    std::string                                 vsRequirements = vertexRequirements();
    std::vector<VariantSpec>                    vsVariants{ { textBytes("VSXX") } };
    Bytes                                       psCode         = pixelCode();
    std::string                                 psRequirements = pixelRequirements();
    std::vector<VariantSpec>                    psVariants{ { textBytes("PSXX"), {} } };
    // A second pixel stage with the same microcode and another translation.
    bool twinPixel = false;
    // The vertex stage's [reconstruction] table when it is not the manifest's.
    std::string vsReconstruction;
};

inline std::string replaceText(std::string text, const std::string& from, const std::string& to)
{
    const auto at = text.find(from);
    UNSCOPED_INFO("fixture text is missing: " + from);
    REQUIRE(at != std::string::npos);
    return text.replace(at, from.size(), to);
}

inline std::string variantsToml(const std::filesystem::path& root, const std::vector<VariantSpec>& variants, bool pixel)
{
    std::string text;
    for (const auto& variant : variants)
    {
        text += "[[variants]]\ndxil = \"" + putObject(root, variant.body, ".dxil") + "\"\n";
        if (pixel)
            text += "centroid_inputs = " + list(variant.centroid) + "\n";
        else
        {
            if (variant.screenSpace)
                text += "screen_space_position = true\n";
            if (variant.userClip)
                text += "user_clip_plane = true\n";
        }
        text += "texture_bindings = " + variant.bindings + "\n";
    }
    return text;
}

inline void writeSpecPack(const std::filesystem::path& root, const PackSpec& spec)
{
    const auto        vsDigest = putObject(root, spec.vsCode, ".ucode.be.bin");
    const auto        psDigest = putObject(root, spec.psCode, ".ucode.be.bin");
    const std::string vsWord   = gd::IndexedBufferMicrocodeWordDigest(spec.vsCode);
    const std::string psWord   = gd::IndexedBufferMicrocodeWordDigest(spec.psCode);
    auto              manifest = vertexManifest("vs-main", spec.vsCode);
    if (spec.mutateManifest)
        spec.mutateManifest(manifest);
    const auto identity = [](char translation)
    {
        return "schema_version = 1\ncontainer_sha256 = \"" + std::string(64, '1') + "\"\ntranslation_sha256 = \"" + std::string(64, translation) + "\"\n";
    };
    const auto pixelStage = [&](const std::string& id, char translation)
    {
        writeText(root / "stages" / id / "stage.toml",
                  identity(translation) + "id = \"" + id + "\"\nstage = \"ps\"\nword_sha256 = \"" + psWord + "\"\ncode_sha256 = \"" + psDigest + "\"\n" +
                      variantsToml(root, spec.psVariants, true) + spec.psRequirements);
    };
    writeText(root / "pack.toml", packToml(spec.twinPixel ? "[\"vs-main\", \"ps-main\", \"ps-twin\"]" : "[\"vs-main\", \"ps-main\"]"));
    writeText(root / "stages" / "vs-main" / "stage.toml",
              identity('2') + "id = \"vs-main\"\nstage = \"vs\"\nword_sha256 = \"" + vsWord + "\"\ncode_sha256 = \"" + vsDigest + "\"\n" +
                  variantsToml(root, spec.vsVariants, false) + spec.vsRequirements + (spec.vsReconstruction.empty() ? reconstruction(manifest) : spec.vsReconstruction));
    pixelStage("ps-main", '2');
    if (spec.twinPixel)
        pixelStage("ps-twin", '3');
    writeText(root / "panel" / "family.toml",
              "schema_version = 1\nfamily = \"panel\"\ncontract = \"panel.v1\"\nstages = [\"vs-main\", \"ps-main\"]\npairs = [{ vertex = \"vs-main\", pixel = \"ps-main\" }]\n");
}

// The registered family directories, as the admission registry names them.
inline const std::vector<std::string>& registeredFamilies()
{
    static const std::vector<std::string> names{ "panel", "label", "gfx", "mesh", "menu", "leader", "movie", "scene" };
    return names;
}

// Adds a manifest for each registered family that the pack lacks, each naming
// the default pair, and lists them in pack.toml.
inline void writeAllFamilies(const Pack& pack)
{
    std::string listed = "[";
    for (std::size_t index = 0; index < registeredFamilies().size(); ++index)
    {
        const auto& name = registeredFamilies()[index];
        listed += (index ? ", \"" : "\"") + name + "\"";
        writeText(pack.root / name / "family.toml",
                  "schema_version = 1\nfamily = \"" + name + "\"\ncontract = \"" + name + ".v1\"\nstages = [\"vs-main\", \"ps-main\"]\n");
    }
    listed += "]";
    writeText(pack.root / "pack.toml", packToml("[\"vs-main\", \"ps-main\"]", listed));
}

inline std::string readText(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return { std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
}

// The pack digest the loader reports: the line "<path> <sha256 of the file>"
// for pack.toml, each stage and each family, in listing order, hashed.
inline std::string expectedPackDigest(const std::filesystem::path& root, const std::vector<std::string>& stages, const std::vector<std::string>& families)
{
    std::vector<std::string> files{ "pack.toml" };
    for (const auto& id : stages)
        files.push_back("stages/" + id + "/stage.toml");
    for (const auto& name : families)
        files.push_back(name + "/family.toml");
    std::string manifest;
    for (const auto& file : files)
        manifest += file + " " + rex::crypto::sha256(readText(root / file)) + "\n";
    return rex::crypto::sha256(manifest);
}

} // namespace corpus_fixture
