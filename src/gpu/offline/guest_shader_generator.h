// The guest half drives the title's material code through the SDK function dispatcher,
// so it links without generated code; the compiler hook lives in the harness, which
// owns the generated symbols.

#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <rex/ppc.h>

namespace rerevved::offline
{

constexpr uint32_t kContainerHeaderWords = 9;
// 64 MiB is a sanity bound far below the guest heap; a longer source is recorded as
// incomplete and fails the run, never truncated.
constexpr size_t kMaxHlslBytes      = 1u << 26;
constexpr size_t kMaxContainerBytes = 1u << 22;

std::string Hex32(uint32_t value);
std::string Hex64(uint64_t value);
// Escapes per code point; a byte that is not well-formed UTF-8 becomes U+FFFD.
std::string JsonEscape(std::string_view text);
std::string JsonQuote(std::string_view text);
bool        IsWellFormedUtf8(std::string_view text);
std::string Sha256Hex(const void* data, size_t size);
uint64_t    MillisecondsSinceProcessStart();

// The layout checks follow scripts/extract-native-shaders.py parse_container, parse_stage
// and the first check of decode_instructions. Constant-table, definition, control-flow
// and linkage validation is not repeated, so layoutOk is not a verdict.
struct ContainerDigests
{
    bool                                        layoutOk = false;
    std::string                                 reason;
    std::string                                 stage;
    std::array<uint32_t, kContainerHeaderWords> header{};
    uint32_t                                    microcodeOffset = 0;
    uint32_t                                    microcodeSize   = 0;
    uint64_t                                    extent          = 0;
    std::string                                 containerSha256;
    std::string                                 microcodeSha256;
    std::string                                 microcodeWordSha256;
};

ContainerDigests SummarizeContainer(const std::vector<uint8_t>& data);

// basis is "container_sha256" on an exact container match (capture is the lowest index;
// all matches are listed, sourceAmbiguous when their sources differ), else
// "no_earlier_capture", "microcode_words_only" or "ambiguous_microcode_words", all with capture -1.
struct ReuseMatch
{
    int32_t               capture = -1;
    std::string           basis;
    std::vector<uint32_t> captures;
    bool                  sourceAmbiguous = false;
};

struct CompileCapture;
ReuseMatch FindReuse(const std::vector<CompileCapture>& captures, const ContainerDigests& object);

// Empty when one of the stage's own compiles holds the object's whole container; a compile
// with the same words but another container is refused.
std::string MatchOwnCompiles(const std::vector<CompileCapture>& captures, const std::vector<uint32_t>& own, const ContainerDigests& object, const char* stageName);

enum class CopyStatus
{
    kOk,
    kEmpty,
    kOverLimit,
    kUnreadable,
};

const char* CopyStatusName(CopyStatus status);

using ReadFn = std::function<bool(uint32_t address, uint32_t size, std::vector<uint8_t>& out)>;

CopyStatus CopyBuffer(uint32_t length, uint32_t pointer, size_t limit, const ReadFn& read, std::vector<uint8_t>& out);

// 8257EE38 compiles a source buffer, 8257EDC8 (reached through 8257EEA0) a source file.
enum class CompileEntry
{
    kBuffer,
    kFile,
};

const char* CompileEntryName(CompileEntry entry);

struct CompileCapture
{
    uint32_t             index = 0;
    std::string          phase;
    std::string          family;
    std::string          entryFunction;
    uint32_t             caller = 0;
    std::string          entry;
    std::string          profile;
    uint32_t             flags      = 0;
    int32_t              descriptor = -1;
    int32_t              pass       = -1;
    std::string          stage;
    uint32_t             hlslLength = 0;
    CopyStatus           hlslStatus = CopyStatus::kUnreadable;
    std::string          hlsl;
    std::string          sourcePath;
    uint32_t             hresult         = 0;
    CopyStatus           containerStatus = CopyStatus::kEmpty;
    std::vector<uint8_t> container;
    std::string          errors;
    // The compile has returned and its captured data and files were written and closed.
    // A failed compile can be complete; check hresult separately.
    bool        complete = false;
    std::string incompleteReason;
    // A compile on another thread that was running when a generation window
    // opened or started inside it; the value is that window's descriptor index.
    int32_t overlapDescriptor = -1;
    // Concurrent non-generation compiles can receive different indices across runs.
    bool concurrentBoot = false;
};

// The create calls (826945E8 vertex, 826944D8 pixel) pass a container pointer and no
// length; the extent is the sum of header words 1 and 2.
enum class CreateStage
{
    kVertex,
    kPixel,
};

const char* CreateStageName(CreateStage stage);
const char* CreateFunctionName(CreateStage stage);

CopyStatus CopyContainerAtPointer(uint32_t pointer, size_t limit, const ReadFn& read, std::vector<uint8_t>& out, uint64_t& length);

struct CreateCapture
{
    uint32_t             index = 0;
    std::string          phase;
    std::string          stage;
    std::string          entryFunction;
    uint32_t             caller         = 0;
    uint32_t             thread         = 0;
    uint32_t             pointer        = 0;
    bool                 pointerInImage = false;
    uint32_t             imageOffset    = 0;
    CopyStatus           status         = CopyStatus::kEmpty;
    uint64_t             length         = 0;
    std::vector<uint8_t> container;
    ReuseMatch           compileMatch;
    bool                 complete = false;
};

void                  MatchCreateToCompiles(const std::vector<CompileCapture>& captures, const std::vector<uint32_t>& visible, CreateCapture& create);
std::vector<uint32_t> CopiedCompiles(const std::vector<CompileCapture>& captures);

const char* EntryPhase(bool run, bool takeover);

// Index and phase are reserved on entry, before any guest byte is read.
struct CreateLedger
{
    std::vector<CreateCapture> creates;
    uint32_t                   late = 0;
};

// The reserved index, or empty when sealed (counted as late). The caller holds the capture lock.
std::optional<uint32_t> AdmitCreate(CreateLedger& ledger, bool sealed, const char* phase);

// Exit codes of a run mode run. A crash ends the process with kRunCrashed, possibly after
// output was written; a limit expiring before the guest was resumed is the watchdog (kRunTimeout).
inline constexpr int kRunCompleted = 0;
inline constexpr int kRunFailed    = 2;
inline constexpr int kRunEarlyExit = 3;
inline constexpr int kRunCrashed   = 4;
inline constexpr int kRunTimeout   = 124;

struct RunVerdict
{
    int         code = kRunFailed;
    std::string message;
};

// Milliseconds on one monotonic clock, negative when not recorded.
struct RunTimes
{
    int64_t resume   = -1;
    int64_t deadline = -1;
    int64_t exit     = -1;
    bool    exitSeen = false;
};

// Decided from the recorded times, not from which waiter ran first: completed only if the
// guest was resumed before the deadline and no earlier guest exit was recorded.
RunVerdict DecideRun(const RunTimes& times);

// A manifest or summary this run did not write fails it, whatever the verdict. A crash and
// the watchdog end the process elsewhere.
int RunExitCode(int verdict, bool manifestWritten, bool summaryWritten);

bool CreateIsComplete(CopyStatus status, bool fileWritten);

// Relative file name, forward slashes only. A copied create is written only when no exact
// compile match was visible on entry.
std::string CreateFileStem(const CreateCapture& create);
bool        CreateNeedsFile(const CreateCapture& create);

struct SplitDescriptor
{
    std::string             name;
    std::array<uint32_t, 4> words{};
};

// Captures are listed by index: compiles of other threads can fall between a
// stage's own, so a range would misassign them.
struct StageRow
{
    bool                  returned  = false;
    uint32_t              emitCalls = 0;
    std::vector<uint32_t> captures;
    std::string           objectWordSha256;
    int32_t               reusedCapture = -1;
    std::string           reuseBasis;
    std::vector<uint32_t> reusedCaptures;
    bool                  reuseSourceAmbiguous = false;
    bool                  uncaptured           = false;
};

struct PassRow
{
    uint32_t                index = 0;
    std::array<uint32_t, 4> recordFlags{};
    SplitDescriptor         vs;
    SplitDescriptor         gs;
    SplitDescriptor         ps;
    StageRow                vsStage;
    StageRow                gsStage;
    StageRow                psStage;
    uint32_t                compose = 0;
    bool                    skipped = false;
    std::string             failure;
};

struct DescriptorRow
{
    uint32_t                 index = 0;
    std::string              name;
    std::array<uint32_t, 4>  words{};
    std::vector<std::string> sources;
    std::string              status = "pending";
    std::string              failure;
    uint32_t                 splitReturn = 0;
    bool                     generated   = false;
    std::vector<uint32_t>    captures;
    std::vector<PassRow>     passes;
};

struct ManifestInput
{
    std::string                 mode;
    uint32_t                    lateEntries = 0;
    std::vector<CompileCapture> captures;
    std::vector<DescriptorRow>  descriptors;
    // Listed, even when empty, only in run mode.
    std::vector<CreateCapture> creates;
};

// Deterministic: captures and descriptors are ordered by index and keys are in a fixed
// order, with no timestamp or host path. Run manifests include the raw guest create pointer;
// a file compile's guest path is recorded up to 260 readable bytes.
std::string SerializeManifest(const ManifestInput& input);

std::string CaptureFileStem(const CompileCapture& capture);

std::string ClassifyBootCapture(uint32_t caller, std::string_view entry);

bool        Accessible(uint32_t address, uint32_t size, bool write = false);
uint32_t    Load32(const uint8_t* base, uint32_t address);
uint16_t    Load16(const uint8_t* base, uint32_t address);
uint8_t     Load8(const uint8_t* base, uint32_t address);
void        Store32(uint8_t* base, uint32_t address, uint32_t value);
std::string ReadCString(const uint8_t* base, uint32_t address, size_t limit = 256);
bool        ReadBytes(const uint8_t* base, uint32_t address, uint32_t size, std::vector<uint8_t>& out);
// The word's previous value; empty for an unwritable or misaligned address.
std::optional<uint32_t> AtomicAdd32(uint8_t* base, uint32_t address, int32_t delta);

PPCFunc* ResolveFunction(uint32_t address);

void                     RecordFailure(std::string text);
std::vector<std::string> Failures();

// Runs guest code on the takeover thread from a private ABI frame below the supplied stack
// pointer, with the caller's PCR and a copy of its floating-point state; the host control word
// is restored after every call, as src/city_founding_unit_hooks.cpp does.
class GuestCaller
{
public:
    GuestCaller(PPCContext& threadContext, uint8_t* base, uint32_t stackPointer, uint32_t returnAddress);

    uint8_t* base() const;

    struct Args
    {
        uint32_t r[8]    = {};
        uint32_t stack54 = 0;
        uint32_t stack5c = 0;
    };

    uint32_t                Call(PPCFunc* function, uint32_t r3 = 0, uint32_t r4 = 0, uint32_t r5 = 0, uint32_t r6 = 0, uint32_t r7 = 0, uint32_t r8 = 0);
    uint32_t                CallWide(PPCFunc* function, const Args& args);
    std::optional<uint32_t> CallAddress(uint32_t address, uint32_t r3 = 0, uint32_t r4 = 0, uint32_t r5 = 0, uint32_t r6 = 0, uint32_t r7 = 0, uint32_t r8 = 0);
    std::optional<uint32_t> CallVirtual(uint32_t object, uint32_t slot, uint32_t r4 = 0, uint32_t r5 = 0, uint32_t r6 = 0, uint32_t r7 = 0, uint32_t r8 = 0);
    // args.r[0] is overwritten with the object.
    std::optional<uint32_t> CallVirtualWide(uint32_t object, uint32_t slot, Args args);

private:
    PPCContext& thread_;
    uint8_t*    base_;
    uint32_t    sp_;
    uint32_t    callerSp_;
    uint32_t    return_;
};

// Reference counting as the guest's smart pointers do it (821B29B0).
void                    AddRef(uint8_t* base, uint32_t object);
std::optional<uint32_t> ReleaseRef(GuestCaller& caller, uint32_t object);

// The compiler boundary, one call per compile; the harness hooks of the two compile entries
// forward here. Indices follow reservation order under the capture lock.
void ObserveCompile(PPCContext& ctx, uint8_t* base, PPCFunc* original, CompileEntry entry);
void ObserveCompileCore(PPCContext& ctx, uint8_t* base, PPCFunc* original);
void ObserveEmit(PPCContext& ctx, uint8_t* base, PPCFunc* original);
// A shader create call (see CreateStage), forwarded from the register-save helper the
// create's prologue calls first: r12 holds the create's return address, r3 its container
// pointer. Recorded only in run mode; index, phase and finished compiles are fixed on entry.
void ObserveCreate(PPCContext& ctx, uint8_t* base, PPCFunc* original, CreateStage stage);

void ConfigureCapture(const std::filesystem::path& outputRoot);
void BeginTakeover(std::thread::id owner);
// Run mode never takes the guest over; creates are recorded from the start. The image
// bounds classify create pointers.
void     ConfigureRun(uint32_t imageBase, uint32_t imageSize);
uint32_t BeginRun();
// Seals first, then waits for in-flight compiles and creates. A drain timeout records a
// failure and returns false.
bool SealCaptures(std::chrono::milliseconds timeout);

uint32_t LateEntries();

std::vector<CompileCapture> Captures();
std::vector<DescriptorRow>  Descriptors();

enum class GenerationMode
{
    kDirect,
    kStock,
    kRun,
};

const char* GenerationModeName(GenerationMode mode);

class GuestDescriptor
{
public:
    GuestDescriptor(GuestCaller& caller);
    ~GuestDescriptor();
    GuestDescriptor(const GuestDescriptor&)            = delete;
    GuestDescriptor& operator=(const GuestDescriptor&) = delete;

    uint32_t                address() const;
    bool                    valid() const;
    void                    AssignMaterialName(uint32_t material);
    void                    SetWords(const std::array<uint32_t, 4>& words);
    std::array<uint32_t, 4> Words() const;
    std::string             Name() const;

private:
    GuestCaller& caller_;
    uint32_t     address_ = 0;
};

struct GenerationOutcome
{
    uint32_t index     = 0;
    bool     duplicate = false;
    bool     ok        = false;
};

// Registers the descriptor (a repeat adds its source label to the first row) and, for a new
// one, runs generation. Direct follows 82383460 and 82383C90 (emitter 8238CB60 compiles through
// 8257EE38) without the material library; stock calls slot 19 (82383460), pass -1: no per-pass boundary.
GenerationOutcome GenerateFromDescriptor(GuestCaller& caller, uint32_t material, GuestDescriptor& descriptor, std::string source, GenerationMode mode);

struct RunSnapshot
{
    std::vector<CompileCapture> captures;
    std::vector<DescriptorRow>  descriptors;
    std::vector<CreateCapture>  creates;
    uint32_t                    lateEntries   = 0;
    uint32_t                    lateCreates   = 0;
    bool                        pointReached  = false;
    uint32_t                    pointCompiles = 0;
};

RunSnapshot SnapshotRun();

std::string ManifestText(GenerationMode mode);
std::string ManifestText(GenerationMode mode, const RunSnapshot& snapshot);
bool        WriteManifest(const std::filesystem::path& path, GenerationMode mode);
bool        WriteManifest(const std::filesystem::path& path, GenerationMode mode, const RunSnapshot& snapshot);
std::string LifetimeJson();

} // namespace rerevved::offline
