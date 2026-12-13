#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rerevved::naval_air_upgrade
{

constexpr size_t kClassCount = 2;
constexpr size_t kSlotCount  = 6;
constexpr size_t kIconCount  = 9;

constexpr int32_t kIconPackage      = static_cast<int32_t>(kIconCount);
constexpr size_t  kIconKeyCapacity  = 24;
constexpr size_t  kMaxIconKeyLength = 23;

// Ships (types 19 to 23) and the two aircraft types (25, 26) share unit word bits 9 to 14.
constexpr int32_t kClassShip  = 0;
constexpr int32_t kClassPlane = 1;

constexpr int32_t kEffectAttackPercent       = 1;
constexpr int32_t kEffectDefensePercent      = 2;
constexpr int32_t kEffectMovement            = 3;
constexpr int32_t kEffectNavalSupportPercent = 4;
constexpr int32_t kEffectCapturePercent      = 5;

constexpr int32_t kAgainstNone = 0;
constexpr int32_t kAgainstCity = 1;
constexpr int32_t kAgainstShip = 2;
constexpr int32_t kAgainstAir  = 3;
constexpr int32_t kAgainstLand = 4;
constexpr int32_t kAgainstAny  = 5;

constexpr size_t  kNameCapacity         = 32;
constexpr size_t  kMonikerCapacity      = 32;
constexpr size_t  kDescriptionCapacity  = 128;
constexpr size_t  kMaxNameLength        = 24;
constexpr size_t  kMaxMonikerLength     = 24;
constexpr size_t  kMaxDescriptionLength = 100;
constexpr int32_t kMaxAmount            = 1000;
constexpr int32_t kMaxCapturePercent    = 100;

// Upgrade bit 9 + slot of the unit word at +0x10. The native upgrades own bits 0 to 8.
constexpr int32_t kFirstIndex = 9;

struct Rule
{
    uint32_t structSize;
    char     providerId[64];
    char     ruleId[64];
    int32_t  unitClass;
    int32_t  slot;
    int32_t  icon;
    int32_t  effect;
    int32_t  amount;
    int32_t  against;
    char     name[kNameCapacity];
    char     moniker[kMonikerCapacity];
    char     description[kDescriptionCapacity];
    // ^[a-z0-9_]{1,23}$, archive entry upgrade_<key>.dds; empty for a native icon.
    char iconKey[kIconKeyCapacity];
};

constexpr int32_t kInvalidArgument = -10;
constexpr int32_t kConflict        = -12;
constexpr int32_t kInternalError   = -13;

bool                                IsEnabled() noexcept;
size_t                              RuleCount();
int32_t                             NormalizeRequest(const Rule* rule, Rule& normalized) noexcept;
std::unique_lock<std::shared_mutex> AcquirePublicationLock();
// The read snapshot is prepared here so CommitCandidate cannot fail.
int32_t BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)() = nullptr, std::span<const Rule> removed = {}, bool exclusive = false);
void    CommitCandidate(std::vector<Rule>& candidate) noexcept;
void    ResetForTests();

constexpr const char* kNameReason        = "name: expected 1..24 printable ASCII bytes";
constexpr const char* kMonikerReason     = "moniker: expected 1..24 printable ASCII bytes";
constexpr const char* kDescriptionReason = "description: expected 1..100 printable ASCII bytes";

bool IsValidIconKey(std::string_view key) noexcept;

const char* InvalidReason(const Rule& rule) noexcept;

// A snapshot never changes, so a hook can hold the pointer without a lock.
struct Snapshot
{
    Rule     rules[kClassCount][kSlotCount];
    uint32_t slotMask[kClassCount];

    const Rule* Find(int32_t unitClass, int32_t slot) const noexcept;
    uint32_t    SlotMask(int32_t unitClass) const noexcept;
};

const Snapshot* Current() noexcept;
// The rules of the classes a published naval_air_rank rule covers, or nullptr when there are none:
// the units never reach Elite without rank.
const Snapshot* Active() noexcept;

// -1 for every type that keeps native behavior (ICBM and the land units).
int32_t ClassOfType(int32_t type) noexcept;

uint32_t UpgradeGateFlags(const Snapshot* snapshot, int32_t type, uint32_t nativeFlags) noexcept;

class World
{
public:
    virtual ~World()                                                      = default;
    virtual bool Read(uint32_t address, void* out, uint32_t size)         = 0;
    virtual bool Write(uint32_t address, const void* data, uint32_t size) = 0;
};

// A live record owned by the player block that holds it.
struct UnitView
{
    int32_t  unitClass;
    int32_t  type;
    uint32_t word;
    int32_t  x;
    int32_t  y;
    // Bit 31 of record word +0x0C, set by the native unit kill.
    bool killed;
};

bool ReadUnit(World& world, uint32_t unitOffset, UnitView& unit);

bool UnitOffset(int32_t player, int32_t slot, uint32_t& offset) noexcept;

bool UnitIndex(uint32_t offset, int32_t& player, int32_t& slot) noexcept;

uint32_t UnitGateFlags(World& world, const Snapshot* snapshot, uint32_t unitOffset, uint32_t nativeFlags);

bool UpgradesExhausted(World& world, const Snapshot* snapshot, uint32_t unitOffset);

int32_t UnitClassOf(World& world, const Snapshot* snapshot, int32_t player, int32_t slot);

// Slots are visited from (player + slot) in rotation, so every slot comes up within
// kPromptTryLimit tries.
bool PickCandidate(World& world, const Snapshot* snapshot, int32_t player, int32_t slot, int32_t tries, int32_t& index);

constexpr int32_t kPromptTryLimit = 100;

// `heldMask` is the unit word plus the rows already offered this prompt.
bool NothingLeftToOffer(World& world, const Snapshot* snapshot, int32_t player, int32_t slot, uint32_t heldMask);

// Searches [from, 15).
int32_t NextHeldIndex(World& world, const Snapshot* snapshot, uint32_t unitOffset, int32_t from);

const Rule* HeldRule(World& world, const Snapshot* snapshot, uint32_t unitOffset, int32_t index);

// The resolver sets 0x8000 on both tiles while a battle runs, so the city test ignores it.
constexpr uint32_t kShipFlag = 0x2;
constexpr uint32_t kAirFlag  = 0x4;
constexpr uint16_t kTileCity = 0x1;

// Top-left corner and percent scale of a 128-pixel icon covering the cell a native icon
// fills; `position` is 0 to 8.
struct CardIconPlacement
{
    double x;
    double y;
    double scale;
};

bool PlaceCardIcon(uint32_t position, CardIconPlacement& placement) noexcept;

// `tileFlags` are the flags of the defender's tile; a city target is only tested against a defender.
bool AgainstMatches(int32_t against, uint32_t definitionFlags, uint16_t tileFlags) noexcept;

// `lines` receives one "<name> +<amount>%\n" combat text line per matching rule.
int32_t CombatPercent(World& world, const Snapshot* snapshot, int32_t effect, int32_t holderPlayer, int32_t holderSlot, int32_t opponentPlayer, int32_t opponentSlot, std::string* lines = nullptr);

// An unknown type (-1 or outside the definition table) counts the `any` rules only.
int32_t DefensePercentAgainstType(World& world, const Snapshot* snapshot, int32_t holderPlayer, int32_t holderSlot, int32_t attackerType);

// `nativeValue` is unchanged when the sum would leave the 32-bit range.
int32_t AddCombatPercent(int32_t nativeValue, int32_t percent) noexcept;

// AddCombatPercent for the defender choice score, which multiplies by the percent plus 100
// and treats a negative score as "no defender": a penalty never takes it below -99.
int32_t AddDefenderChoicePercent(int32_t nativeValue, int32_t percent) noexcept;

// Unit record +2, three to a tile. `index` -1 sums every held movement rule.
int32_t MovementBonus(World& world, const Snapshot* snapshot, uint32_t unitOffset, int32_t index);

// The byte after adding `bonus`: clamped to 0..127 so it stays valid as a signed byte, and
// left alone when it already lies above that.
uint8_t AddMovement(uint8_t current, int32_t bonus) noexcept;

bool ApplyMovementBonus(World& world, const Snapshot* snapshot, uint32_t unitOffset, int32_t index);

// Each naval_support_percent rule adds its amount to 100 percent.
int32_t SupportNumerator(World& world, const Snapshot* snapshot, int32_t player, int32_t slot, int32_t numerator);

// The capture rule's inputs, read before the native kill retires the defender.
struct CaptureClaim
{
    int32_t attackerPlayer;
    int32_t attackerSlot;
    int32_t attackerType;
    int32_t defenderPlayer;
    int32_t defenderSlot;
    int32_t defenderType;
};

constexpr uint32_t kTurnWord = 0x8312B8DC;

// FNV-1a over the turn, both players and slots and the defender's tile, each as four big-endian
// bytes, modulo 100.
uint32_t CaptureRoll(uint32_t turn, const CaptureClaim& claim, int32_t x, int32_t y) noexcept;

// Every input is shared state, so each multiplayer peer picks the same slot.
int32_t AutomaticUpgradeSlot(uint32_t publishedMask, uint32_t unitWord, uint32_t turn, int32_t player, int32_t slot) noexcept;

int32_t GrantAutomaticUpgrade(World& world, const Snapshot* snapshot, uint32_t unitOffset, uint32_t humanMask, uint32_t turn);

// Held capture_percent rules summed, capped at 100.
int32_t CapturePercent(World& world, const Snapshot* snapshot, int32_t player, int32_t slot);

// True when a surviving ship's capture roll against a defeated sea ship passes. Call before the kill.
bool DecideCapture(World& world, const Snapshot* snapshot, int32_t attackerPlayer, int32_t attackerSlot, int32_t defenderPlayer, int32_t defenderSlot, CaptureClaim& claim);

// After the battle: the attacker is the same live ship and the defender is retired. Returns the attacker's tile.
bool ClaimStands(World& world, const CaptureClaim& claim, int32_t& x, int32_t& y);

// The creator's result: owner, type, slot and tile as asked, and the object the record points at points back.
bool CreatedUnitMatches(World& world, int32_t owner, int32_t type, int32_t slot, int32_t x, int32_t y);

enum class TextToken
{
    kNone,
    kName,
    kMoniker,
    kEffect,
};

// POWERUP, POWERUPMONIKER and POWERUPEFFECT, with or without a leading '@'.
TextToken ParseTextToken(const char* text, size_t length) noexcept;

const char* UpgradeText(const Rule& rule, TextToken token) noexcept;

uint32_t IconKeyAddress(int32_t icon) noexcept;

// The text and icon hooks only answer while it is set.
void    NoteShownClass(int32_t unitClass) noexcept;
int32_t ShownClass() noexcept;
void    ClearShownClass() noexcept;

} // namespace rerevved::naval_air_upgrade
