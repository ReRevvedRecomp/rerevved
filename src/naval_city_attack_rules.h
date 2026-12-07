#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <vector>

namespace rerevved::naval_city_attack
{

struct Rule
{
    uint32_t structSize;
    char     providerId[64];
    char     ruleId[64];
    int32_t  reserved[6];
};

constexpr int32_t kInvalidArgument = -10;
constexpr int32_t kConflict        = -12;
constexpr int32_t kInternalError   = -13;

bool                                IsEnabled() noexcept;
size_t                              RuleCount();
int32_t                             NormalizeRequest(const Rule* rule, Rule& normalized) noexcept;
std::unique_lock<std::shared_mutex> AcquirePublicationLock();
int32_t                             BuildCandidate(std::span<const Rule> requests, std::vector<Rule>& candidate, size_t& failingOffset, void (*checkpoint)() = nullptr, std::span<const Rule> removed = {}, bool exclusive = false);
void                                CommitCandidate(std::vector<Rule>& candidate) noexcept;
void                                ResetForTests();

// Definition flag word bit 0x2 marks a ship.
constexpr uint32_t kShipFlag = 0x2;
// Tile flag halfword: bit 0x1 is a city, bit 0x8000 makes the helper refuse the tile.
constexpr uint16_t kTileCity    = 0x1;
constexpr uint16_t kTileBlocked = 0x8000;

enum class Occupancy
{
    None,
    TileOwner,
    // Includes an ambiguous record.
    Mixed,
};

struct GateInput
{
    bool     enabled;
    int32_t  nativeResult;
    uint32_t actorFlags;
    uint16_t tileFlags;
    int32_t  tileOwner;
    int32_t  actingPlayer;
    // The native active player count; both players must be below it.
    int32_t   playerCount;
    Occupancy occupancy;
};

// The caller runs the occupant scan only when this holds.
bool    GateCandidate(const GateInput& input) noexcept;
int32_t DecideGate(const GateInput& input) noexcept;

struct UnitRecord
{
    int32_t  owner;
    int32_t  type;
    uint32_t state;
    int32_t  x;
    int32_t  y;
};

bool IsLiveOccupant(const UnitRecord& unit, int32_t owner, int32_t x, int32_t y) noexcept;
// The native lookup counts a record that has an owner and type byte other than 0xFF,
// a clear dead bit and the target coordinates, whichever player block holds it.
bool IsLookupMatch(const UnitRecord& unit, int32_t x, int32_t y) noexcept;

struct OccupancyScan
{
    bool tileOwner = false;
    bool foreign   = false;
};

void      Observe(OccupancyScan& scan, int32_t block, const UnitRecord& unit, int32_t tileOwner, int32_t x, int32_t y) noexcept;
Occupancy Classify(const OccupancyScan& scan) noexcept;

bool    StrengthApplies(bool enabled, uint32_t attackerFlags, uint16_t defenderTileFlags) noexcept;
int32_t AttackerSupport(bool applies, int32_t nativeSupport) noexcept;

class World
{
public:
    virtual ~World()                                              = default;
    virtual bool Read(uint32_t address, void* out, uint32_t size) = 0;
    // Both checks cover the whole range.
    virtual bool Writable(uint32_t address, uint32_t size)                = 0;
    virtual bool Write(uint32_t address, const void* data, uint32_t size) = 0;
};

// An out-of-range player or slot gives an offset GateResult refuses.
uint32_t UnitOffset(int32_t player, int32_t slot) noexcept;
int32_t  GateResult(World& world, uint32_t unitOffset, int32_t x, int32_t y, int32_t nativeResult);
// The Move submit that follows on the same pass refuses the unit a forced gate admitted.
void NoteGateForced(uint32_t unitOffset) noexcept;
void ClearGateForced() noexcept;

bool CanRefuseMove(World& world, uint32_t unitOffset);

// Only the marker decides, even after the rule is unpublished. A failed write is skipped,
// never turned into a move.
bool RefuseForcedMove(World& world, uint32_t command, int32_t player, int32_t slot);

// Reads the combat resolver frame: attacker player and slot at +1572 and +1580,
// defender player and slot at +1596 and +1604.
bool FrameStrengthApplies(World& world, uint32_t frame);

} // namespace rerevved::naval_city_attack
