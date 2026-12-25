#pragma once

// Custom civilizations, IDs 17 to 19, without out-of-range reads of the
// 16-civilization guest tables. Every hook but the name table counts is inert
// unless a definition is loaded or a custom ID was already assigned this run.

#include "custom_civilization_definition.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/ppc.h>
#include <rex/system/mod_catalog.h>

namespace rerevved::custom_civilization_probe
{

void ApplyCivilizationNames(PPCContext& ctx, uint8_t* base);

constexpr int32_t kFirstCustomCivilization = custom_civilization::kFirstCustomCivilization;
constexpr int32_t kCustomCivilizationCount = static_cast<int32_t>(custom_civilization::kMaxCustomCivilizations);
constexpr int32_t kAliasCivilization       = 15; // English, read by custom IDs in static tables
constexpr int32_t kStandInCivilization     = 7;  // American, whose art stands in
// Barbarian and above have no per-civilization profile history slot.
constexpr int32_t kFirstUnrecordedCivilization = 16;

constexpr bool IsCustomCivilization(int32_t civilization) noexcept
{
    return civilization >= kFirstCustomCivilization && civilization < kFirstCustomCivilization + kCustomCivilizationCount;
}

constexpr int32_t SlotCivilization(size_t slot) noexcept
{
    return kFirstCustomCivilization + static_cast<int32_t>(slot);
}

constexpr uint32_t kLocalCivilizationWord = 0x830ECD28;
constexpr uint32_t kLocalHumanMask        = 1;
// A scenario game has either halfword nonzero.
constexpr uint32_t kScenarioHalfwordA = 0x8314F1CC;
constexpr uint32_t kScenarioHalfwordB = 0x8314F1D0;

// 20 AARRGGBB words.
constexpr uint32_t kTeamColourTable = 0x82F7A068;

// Words pointing at record 0 of each name table; the count is the word before
// it. Records are 12 bytes: gender, plurality, string.
constexpr uint32_t kCityNamesPointer  = 0x8314F194;
constexpr uint32_t kUnitNamesPointer  = 0x8314F19C;
constexpr uint32_t kUnitNamesPerCiv   = 8;
constexpr uint32_t kRulerNamesPointer = 0x8314F1A0;
constexpr uint32_t kCivNamesPointer   = 0x8314F1A4;
constexpr uint32_t kNameRecordSize    = 12;
constexpr uint32_t kCitiesPerCiv      = 16;
constexpr uint32_t kNameBufferSize    = 64;
// Unit names by base UnitType; the army name of record n is record n + 64.
// Record 24 is unused, so one civilization's unique unit takes it and 88.
constexpr uint32_t kUnitTypeNamesPointer = 0x8314F188;
constexpr uint32_t kArmyNameOffset       = 64;
constexpr uint32_t kUniqueUnitNameRecord = 24;
static_assert(kCitiesPerCiv == custom_civilization::kCityCount);
static_assert(custom_civilization::kNameLimit < kNameBufferSize);

// Keep the slot number stable while changing the texture lookup key on a
// reused selection movie. Both sets of keys fit the same guest row block.
enum class SelectionArt
{
    Primary,
    Alternate,
};

std::string ArtText(size_t slot, SelectionArt art = SelectionArt::Primary);

std::string        IconExportName(size_t slot, SelectionArt art = SelectionArt::Primary);
std::string        IconFileName(size_t slot, SelectionArt art = SelectionArt::Primary);
constexpr uint32_t kProbeIconSide = custom_civilization::kSmallImageSide;

std::optional<size_t> IconFileSlot(std::string_view requestedName);

std::string LeaderPortraitName(size_t slot, bool large, SelectionArt art = SelectionArt::Primary);

std::string NumberedLeaderPortraitName(size_t slot, bool large = false);

struct PortraitFile
{
    size_t slot;
    bool   large;
};

std::optional<PortraitFile> LeaderPortraitFile(std::string_view requestedName);

// Only an unresolved diplomacy thumbnail may use the next default portrait.
void                       NoteSmallPortraitServed(size_t slot) noexcept;
constexpr std::string_view kProbePortraitFileName  = "LDR_default.dds";
constexpr uint32_t         kPortraitNameBufferSize = 32;

bool IsProbePortraitFile(std::string_view requestedName) noexcept;

bool Enabled() noexcept;

// Run before guest code: the name tables are sized at startup.
void LoadFromPackages(const rex::system::ModCatalog& catalog);

std::vector<std::string> LoadedPackageIds();

int32_t RaisedNameTableCount(int32_t nativeCount) noexcept;
// Record 8 * civilization + n names a veteran unit.
int32_t RaisedUnitNameCount(int32_t nativeCount) noexcept;

// The first loaded civilization with a unique unit, or -1.
int32_t UniqueUnitOwner() noexcept;
// The name record for this civilization's base unit when it is the unique
// unit; the selector 0x82CEF160 otherwise keeps the base type.
std::optional<uint32_t> UniqueUnitNameRecord(int32_t civilization, int32_t unitType) noexcept;

uint32_t AliasRowIndex(uint32_t index, uint32_t stride) noexcept;

int32_t StandInCivilization(int32_t civilization) noexcept;

bool ShouldAssignLocalHuman(uint32_t humanMask, bool networkGame) noexcept;

// Setting custom_civilization_ai.
constexpr int32_t kAiNever = 0;
constexpr int32_t kAiDraw  = 1;
constexpr int32_t kAiEvery = 2;

struct AiDraw
{
    int32_t                  player;
    int32_t                  barbarianPlayer;
    uint32_t                 humanMask;
    bool                     networkGame;
    bool                     scenario;
    int32_t                  chosenHuman;
    size_t                   loadedCount;
    std::span<const int32_t> slots;
};

// An ID held by a human slot, chosen by the human or held by a lower slot is
// left out: the native repair pass moves duplicates of the human's ID.
size_t EligibleAiCivilizations(const AiDraw& draw, std::array<int32_t, kCustomCivilizationCount>& eligible) noexcept;

std::optional<int32_t> ChooseAiCivilization(int32_t mode, uint32_t lcgState, std::span<const int32_t> eligible) noexcept;

std::optional<int32_t> AiCivilizationFor(int32_t mode, const AiDraw& draw, uint32_t lcgState) noexcept;

// sub_82D76658 keeps the Random pool as words between [screen + 276] and
// [screen + 280], and taken entries as 8 bytes between [screen + 304] and
// [screen + 308] with the civilization at +4. The draw redraws a taken
// candidate, and one of 16 or more at 0x82D767D8, where the hook sees it.
constexpr uint32_t kRandomPoolBegin           = 276;
constexpr uint32_t kRandomPoolEnd             = 280;
constexpr uint32_t kRandomTakenBegin          = 304;
constexpr uint32_t kRandomTakenEnd            = 308;
constexpr uint32_t kRandomTakenStride         = 8;
constexpr uint32_t kRandomTakenCivilizationAt = 4;
constexpr uint32_t kRandomVectorLimit         = 64;

struct HumanRandomDraw
{
    bool                     networkGame;
    bool                     scenario;
    size_t                   loadedCount;
    std::span<const int32_t> pool;
    std::span<const int32_t> taken;
};

std::optional<int32_t> HumanRandomCivilization(const HumanRandomDraw& draw, uint32_t lcgState, uint32_t drawCount) noexcept;

// Guest numbers the package bonus rules name (civilization_bonus_rules.h).
constexpr uint32_t kPlayerCivilizationArray = kLocalCivilizationWord;
constexpr uint32_t kPlayerEraArray          = 0x830ECD08;
constexpr uint32_t kPlayerSlots             = 8;
constexpr int32_t  kEraAncient              = 0;
constexpr int32_t  kEraMedieval             = 1;
constexpr int32_t  kEraIndustrial           = 2;
constexpr int32_t  kEraModern               = 3;
constexpr int32_t  kTerrainPlains           = 2;
constexpr int32_t  kTerrainForest           = 3;
constexpr int32_t  kUnitRiflemen            = 10;
// A building index is its record number less kBuildingRecordBase; the city bit
// is 1 << index.
constexpr int32_t kBuildingTemple     = 3;
constexpr int32_t kBuildingMarket     = 4;
constexpr int32_t kBuildingRecordBase = 100;
constexpr int32_t kTechnologyRailroad = 31;

// 16 rows of four ability words. Custom IDs read rows of their own in guest
// memory, reached by offset from the table base.
constexpr uint32_t kEraAbilityTable   = 0x82F6F950;
constexpr uint32_t kEraAbilityRowSize = 16;
uint32_t           EraRowIndex(uint32_t index, uint32_t rowsAddress) noexcept;

// Abilities no retail code asks for, so no retail effect is active; they carry
// text. Slot k holds kProbeAbilityBase + 4 * k + era. Retail uses 1 to 61.
constexpr int32_t          kProbeAbilityBase = 200;
constexpr int32_t          kProbeAbilityEnd  = kProbeAbilityBase + kCustomCivilizationCount * static_cast<int32_t>(custom_civilization::kEraCount);
constexpr std::string_view kAbilityTextToken = "@LBTEXT";

int32_t ProbeAbilitySlot(int32_t ability) noexcept;

std::string ProbeAbilityTemplate(std::string_view textTemplate, int32_t ability);

// Selection screen: the movie builds numOptions rows from slotData<N> string
// vectors. Custom rows take Random's slot, the last native row, and the next
// slots; Random moves after them.
constexpr uint32_t         kSelectionRowStrings     = 17;
constexpr std::string_view kSelectionSlotName       = "slotData";
constexpr std::string_view kSelectionRandomPortrait = "17";
constexpr uint32_t         kSelectionColourPath     = 0x821261C4;
// The movie takes one text for both images of a row. Its portrait lookup has an
// unused barbarian entry, renamed to sort below every ArtText.
constexpr std::string_view kSelectionUnusedEntry      = "barbarian";
constexpr std::string_view kSelectionReplacementEntry = "aaaaaaaaa";
static_assert(kSelectionReplacementEntry.size() == kSelectionUnusedEntry.size());
constexpr std::string_view kSelectionRandomMoved = "99";
constexpr uint32_t         kMovieNameBufferSize  = 48;

constexpr std::array<std::string_view, 6> kLeaderThumbnailMovies = { "gfx_statscreen", "gfx_saveload_book", "gfx_whoswinning", "gfx_winlosescreen", "gfx_diplopanel", "gfx_saveloadscreen" };

enum class ProbeMovie
{
    None,
    Icon,
    IconCopy,
    Selection,
    SelectionCopy,
    LeaderThumbnail,
    Staging, // one lookup with positions, no thumbnail copy
};

std::string SelectionMovieCopyName(std::string_view requestedName, uint32_t screen);
ProbeMovie  ProbeMovieFromName(std::string_view requestedName) noexcept;

// Refresh the embedded flag clip in the private selection copy. Preserve
// the ActionScript string length and leave unrecognized movies untouched.
constexpr size_t kFlagCopyCount = 10; // One immutable copy per final decimal digit of the screen number.
bool             RefreshSelectionIcon(std::span<uint8_t> movie, size_t index);

std::vector<uint8_t> PatchIconMovie(std::span<const uint8_t> movie, size_t slots);

// Gives the fallback portrait to kSelectionRandomMoved instead of 17 and makes
// any text above kSelectionReplacementEntry its own portrait name, in both
// lookup copies. All or nothing: unless every place is found, no byte changes
// and the result is 0.
uint32_t PatchSelectionMovie(std::span<uint8_t> movie) noexcept;

// The thumbnail lookup returns the lower-cased input for any text above "16",
// so the guest asks for LDR_<text>.dds. Replaces the last two compares and the
// jump in place. All or nothing, as above.
uint32_t PatchLeaderThumbnailMovie(std::span<uint8_t> movie) noexcept;

// The large portrait lookup of `gfx_winlosescreen` and `gfx_saveloadscreen` has
// positions: the barbarian store jumps 32 over the fallback and position stores,
// so a custom portrait sits where the fallback one does. The guest asks for
// LDR_Lrg_<text>.dds.
uint32_t PatchLeaderPortraitMovie(std::span<uint8_t> movie) noexcept;
uint32_t PatchLobbyPortraitMovie(std::span<uint8_t> movie) noexcept;

// Random keeps 17 until the selection movie is patched.
void UseSelectionMovieCopy(PPCRegister& movieName);
void SetSelectionMoviePatched() noexcept;
bool SelectionMoviePatched() noexcept;

// ArtText, leader, civilization, era bonuses, starting bonus, unit heading,
// unit list, two unused lines, then four icon and state pairs.
std::array<std::string, kSelectionRowStrings> BuildSelectionRow(const custom_civilization::Definition& definition, size_t slot, uint32_t screen = 1);

int32_t SelectionSlotIndex(std::string_view path) noexcept;

bool SelectionRowAllowed();

// One block per custom row and one for Random's row, then the colour vector's.
constexpr uint32_t kSelectionPathSize      = 64;
constexpr uint32_t kSelectionVectorSize    = 16;
constexpr uint32_t kSelectionRowBlockSize  = 1024;
constexpr uint32_t kSelectionMaxColourRows = 64;
constexpr size_t   kSelectionBlockCount    = custom_civilization::kMaxCustomCivilizations + 1;
uint32_t           SelectionRowBlock(size_t index) noexcept;
uint32_t           SelectionColourBlock() noexcept;

// The count, row and colour hooks add nothing unless it is true.
bool SelectionRowsReady();

// Custom rows and Random take Random's native row number, `first`.
struct SelectionRowChoice
{
    int32_t row;
    int32_t slot;
};

SelectionRowChoice MapSelectionRow(int32_t row, int32_t first, size_t count) noexcept;

void     SetSelectionRow(int32_t row) noexcept;
int32_t  SelectionRow() noexcept;
uint32_t NextSelectionScreen() noexcept;
bool     ShouldSkipWinHistory(int32_t civilization) noexcept;

// The selector builds AS2D_MUSIC_LEADER_GREET_<code>, plus _SHORT after a first
// contact, from the American stand-in. IDs 17 to 19 use "C17" to "C19" for
// code, the length of the retail three-letter codes.
constexpr std::string_view kStandInGreetingEvent = "AS2D_MUSIC_LEADER_GREET_AME";
constexpr std::string_view kShortGreetingSuffix  = "_SHORT";
constexpr std::string_view kStandInGreetingCode  = "AME";
static_assert(kStandInGreetingEvent.ends_with(kStandInGreetingCode));
// The largest retail greeting file in Common0.FPK; it sets kMusicSizeLimit.
constexpr std::string_view kStandInMusicFile    = "FranceMusic.mp3";
constexpr std::string_view kStandInSoundId      = "SND_AME_LINCOLN_MUSIC";
constexpr std::string_view kStandInFilenameStem = "AmericaMusic";

std::string GreetingEventName(int32_t civilization, bool shortForm);
std::string GreetingSoundId(int32_t civilization, bool shortForm);
std::string GreetingFileStem(int32_t civilization, bool shortForm);
std::string GreetingFileName(int32_t civilization, bool shortForm);

std::optional<std::string> RewriteGreetingEvent(std::string_view eventName, int32_t civilization);

// The event is only renamed once both files hold the ID's records: a name with
// no script record plays nothing.
bool GreetingMusicInstalled(std::span<const int32_t> scriptsExtended, std::span<const int32_t> definesExtended, int32_t civilization) noexcept;

struct GreetingFile
{
    int32_t civilization;
    bool    shortForm;
};

// Exactly Civ<ID>Music.mp3 or Civ<ID>MusicShort.mp3.
std::optional<GreetingFile> GreetingFileRequest(std::string_view requestedName);

std::optional<std::string> RedirectGreetingFile(std::string_view requestedName);

struct VoiceFile
{
    int32_t  civilization;
    uint32_t code;
};

std::optional<VoiceFile>   VoiceFileRequest(std::string_view requestedName);
std::optional<std::string> RedirectVoiceFile(std::string_view requestedName);

std::string VoiceScriptId(std::string_view code, uint32_t entry);
std::string VoiceSoundId(std::string_view code, uint32_t entry);
std::string VoiceFileStem(std::string_view stem, uint32_t entry);

enum class AudioXml
{
    None,
    Scripts,
    Defines,
    VoiceScripts,
    VoiceSounds,
};

AudioXml AudioXmlFromName(std::string_view requestedName) noexcept;

// Records copy the retail American record with the IDs and file stem substituted.
struct AudioXmlExtension
{
    std::string text;
    uint32_t    records = 0;
};

std::optional<AudioXmlExtension> ExtendAudioXml(AudioXml kind, std::string_view text, std::span<const int32_t> civilizations, std::string& reason);
std::optional<AudioXmlExtension> ExtendVoiceAudioXml(AudioXml kind, std::string_view text, std::span<const int32_t> civilizations, std::string& reason);
std::optional<AudioXmlExtension> ExtendAudioDefinesXml(std::string_view text, std::span<const int32_t> musicCivilizations, std::span<const int32_t> voiceCivilizations, std::string& reason);

// Carries the ID to the rewrite later in the same selector call.
void    NoteGreetingCivilization(int32_t civilization) noexcept;
int32_t TakeGreetingCivilization() noexcept;

} // namespace rerevved::custom_civilization_probe

// Address, row stride in bytes.
#define CUSTOM_CIVILIZATION_PROBE_ALIAS_SITES(X) \
    X(82DBAD60, 2)                               \
    X(82DBB144, 2)                               \
    X(82E1BC20, 2)                               \
    X(82E1C694, 2)                               \
    X(82E225C4, 2)                               \
    X(82E22798, 2)                               \
    X(82E2284C, 2)                               \
    X(82E24BAC, 2)                               \
    X(82D5A1F0, 4)                               \
    X(82D5A2D4, 4)                               \
    X(82D5A3E0, 4)                               \
    X(82D95BAC, 4)                               \
    X(82DBAFD4, 4)                               \
    X(82DBB098, 4)                               \
    X(82DBB1C0, 4)                               \
    X(82DA1BC4, 4)                               \
    X(82CC824C, 16)                              \
    X(82CC8320, 16)                              \
    X(82CC8398, 16)                              \
    X(82CC8428, 16)                              \
    X(82CC8480, 16)                              \
    X(82CF0CF8, 16)                              \
    X(82CF0D68, 16)                              \
    X(82D21448, 16)                              \
    X(82D73110, 16)                              \
    X(82DAB6D4, 16)                              \
    X(82DE1CD8, 16)                              \
    X(82DE227C, 16)                              \
    X(82DE93B8, 16)                              \
    X(82DE93FC, 16)                              \
    X(82DE9440, 16)                              \
    X(82DE9470, 16)                              \
    X(82DE9540, 16)                              \
    X(82DE9584, 16)                              \
    X(82DE95B4, 16)                              \
    X(82DE9684, 16)                              \
    X(82DE96B4, 16)                              \
    X(82E14AA4, 16)                              \
    X(82D7FF00, 1)

#define CUSTOM_CIVILIZATION_PROBE_NAME_COUNT_SITES(X) \
    X(82CFD2B8)                                       \
    X(82CFD33C)                                       \
    X(82CFD368)

#define CUSTOM_CIVILIZATION_PROBE_STANDIN_SITES(X) \
    X(82CF887C)                                    \
    X(82E5B744)                                    \
    X(82D81F08)                                    \
    X(82D9A34C)

#define CUSTOM_CIVILIZATION_PROBE_SKIP_SITES(X) \
    X(82D05340)                                 \
    X(82D0536C)                                 \
    X(82D05440)                                 \
    X(82D05770)

#define CUSTOM_CIVILIZATION_PROBE_DECLARE_ALIAS(address, stride) void CivProbeAlias##address(PPCRegister& index);
#define CUSTOM_CIVILIZATION_PROBE_DECLARE_NAME_COUNT(address)    void CivProbeNameCount##address(PPCRegister& count);
#define CUSTOM_CIVILIZATION_PROBE_DECLARE_STANDIN(address)       void CivProbeStandIn##address(PPCRegister& civilization);
#define CUSTOM_CIVILIZATION_PROBE_DECLARE_SKIP(address)          bool CivProbeSkipWinHistory##address(PPCRegister& civilization);

CUSTOM_CIVILIZATION_PROBE_ALIAS_SITES(CUSTOM_CIVILIZATION_PROBE_DECLARE_ALIAS)
CUSTOM_CIVILIZATION_PROBE_NAME_COUNT_SITES(CUSTOM_CIVILIZATION_PROBE_DECLARE_NAME_COUNT)
CUSTOM_CIVILIZATION_PROBE_STANDIN_SITES(CUSTOM_CIVILIZATION_PROBE_DECLARE_STANDIN)
CUSTOM_CIVILIZATION_PROBE_SKIP_SITES(CUSTOM_CIVILIZATION_PROBE_DECLARE_SKIP)

void CivProbeUnitNameCount(PPCRegister& count);
void CivProbeAssignHuman();
void CivProbeAssignAi(PPCRegister& player, PPCRegister& civilization, PPCRegister& lcgState);
void CivProbeSelectCount(PPCRegister& count);
bool CivProbeSelectAccept(PPCRegister& row, PPCRegister& civilization);
bool CivProbeSelectRandom(PPCRegister& candidate, PPCRegister& screen, PPCRegister& lcgState, PPCRegister& drawCount);
void CivProbeSelectCursor(PPCRegister& row);
void CivProbeSelectRows(PPCRegister& rows);
bool CivProbeFigureRow(PPCRegister& row);
void CivProbeFigureCivilization(PPCRegister& civilization, PPCRegister& row);
void CivProbeDiplomacyPanel(PPCRegister& civilization);
void CivProbeRedirectPortrait(PPCRegister& requestedName);
void CivProbeGreetingEvent(PPCRegister& stackPointer);
void CivProbeAudioXml(PPCRegister& requestedName, PPCRegister& text);
void CivProbeGreetingFileExists(PPCRegister& requestedName);
void CivProbeGreetingFileOpen(PPCRegister& requestedName);
void CivProbeGreetingBytes(PPCRegister& job);
