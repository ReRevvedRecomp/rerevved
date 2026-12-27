#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <game_ids.h>

namespace rerevved::crossbow_archer_unit
{

constexpr int32_t kMaximumStrength   = 127;
constexpr int32_t kProductionStep    = 5;
constexpr int32_t kMinimumProduction = 5;
constexpr int32_t kMaximumProduction = 635;

// Publishing one rule makes the added Crossbow Archer buildable.
struct Rule
{
    uint32_t structSize;
    char     providerId[64];
    char     ruleId[64];
    int32_t  attack;
    int32_t  defense;
    int32_t  production;
    // Body manifest every civilization's Crossbow Archer loads; empty keeps the Archer's body.
    char    body[64];
    int32_t reserved[6];
};

struct Stats
{
    int32_t attack;
    int32_t defense;
    int32_t production;
};

constexpr int32_t kInvalidArgument = -10;
constexpr int32_t kConflict        = -12;
constexpr int32_t kInternalError   = -13;

std::optional<Stats> PublishedStats();
std::string          PublishedBody();
size_t               RuleCount();
int32_t              NormalizeRequest(const Rule* rule, Rule& normalized) noexcept;

std::unique_lock<std::shared_mutex> AcquirePublicationLock();
// One rule identity owns the unit; an identical replay is idempotent and any other rule conflicts.
int32_t BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)() = nullptr, std::span<const Rule> removed = {}, bool exclusive = false);
void    CommitCandidate(std::vector<Rule>& candidate) noexcept;
void    ResetForTests();

// Runs after each commit with the published stats, so the installed record follows a live loadout change.
using PublicationListener = void (*)(const std::optional<Stats>&);
void SetPublicationListener(PublicationListener listener) noexcept;

// Guest thread, once per frame: writes stats a rule change left pending into the installed record.
void ApplyPendingRecord() noexcept;

// Definition table: 38 retail records of 0x94 bytes. Record 38 overwrites unused
// special-upgrade text that no code reads, and the count word becomes 39.
constexpr uint32_t kDefinitionTable  = 0x82F700D8;
constexpr uint32_t kDefinitionStride = 0x94;
constexpr int32_t  kTypeCount        = 39;
constexpr int32_t  kArcherType       = 9;
constexpr int32_t  kRecordType       = 38;
constexpr uint32_t kRecordAddress    = kDefinitionTable + kDefinitionStride * kRecordType;
constexpr uint32_t kArcherAddress    = kDefinitionTable + kDefinitionStride * kArcherType;

constexpr uint32_t kAttackOffset     = 0x40;
constexpr uint32_t kDefenseOffset    = 0x41;
constexpr uint32_t kCostOffset       = 0x44;
constexpr uint32_t kTechnologyOffset = 0x4A;
constexpr uint32_t kHiddenByOffset   = 0x4C;
constexpr uint32_t kHiddenBy2Offset  = 0x4E;

constexpr uint16_t kNever                = 0;
constexpr uint16_t kEngineering          = 16;
constexpr uint16_t kMassProduction       = 34;
constexpr uint16_t kArcherRetailHiddenBy = 15;

using Record = std::array<uint8_t, kDefinitionStride>;

// Starts as a copy of the Archer record; its art token and name keep the Archer model, clips, sounds and icon.
// The cost factor is production / 5.
Record BuildRecord(const Record& archer, const std::optional<Stats>& stats);

class Memory
{
public:
    virtual ~Memory()                                                     = default;
    virtual bool Read(uint32_t address, void* out, uint32_t size)         = 0;
    virtual bool Write(uint32_t address, const void* data, uint32_t size) = 0;
};

// Writes record 38 and the Archer's hidden-by technology. False leaves the count at 38.
bool InstallRecord(Memory& memory, const std::optional<Stats>& stats);

// Per-player counts of the added type. The native table has 38 words a row, so type 38 would read the next row.
constexpr size_t kCountRows      = 9;
constexpr size_t kNativeRowWords = 38;
constexpr size_t kNativeRowBytes = 4 * kNativeRowWords;
constexpr size_t kPlayerRows     = 8;
constexpr size_t kTotalsRow      = 8;
void             ClearCounts() noexcept;
void             CountUnit(int32_t player) noexcept;
int32_t          RowCount(int32_t row) noexcept;
// For type 38: recovers the row from the byte offset a native read of (row, 38) lands on.
int32_t ServeCount(int32_t nativeCount, uint32_t byteOffset) noexcept;

// The name identity the selector returns. Identity 43 is retail's unused "Crossbow Archer"; for
// China the identity is 24, an entry retail marks "not used", and the loader overwrites it.
constexpr int32_t          kCrossbowArcherNameIdentity = 43;
constexpr int32_t          kChuKoNuNameIdentity        = 24;
constexpr int32_t          kArmyNameOffset             = 64;
constexpr int32_t          kNameCount                  = 128;
constexpr uint32_t         kNameArrayPointer           = 0x8314F188;
constexpr uint32_t         kNameEntryStride            = 12;
constexpr uint32_t         kNameStringOffset           = 8;
constexpr std::string_view kChuKoNuName                = "Chu Ko Nu";

// The icon builder prefixes "UNIT_", so this key shows the mod archive entry kIconEntry.
constexpr std::string_view kIconKey   = "crossbow_archer";
constexpr std::string_view kIconEntry = "unit_crossbow_archer.dds";

int32_t NameIdentity(int32_t civilization) noexcept;
// The army entry keeps the localized suffix of the Crossbow Archer army entry.
std::string ArmyName(std::string_view unitName, std::string_view crossbowArmyName);

} // namespace rerevved::crossbow_archer_unit
