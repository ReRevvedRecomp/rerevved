#pragma once

#include "gpu/d3d12/native_gameplay_shaders.h"
#include "native_draw_shader_words.h"
#include "native_frame_assembler.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rerevved::gpu::guest_d3d
{

using NativeDrawFamilyShader = std::shared_ptr<const NativeGameplayShaderInterface>;

enum class NativeDrawFamilyResult
{
    NotMine, // `detail` is empty; the next family is tried
    Built,
    Refused, // `detail` names the reason, if any; composition stops
};

using NativeDrawFamily = std::function<NativeDrawFamilyResult(const NativeDrawSubmission&, NativeDrawReplayRecipe&, std::string& detail)>;

// A reader that returns false with an empty error leaves the submission to the next family; one with an error
// refuses it. Once the reader accepts, the builder's result is final.
template <typename Inputs, typename Reader, typename Builder>
NativeDrawFamily MakeReaderDrawFamily(Reader reader, Builder builder)
{
    return [reader = std::move(reader), builder = std::move(builder)](const NativeDrawSubmission& submission, NativeDrawReplayRecipe& draw, std::string& detail)
    {
        Inputs inputs;
        struct Recycle
        {
            Inputs& inputs;
            ~Recycle()
            {
                if constexpr (requires { ReturnDrawInputs(std::move(inputs)); })
                    ReturnDrawInputs(std::move(inputs));
                else if constexpr (requires { inputs.state; })
                    ReturnStateBuffer(std::move(inputs.state));
            }
        } recycle{ inputs };
        if (reader(submission, inputs, detail))
            return builder(inputs, draw, detail) ? NativeDrawFamilyResult::Built : NativeDrawFamilyResult::Refused;
        return detail.empty() ? NativeDrawFamilyResult::NotMine : NativeDrawFamilyResult::Refused;
    };
}

struct NativeDrawFamilyRegistration
{
    std::string_view name; // log name, as in "<name> family admitted"
    std::string_view directory;
    std::string_view source; // what `directory` holds, as in "not a usable <source>"
    bool (*admit)(const std::filesystem::path& source, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error);
    // The family shares ownership of the pack, so its digest views stay valid as long as it lives.
    bool (*admitPack)(std::shared_ptr<const NativeCorpusPack> pack, ReadMemory read, NativeDrawFamily& family, std::string& summary, std::string& error) = nullptr;
};

inline constexpr std::string_view kPublishedShaderPackCorpusDigest  = "146d8ffe01981cacd26053cb62aa6994a9d51a2b4e60eeba227ae586c75be519";
inline constexpr std::string_view kPublishedShaderPackAdapterDigest = "d0fb040b0d1c68bb6e784aadeb179ad6eab672fb3b1a3df9036f304b7b3cde7b";
inline constexpr std::string_view kPublishedShaderPackCompiler      = "dxc a0ea17e77bca8eaf/1220478c87af9755/e038a9755387fc39";
inline constexpr std::string_view kPublishedShaderPackDigest        = "f77a63fb7aecc7b33896c438e792220d68e8e48731d80bdcf5dad568dc544ef2";

void PublishGuestShaderPack(const std::shared_ptr<const NativeCorpusPack>& pack);
void ObserveGuestVertexShader(std::uint32_t container) noexcept;

// `expected` must pin the corpus, adapter, compiler and pack digests: a pack is trusted only as the build that
// recorded those identities produced it. The pack must list a manifest for every registered family, migrated
// or not.
bool LoadNativeShaderPack(const std::filesystem::path&             directory,
                          std::shared_ptr<const NativeCorpusPack>& pack,
                          std::string&                             error,
                          NativeShaderFormat                       format,
                          const NativeCorpusPackIdentity&          expected,
                          NativeShaderSource                       source = NativeShaderSource::OfflinePack);

bool AdmitNativeDrawFamiliesFromPack(const std::filesystem::path&                  directory,
                                     const ReadMemory&                             read,
                                     NativeShaderFormat                            format,
                                     const NativeCorpusPackIdentity&               expected,
                                     std::vector<NativeDrawFamily>&                families,
                                     std::vector<std::string>&                     summaries,
                                     std::string&                                  error,
                                     std::span<const NativeDrawFamilyRegistration> registry,
                                     std::shared_ptr<const NativeCorpusPack>*      packOut = nullptr,
                                     NativeShaderSource                            source  = NativeShaderSource::OfflinePack);

bool MakeNativeCorpusDraw(const NativeCorpusPack&     pack,
                          const SolidDrawInputs&      inputs,
                          const CorpusVertexIdentity& identity,
                          NativeCorpusDraw&           draw,
                          std::string&                error);

// The guest loads each shader object's literal records over the device constants, as 0x826ADB98 does: the
// vertex stage's, then the pixel stage's, so the last record of a register wins.
bool OverlayShaderLiterals(std::span<std::uint32_t>                                 registers,
                           std::span<const std::pair<std::uint32_t, std::uint32_t>> vertexRecords,
                           std::span<const std::pair<std::uint32_t, std::uint32_t>> pixelRecords,
                           std::string&                                             error);

// `read` with the device's shader object pair (G+0x3194) answered from the draw's own captured objects: the
// live shadow may already serve another draw.
ReadMemory NativeDrawObjectSnapshot(const ReadMemory& read, const SolidDrawInputs& inputs);

using NativeCorpusIdentitySource = std::function<bool(CorpusVertexIdentity&, std::string&)>;

bool ReadDrawCorpusIdentity(const ReadMemory& read, const SolidDrawInputs& inputs, CorpusVertexIdentity& identity, std::string& error);

// These families refuse a float literal record, as the catalog does, so the table parses with no register
// values; an int-only table passes.
bool CorpusIdentityMatchesInputs(const SolidDrawInputs& inputs, const CorpusVertexIdentity& identity);
bool CorpusIdentityMatchesInputs(const SolidDrawInputs& inputs, std::span<const std::pair<std::uint32_t, std::uint32_t>> literalRegisters, const CorpusVertexIdentity& identity);
bool CorpusMetadataMatches(std::span<const std::uint8_t> metadata, const CorpusVertexIdentity& identity);

bool NativeCorpusPairListed(const NativeCorpusFamily& family, const NativeCorpusStage& vertex, const NativeCorpusStage& pixel);

std::string_view NativeCorpusPairVariantGap(const NativeCorpusStage& vertex, const NativeCorpusStage& pixel, bool screenSpace);

bool NativeCorpusAttributesEqual(std::span<const NativeGameplayVertexAttribute> attributes, std::span<const NativeGameplayVertexAttribute> expected);

struct NativeCorpusForm
{
    std::string_view pixelDigest;
    std::uint32_t    textures = 0;
    std::uint32_t    fetches  = 0;
    std::uint32_t    targets  = 1;
};

bool CheckNativeCorpusFamily(const NativeCorpusPack& pack, std::string_view name, std::string_view contract, std::span<const NativeCorpusForm> forms, std::string& summary, std::string& error);

template <auto Load, auto Make>
bool AdmitShaderDrawFamily(const std::filesystem::path& source, ReadMemory read, NativeDrawFamily& family, std::string&, std::string& error)
{
    auto shader = std::make_shared<NativeGameplayShaderInterface>();
    if (!Load(source, *shader, error))
        return false;
    family = Make(std::move(read), std::move(shader));
    return true;
}

std::span<const NativeDrawFamilyRegistration> NativeDrawFamilyRegistry();

NativeFrameDrawBuilder ComposeNativeDrawFamilies(std::vector<NativeDrawFamily> families);

inline constexpr std::size_t kNoFamily = ~std::size_t(0);
std::size_t                  LastNativeDrawFamily() noexcept;

inline constexpr std::size_t kNativeDrawFamilyTallySlots = 17;
using NativeDrawFamilyTallies                            = std::array<std::array<std::uint64_t, 2>, kNativeDrawFamilyTallySlots>;
NativeDrawFamilyTallies NativeDrawFamilyTally() noexcept;
void                    NoteNativeDrawFamilyBuilt(std::size_t position) noexcept;

NativeDrawFamily             MakeSolidPanelDrawFamily(ReadMemory read, NativeDrawFamilyShader shader);
NativeDrawFamilyRegistration SolidPanelDrawFamily();

NativeDrawFamily MakeSolidPanelCorpusDrawFamily(ReadMemory read, std::shared_ptr<const NativeCorpusPack> pack, std::string_view pixelDigest = kSolidPanelPixelWordDigest);

bool BuildSolidPanelCorpusDraw(const SolidDrawInputs& inputs, const NativeCorpusIdentitySource& identitySource, const NativeCorpusPack& pack, const NativeCorpusFamily& family, NativeDrawReplayRecipe& draw, std::string& detail);

struct GfxDrawCatalog;

NativeFrameDrawBuilder MakeBootDrawBuilder(ReadMemory read, NativeDrawFamilyShader panel, NativeDrawFamilyShader label, std::shared_ptr<const GfxDrawCatalog> gfx = nullptr, NativeDrawFamilyShader sceneMesh = nullptr, NativeDrawFamilyShader movie = nullptr);

} // namespace rerevved::gpu::guest_d3d
