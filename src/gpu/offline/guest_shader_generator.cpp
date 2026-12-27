#include "gpu/offline/guest_shader_generator.h"

#include "gpu/guest_d3d/guest_memory.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <utility>

#include <fmt/format.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <intrin.h>
#include <windows.h>

#include <rex/crypto/sha256.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/system/xthread.h>

namespace rerevved::offline
{

namespace
{

constexpr uint32_t kAllocNew           = 0x82465C58;
constexpr uint32_t kAllocNewArray      = 0x82465D00;
constexpr uint32_t kAllocDelete        = 0x82465DE0; // ignores r4
constexpr uint32_t kDescriptorInit     = 0x823EE230;
constexpr uint32_t kPassStringInit     = 0x823EC678;
constexpr uint32_t kPassRecordDestroy  = 0x823842C8;
constexpr uint32_t kFixedStringAssign  = 0x821D08F0;
constexpr uint32_t kCellClear          = 0x82384570;
constexpr uint32_t kCellFree           = 0x824E8478;
constexpr uint32_t kStockGenerate      = 0x82383460;
constexpr uint32_t kSmartPointerAssign = 0x82347100;

constexpr uint32_t kEmptyStringCell = 0x8200A6D4;

// Material vtable slots (vtable 0x82131788; the same entries as base 0x8200D978).
constexpr uint32_t kSlotSplit    = 24; // 8237B7F8
constexpr uint32_t kSlotVertex   = 21; // 8237C0C8
constexpr uint32_t kSlotGeometry = 22; // 8236E9B0
constexpr uint32_t kSlotPixel    = 23; // 82372498
constexpr uint32_t kSlotCompose  = 25; // 8236E9B8
constexpr uint32_t kSlotBind     = 26; // 8237B630, 82383C90 reads vtable +104
constexpr uint32_t kSlotProgram  = 27; // 8236EE78, 82383460 reads vtable +108
constexpr uint32_t kSlotDescribe = 28; // 82370708, 82383460 reads vtable +112
constexpr uint32_t kDeleteSlot   = 1;

constexpr uint32_t kProgramReady      = 17;
constexpr uint32_t kProgramPassState  = 19;
constexpr uint32_t kProgramPassSetup  = 20;
constexpr uint32_t kProgramPassFlag   = 21;
constexpr uint32_t kProgramStageCheck = 22;
constexpr uint32_t kProgramStageBind  = 23;
constexpr uint32_t kProgramDelete     = 0;
constexpr uint32_t kBufferData        = 3;
constexpr uint32_t kBufferSize        = 4;

constexpr uint32_t kMaterialPassCapacity = 940;
constexpr uint32_t kMaterialNameOffset   = 952;
constexpr uint32_t kMaxPassCapacity      = 64;
constexpr uint32_t kRefCountOffset       = 4;

constexpr uint32_t kPassRecordBytes = 88;
constexpr uint32_t kPassVsOffset    = 0;
constexpr uint32_t kPassGsOffset    = 20;
constexpr uint32_t kPassPsOffset    = 40;
constexpr uint32_t kPassFlagsOffset = 60;
constexpr uint32_t kPassWord64      = 64;
constexpr uint32_t kPassWord68      = 68;
constexpr uint32_t kPassWord72      = 72;
constexpr uint32_t kPassByte76      = 76;
constexpr uint32_t kPassByte77      = 77;
constexpr uint32_t kPassWord80      = 80;
constexpr uint32_t kPassWord84      = 84;

constexpr uint32_t kWorkBytes       = 0x70;
constexpr uint32_t kWorkCount       = 0x00;
constexpr uint32_t kWorkCells       = 0x10;
constexpr uint32_t kCellBytes       = 12;
constexpr uint32_t kCellCount       = 8;
constexpr uint32_t kWorkStages      = 0x40;
constexpr uint32_t kWorkState       = 0x60;
constexpr uint32_t kWorkKey         = 0x64;
constexpr uint32_t kStageKey        = 8;
constexpr uint32_t kMaxCellElements = 4096;

constexpr uint32_t kCallerCapacity = 0x400;

constexpr uint32_t kPixelShaderVtable  = 0x8204B268;
constexpr uint32_t kVertexShaderVtable = 0x8204B2D0;
constexpr uint32_t kShaderContainerLen = 20;
constexpr uint32_t kShaderContainerPtr = 24;

uint32_t be32(const std::vector<uint8_t>& data, size_t offset)
{
    return uint32_t{ data[offset] } << 24 | uint32_t{ data[offset + 1] } << 16 | uint32_t{ data[offset + 2] } << 8 | data[offset + 3];
}

size_t decodeUtf8(std::string_view text, uint32_t& codePoint)
{
    const auto byte = [&](size_t index)
    {
        return static_cast<uint32_t>(static_cast<unsigned char>(text[index]));
    };
    const uint32_t lead   = byte(0);
    const size_t   length = lead < 0x80 ? 1 : (lead >= 0xC2 && lead <= 0xDF) ? 2
                                          : (lead >= 0xE0 && lead <= 0xEF)   ? 3
                                          : (lead >= 0xF0 && lead <= 0xF4)   ? 4
                                                                             : 0;
    if (!length || text.size() < length)
    {
        return 0;
    }
    uint32_t value = length == 1 ? lead : lead & (0xFF >> (length + 1));
    for (size_t index = 1; index < length; ++index)
    {
        if ((byte(index) & 0xC0) != 0x80)
        {
            return 0;
        }
        value = value << 6 | (byte(index) & 0x3F);
    }
    constexpr uint32_t kMinimum[5] = { 0, 0, 0x80, 0x800, 0x10000 };
    if (value < kMinimum[length] || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF))
    {
        return 0;
    }
    codePoint = value;
    return length;
}

struct LedgerCounters
{
    uint32_t allocated = 0;
    uint32_t released  = 0;
};

struct StageRefCounters
{
    uint32_t taken       = 0;
    uint32_t destroyed   = 0;
    uint32_t retained    = 0;
    uint32_t maxRetained = 0;
};

struct RunState
{
    std::mutex                            mutex;
    std::condition_variable               idle;
    std::vector<CompileCapture>           captures;
    uint32_t                              inFlight = 0;
    bool                                  sealed   = false;
    std::filesystem::path                 root;
    bool                                  takeover = false;
    std::atomic<bool>                     runMode{ false };
    bool                                  run           = false;
    uint32_t                              pointCompiles = 0;
    std::thread::id                       owner;
    bool                                  windowOpen       = false;
    int32_t                               windowDescriptor = -1;
    int32_t                               windowPass       = -1;
    std::string                           windowStage;
    std::vector<uint32_t>                 windowCaptures;
    uint32_t                              lateEntries = 0;
    uint32_t                              emitCalls   = 0;
    CreateLedger                          createLedger;
    uint32_t                              imageBase = 0;
    uint32_t                              imageSize = 0;
    std::vector<DescriptorRow>            rows;
    std::map<std::string, uint32_t>       rowKeys;
    std::map<std::string, LedgerCounters> ledger;
    std::map<uint32_t, std::string>       live;
    StageRefCounters                      stageRefs;
    std::mutex                            failureMutex;
    std::vector<std::string>              failures;
};

RunState& state()
{
    static RunState instance;
    return instance;
}

void ledgerAllocated(const std::string& kind, uint32_t address)
{
    RunState&       s = state();
    std::lock_guard lock(s.mutex);
    ++s.ledger[kind].allocated;
    s.live[address] = kind;
}

void ledgerReleased(const std::string& kind, uint32_t address)
{
    RunState&       s = state();
    std::lock_guard lock(s.mutex);
    ++s.ledger[kind].released;
    s.live.erase(address);
}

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

std::string json32(uint32_t value)
{
    return JsonQuote(Hex32(value));
}

std::string wordsJson(const std::array<uint32_t, 4>& words)
{
    return fmt::format("[{},{},{},{}]", json32(words[0]), json32(words[1]), json32(words[2]), json32(words[3]));
}

std::string splitJson(const SplitDescriptor& split)
{
    return fmt::format("{{\"name\":{},\"words\":{}}}", JsonQuote(split.name), wordsJson(split.words));
}

std::string indexListJson(const std::vector<uint32_t>& indices)
{
    std::string json = "[";
    for (size_t index = 0; index < indices.size(); ++index)
    {
        json += (index ? "," : "") + std::to_string(indices[index]);
    }
    return json + "]";
}

std::string stageRowJson(const StageRow& row)
{
    return fmt::format("{{\"returned\":{},\"emit_calls\":{},\"captures\":{},\"capture_count\":{},\"object_word_sha256\":{},\"reused_capture\":{},\"reused_captures\":{},\"reuse_source_ambiguous\":{},\"reuse_basis\":{},\"uncaptured\":{}}}", row.returned ? "true" : "false", row.emitCalls, indexListJson(row.captures), row.captures.size(), JsonQuote(row.objectWordSha256), row.reusedCapture, indexListJson(row.reusedCaptures), row.reuseSourceAmbiguous ? "true" : "false", JsonQuote(row.reuseBasis), row.uncaptured ? "true" : "false");
}

std::string digestFieldsJson(const ContainerDigests& digests)
{
    std::string json = fmt::format(",\"layout_ok\":{},\"layout_reason\":{},\"stage\":{},\"header\":[", digests.layoutOk ? "true" : "false", JsonQuote(digests.reason), JsonQuote(digests.stage));
    for (size_t index = 0; index < digests.header.size(); ++index)
    {
        json += (index ? "," : "") + json32(digests.header[index]);
    }
    json += fmt::format("],\"extent\":{},\"microcode_offset\":{},\"microcode_size\":{},\"container_sha256\":{},\"microcode_sha256\":{},\"microcode_word_sha256\":{}", digests.extent, digests.microcodeOffset, digests.microcodeSize, JsonQuote(digests.containerSha256), JsonQuote(digests.microcodeSha256), JsonQuote(digests.microcodeWordSha256));
    return json;
}

std::string captureJson(const CompileCapture& capture)
{
    const std::string stem        = CaptureFileStem(capture);
    const bool        hlslOk      = capture.hlslStatus == CopyStatus::kOk;
    const bool        containerOk = capture.containerStatus == CopyStatus::kOk;
    std::string       json        = fmt::format("{{\"index\":{},\"phase\":{},\"family\":{},\"entry_function\":{},\"caller\":{},\"entry\":{},\"profile\":{},\"flags\":{},\"stage\":{},\"descriptor\":{},\"pass\":{},\"complete\":{},\"incomplete_reason\":{},\"overlap_descriptor\":{},\"concurrent_boot\":{},\"source_path\":{},",
                                                capture.index,
                                                JsonQuote(capture.phase),
                                                JsonQuote(capture.family),
                                                JsonQuote(capture.entryFunction),
                                                json32(capture.caller),
                                                JsonQuote(capture.entry),
                                                JsonQuote(capture.profile),
                                                capture.flags,
                                                JsonQuote(capture.stage),
                                                capture.descriptor,
                                                capture.pass,
                                                capture.complete ? "true" : "false",
                                                JsonQuote(capture.incompleteReason),
                                                capture.overlapDescriptor,
                                                capture.concurrentBoot ? "true" : "false",
                                                JsonQuote(capture.sourcePath));
    json += fmt::format("\"hlsl\":{{\"length\":{},\"status\":{},\"sha256\":{},\"file\":{}}},", capture.hlslLength, JsonQuote(CopyStatusName(capture.hlslStatus)), JsonQuote(hlslOk ? Sha256Hex(capture.hlsl.data(), capture.hlsl.size()) : std::string()), JsonQuote(hlslOk ? stem + ".hlsl" : std::string()));
    json += fmt::format("\"hresult\":{},", json32(capture.hresult));
    json += fmt::format("\"container\":{{\"status\":{},\"length\":{},\"file\":{}", JsonQuote(CopyStatusName(capture.containerStatus)), capture.container.size(), JsonQuote(containerOk ? stem + ".container.bin" : std::string()));
    if (containerOk)
    {
        json += digestFieldsJson(SummarizeContainer(capture.container));
    }
    json += fmt::format("}},\"errors\":{}}}", JsonQuote(capture.errors));
    return json;
}

std::string createJson(const CreateCapture& create)
{
    const ReuseMatch& match = create.compileMatch;
    std::string       json  = fmt::format("{{\"index\":{},\"phase\":{},\"entry_function\":{},\"stage\":{},\"caller\":{},\"thread\":{},\"pointer\":{},\"pointer_in_image\":{},\"image_offset\":{},", create.index, JsonQuote(create.phase), JsonQuote(create.entryFunction), JsonQuote(create.stage), json32(create.caller), create.thread, json32(create.pointer), create.pointerInImage ? "true" : "false", create.imageOffset);
    json += fmt::format("\"container\":{{\"status\":{},\"length\":{},\"file\":{}", JsonQuote(CopyStatusName(create.status)), create.length, JsonQuote(CreateNeedsFile(create) ? CreateFileStem(create) + ".container.bin" : std::string()));
    if (create.status == CopyStatus::kOk)
    {
        json += digestFieldsJson(SummarizeContainer(create.container));
    }
    json += fmt::format("}},\"compile_match\":{{\"basis\":{},\"capture\":{},\"captures\":{},\"source_ambiguous\":{}}},\"complete\":{}}}", JsonQuote(match.basis), match.capture, indexListJson(match.captures), match.sourceAmbiguous ? "true" : "false", create.complete ? "true" : "false");
    return json;
}

std::string descriptorJson(const DescriptorRow& row, const std::string& mode)
{
    std::string json = fmt::format("{{\"index\":{},\"mode\":{},\"name\":{},\"words\":{},\"sources\":[", row.index, JsonQuote(mode), JsonQuote(row.name), wordsJson(row.words));
    for (size_t index = 0; index < row.sources.size(); ++index)
    {
        json += (index ? "," : "") + JsonQuote(row.sources[index]);
    }
    json += fmt::format("],\"status\":{},\"failure\":{},\"split_return\":{},\"generated\":{},\"captures\":{},\"capture_count\":{},\"passes\":[", JsonQuote(row.status), JsonQuote(row.failure), row.splitReturn, row.generated ? "true" : "false", indexListJson(row.captures), row.captures.size());
    for (size_t index = 0; index < row.passes.size(); ++index)
    {
        const PassRow& pass = row.passes[index];
        json += fmt::format("{}{{\"index\":{},\"record_flags\":{},\"vs\":{},\"gs\":{},\"ps\":{},\"skipped\":{},\"failure\":{},\"stages\":{{\"vs\":{},\"gs\":{},\"ps\":{}}},\"compose\":{}}}", index ? "," : "", pass.index, wordsJson(pass.recordFlags), splitJson(pass.vs), splitJson(pass.gs), splitJson(pass.ps), pass.skipped ? "true" : "false", JsonQuote(pass.failure), stageRowJson(pass.vsStage), stageRowJson(pass.gsStage), stageRowJson(pass.psStage), pass.compose);
    }
    return json + "]}";
}

} // namespace

std::string Hex32(uint32_t value)
{
    return fmt::format("0x{:08X}", value);
}

std::string Hex64(uint64_t value)
{
    return fmt::format("0x{:016X}", value);
}

bool IsWellFormedUtf8(std::string_view text)
{
    for (size_t index = 0; index < text.size();)
    {
        uint32_t     codePoint = 0;
        const size_t length    = decodeUtf8(text.substr(index), codePoint);
        if (!length)
        {
            return false;
        }
        index += length;
    }
    return true;
}

std::string JsonEscape(std::string_view text)
{
    std::string out;
    for (size_t index = 0; index < text.size();)
    {
        uint32_t     codePoint = 0;
        const size_t length    = decodeUtf8(text.substr(index), codePoint);
        if (!length)
        {
            out += "\\ufffd";
            ++index;
            continue;
        }
        index += length;
        if (codePoint >= 0x80)
        {
            if (codePoint >= 0x10000)
            {
                const uint32_t offset = codePoint - 0x10000;
                out += fmt::format("\\u{:04x}\\u{:04x}", 0xD800 + (offset >> 10), 0xDC00 + (offset & 0x3FF));
            }
            else
            {
                out += fmt::format("\\u{:04x}", codePoint);
            }
            continue;
        }
        const char character = static_cast<char>(codePoint);
        switch (character)
        {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(character) < 0x20 || static_cast<unsigned char>(character) == 0x7F)
                {
                    out += fmt::format("\\u{:04x}", static_cast<unsigned char>(character));
                }
                else
                {
                    out.push_back(character);
                }
        }
    }
    return out;
}

std::string JsonQuote(std::string_view text)
{
    return "\"" + JsonEscape(text) + "\"";
}

uint64_t MillisecondsSinceProcessStart()
{
    FILETIME created{};
    FILETIME unused{};
    FILETIME now{};
    GetProcessTimes(GetCurrentProcess(), &created, &unused, &unused, &unused);
    GetSystemTimeAsFileTime(&now);
    const auto ticks = [](const FILETIME& time)
    {
        return uint64_t{ time.dwHighDateTime } << 32 | time.dwLowDateTime;
    };
    return (ticks(now) - ticks(created)) / 10000;
}

std::string Sha256Hex(const void* data, size_t size)
{
    return rex::crypto::sha256(std::string_view(static_cast<const char*>(data), size));
}

ContainerDigests SummarizeContainer(const std::vector<uint8_t>& data)
{
    ContainerDigests digests;
    digests.containerSha256 = Sha256Hex(data.data(), data.size());
    if (data.size() < kContainerHeaderWords * 4)
    {
        digests.reason = "header_truncated";
        return digests;
    }
    for (size_t index = 0; index < kContainerHeaderWords; ++index)
    {
        digests.header[index] = be32(data, index * 4);
    }
    if (digests.header[0] == 0x102A1101)
    {
        digests.stage = "vs";
    }
    else if (digests.header[0] == 0x102A1100)
    {
        digests.stage = "ps";
    }
    else
    {
        digests.reason = "bad_flags";
        return digests;
    }
    const uint64_t virtualSize  = digests.header[1];
    const uint64_t physicalSize = digests.header[2];
    if (virtualSize < kContainerHeaderWords * 4)
    {
        digests.reason = "virtual_size_below_header";
        return digests;
    }
    digests.extent = virtualSize + physicalSize;
    if (digests.extent > data.size())
    {
        digests.reason = "extent_exceeds_source";
        return digests;
    }
    const uint64_t metadata = digests.header[6];
    const uint64_t minimum  = digests.stage == "vs" ? 9 : 8;
    if (metadata < kContainerHeaderWords * 4 || metadata + minimum * 4 > virtualSize)
    {
        digests.reason = "stage_metadata_extent";
        return digests;
    }
    const uint32_t physicalOffset = be32(data, metadata);
    const uint32_t size           = be32(data, metadata + 4);
    if (physicalOffset % 4 || size % 4 || size == 0)
    {
        digests.reason = "microcode_alignment";
        return digests;
    }
    if (uint64_t{ physicalOffset } + size > physicalSize)
    {
        digests.reason = "microcode_extent";
        return digests;
    }
    if (size % 12)
    {
        digests.reason = "microcode_extent";
        return digests;
    }
    digests.microcodeOffset = static_cast<uint32_t>(virtualSize) + physicalOffset;
    digests.microcodeSize   = size;
    digests.microcodeSha256 = Sha256Hex(data.data() + digests.microcodeOffset, size);
    std::vector<uint8_t> words(size);
    for (size_t offset = 0; offset < size; offset += 4)
    {
        const uint32_t word = be32(data, digests.microcodeOffset + offset);
        words[offset]       = static_cast<uint8_t>(word);
        words[offset + 1]   = static_cast<uint8_t>(word >> 8);
        words[offset + 2]   = static_cast<uint8_t>(word >> 16);
        words[offset + 3]   = static_cast<uint8_t>(word >> 24);
    }
    digests.microcodeWordSha256 = Sha256Hex(words.data(), words.size());
    digests.layoutOk            = true;
    return digests;
}

const char* CopyStatusName(CopyStatus status)
{
    switch (status)
    {
        case CopyStatus::kOk:
            return "ok";
        case CopyStatus::kEmpty:
            return "empty";
        case CopyStatus::kOverLimit:
            return "over_limit";
        case CopyStatus::kUnreadable:
            return "unreadable";
    }
    return "unknown";
}

CopyStatus CopyBuffer(uint32_t length, uint32_t pointer, size_t limit, const ReadFn& read, std::vector<uint8_t>& out)
{
    out.clear();
    if (length == 0)
    {
        return CopyStatus::kEmpty;
    }
    if (length > limit)
    {
        return CopyStatus::kOverLimit;
    }
    if (!read(pointer, length, out) || out.size() != length)
    {
        out.clear();
        return CopyStatus::kUnreadable;
    }
    return CopyStatus::kOk;
}

std::string CaptureFileStem(const CompileCapture& capture)
{
    return fmt::format("capture/{:04}-{}-{}", capture.index, capture.phase, capture.stage);
}

const char* CreateStageName(CreateStage stage)
{
    return stage == CreateStage::kVertex ? "vs" : "ps";
}

const char* CreateFunctionName(CreateStage stage)
{
    return stage == CreateStage::kVertex ? "826945E8" : "826944D8";
}

CopyStatus CopyContainerAtPointer(uint32_t pointer, size_t limit, const ReadFn& read, std::vector<uint8_t>& out, uint64_t& length)
{
    out.clear();
    length = 0;
    std::vector<uint8_t> header;
    if (!read(pointer, 12, header) || header.size() != 12)
    {
        return CopyStatus::kUnreadable;
    }
    length = uint64_t{ be32(header, 4) } + be32(header, 8);
    if (length > limit || length > UINT32_MAX)
    {
        return CopyStatus::kOverLimit;
    }
    return CopyBuffer(static_cast<uint32_t>(length), pointer, limit, read, out);
}

std::vector<uint32_t> CopiedCompiles(const std::vector<CompileCapture>& captures)
{
    std::vector<uint32_t> visible;
    for (size_t position = 0; position < captures.size(); ++position)
    {
        // The container is set when the compile returns, so a compile still
        // running is not listed; a file compile is, without its source.
        if (captures[position].containerStatus == CopyStatus::kOk)
        {
            visible.push_back(static_cast<uint32_t>(position));
        }
    }
    return visible;
}

const char* EntryPhase(bool run, bool takeover)
{
    return run ? "run" : takeover ? "background"
                                  : "boot";
}

std::optional<uint32_t> AdmitCreate(CreateLedger& ledger, bool sealed, const char* phase)
{
    if (sealed)
    {
        ++ledger.late;
        return std::nullopt;
    }
    CreateCapture reserved;
    reserved.index = static_cast<uint32_t>(ledger.creates.size());
    reserved.phase = phase;
    ledger.creates.push_back(std::move(reserved));
    return ledger.creates.back().index;
}

void MatchCreateToCompiles(const std::vector<CompileCapture>& captures, const std::vector<uint32_t>& visible, CreateCapture& create)
{
    ReuseMatch& match = create.compileMatch;
    match             = {};
    if (create.status != CopyStatus::kOk)
    {
        match.basis = "not_copied";
        return;
    }
    const ContainerDigests digests = SummarizeContainer(create.container);
    std::set<std::string>  sources;
    std::set<std::string>  wordContainers;
    for (const uint32_t position : visible)
    {
        const CompileCapture&  capture = captures[position];
        const ContainerDigests earlier = SummarizeContainer(capture.container);
        if (earlier.containerSha256 == digests.containerSha256)
        {
            match.captures.push_back(capture.index);
            sources.insert(capture.hlsl);
        }
        else if (digests.layoutOk && earlier.layoutOk && earlier.stage == digests.stage && earlier.microcodeWordSha256 == digests.microcodeWordSha256)
        {
            wordContainers.insert(earlier.containerSha256);
        }
    }
    if (!match.captures.empty())
    {
        std::sort(match.captures.begin(), match.captures.end());
        match.capture         = static_cast<int32_t>(match.captures.front());
        match.basis           = "container_sha256";
        match.sourceAmbiguous = sources.size() > 1;
    }
    else
    {
        match.basis = wordContainers.empty() ? "no_earlier_capture" : wordContainers.size() == 1 ? "microcode_words_only"
                                                                                                 : "ambiguous_microcode_words";
    }
}

std::string CreateFileStem(const CreateCapture& create)
{
    return fmt::format("create/{:04}-{}", create.index, create.stage);
}

bool CreateIsComplete(CopyStatus status, bool fileWritten)
{
    return status == CopyStatus::kOk && fileWritten;
}

bool CreateNeedsFile(const CreateCapture& create)
{
    return create.status == CopyStatus::kOk && create.compileMatch.basis != "container_sha256";
}

const char* CompileEntryName(CompileEntry entry)
{
    return entry == CompileEntry::kBuffer ? "8257EE38" : "8257EDC8";
}

ReuseMatch FindReuse(const std::vector<CompileCapture>& captures, const ContainerDigests& object)
{
    ReuseMatch            result;
    std::set<std::string> wordContainers;
    std::set<std::string> sources;
    for (const CompileCapture& capture : captures)
    {
        if (!capture.complete || capture.containerStatus != CopyStatus::kOk)
        {
            continue;
        }
        const ContainerDigests digests = SummarizeContainer(capture.container);
        if (!digests.layoutOk || digests.stage != object.stage)
        {
            continue;
        }
        if (digests.containerSha256 == object.containerSha256)
        {
            result.captures.push_back(capture.index);
            sources.insert(capture.hlsl);
        }
        else if (digests.microcodeWordSha256 == object.microcodeWordSha256)
        {
            wordContainers.insert(digests.containerSha256);
        }
    }
    if (!result.captures.empty())
    {
        std::sort(result.captures.begin(), result.captures.end());
        result.capture         = static_cast<int32_t>(result.captures.front());
        result.basis           = "container_sha256";
        result.sourceAmbiguous = sources.size() > 1;
    }
    else
    {
        result.basis = wordContainers.empty() ? "no_earlier_capture" : wordContainers.size() == 1 ? "microcode_words_only"
                                                                                                  : "ambiguous_microcode_words";
    }
    return result;
}

std::string MatchOwnCompiles(const std::vector<CompileCapture>& captures, const std::vector<uint32_t>& own, const ContainerDigests& object, const char* stageName)
{
    bool wordsOnly = false;
    for (const uint32_t index : own)
    {
        if (captures[index].containerStatus != CopyStatus::kOk)
        {
            continue;
        }
        const ContainerDigests compiled = SummarizeContainer(captures[index].container);
        if (compiled.microcodeWordSha256 != object.microcodeWordSha256)
        {
            continue;
        }
        if (compiled.containerSha256 == object.containerSha256)
        {
            return {};
        }
        wordsOnly = true;
    }
    if (wordsOnly)
    {
        return fmt::format("the {} stage object's microcode matches one of its own compiles but its container differs", stageName);
    }
    return fmt::format("the {} stage object's microcode matches none of its own compiles", stageName);
}

std::string ClassifyBootCapture(uint32_t caller, std::string_view entry)
{
    // 8254B588 compiles the embedded error shader 82532A80; 82302208 and 82302348
    // compile the GFx sets at renderer init; 8254B330 compiles from a file through
    // 8257EEA0 (rerevved_recomp.192.cpp:9191, return address 8254B3F4).
    if (caller == 0x8254B3F4)
    {
        return "program_file";
    }
    if (caller == 0x8254B608 && (entry == "VSMain" || entry == "PSMain"))
    {
        return "error_shader";
    }
    if (caller == 0x82302434)
    {
        return "gfx_vs";
    }
    if (caller == 0x82302288)
    {
        return "gfx_ps";
    }
    return "other";
}

std::string SerializeManifest(const ManifestInput& input)
{
    std::vector<const CompileCapture*> captures;
    for (const CompileCapture& capture : input.captures)
    {
        captures.push_back(&capture);
    }
    std::stable_sort(captures.begin(), captures.end(), [](const CompileCapture* a, const CompileCapture* b)
                     {
                         return a->index < b->index;
                     });
    std::vector<const DescriptorRow*> rows;
    for (const DescriptorRow& row : input.descriptors)
    {
        rows.push_back(&row);
    }
    std::stable_sort(rows.begin(), rows.end(), [](const DescriptorRow* a, const DescriptorRow* b)
                     {
                         return a->index < b->index;
                     });
    uint32_t                        boot = 0, generation = 0, background = 0, run = 0, failed = 0, incomplete = 0, overlapped = 0, concurrentBoot = 0;
    std::map<std::string, uint32_t> reasons;
    for (const CompileCapture* capture : captures)
    {
        boot += capture->phase == "boot";
        generation += capture->phase == "generation";
        background += capture->phase == "background";
        run += capture->phase == "run";
        failed += static_cast<int32_t>(capture->hresult) < 0;
        incomplete += !capture->complete;
        overlapped += capture->overlapDescriptor >= 0;
        concurrentBoot += capture->concurrentBoot;
        if (!capture->complete)
        {
            ++reasons[capture->incompleteReason.empty() ? "in_flight" : capture->incompleteReason];
        }
    }
    std::string reasonJson = "{";
    for (const auto& [reason, count] : reasons)
    {
        reasonJson += fmt::format("{}{}:{}", reasonJson.size() > 1 ? "," : "", JsonQuote(reason), count);
    }
    reasonJson += "}";
    uint32_t uncaptured = 0;
    for (const DescriptorRow* row : rows)
    {
        for (const PassRow& pass : row->passes)
        {
            for (const StageRow* stage : { &pass.vsStage, &pass.gsStage, &pass.psStage })
            {
                uncaptured += stage->uncaptured;
            }
        }
    }
    const bool  runMode  = input.mode == GenerationModeName(GenerationMode::kRun);
    std::string runTotal = runMode ? fmt::format(",\"run\":{}", run) : std::string();
    std::string json     = fmt::format("{{\"schema\":2,\"mode\":{},\"totals\":{{\"captures\":{},\"boot\":{},\"generation\":{},\"background\":{}{},\"failed_compiles\":{},\"incomplete\":{},\"incomplete_reasons\":{},\"overlapped\":{},\"concurrent_boot\":{},\"late\":{},\"uncaptured_stages\":{},\"descriptors\":{}}},\n\"captures\":[\n", JsonQuote(input.mode), captures.size(), boot, generation, background, runTotal, failed, incomplete, reasonJson, overlapped, concurrentBoot, input.lateEntries, uncaptured, rows.size());
    for (size_t index = 0; index < captures.size(); ++index)
    {
        json += (index ? ",\n" : "") + captureJson(*captures[index]);
    }
    json += "\n],\n\"descriptors\":[\n";
    for (size_t index = 0; index < rows.size(); ++index)
    {
        json += (index ? ",\n" : "") + descriptorJson(*rows[index], input.mode);
    }
    json += "\n]";
    if (runMode)
    {
        std::vector<const CreateCapture*> creates;
        for (const CreateCapture& create : input.creates)
        {
            creates.push_back(&create);
        }
        std::stable_sort(creates.begin(), creates.end(), [](const CreateCapture* a, const CreateCapture* b)
                         {
                             return a->index < b->index;
                         });
        json += ",\n\"creates\":[\n";
        for (size_t index = 0; index < creates.size(); ++index)
        {
            json += (index ? ",\n" : "") + createJson(*creates[index]);
        }
        json += "\n]";
    }
    json += "}\n";
    return json;
}

bool Accessible(uint32_t address, uint32_t size, bool write)
{
    if (!size || address < 0x10000 || uint64_t{ address } + size > 0xFFFFF000ull)
    {
        return false;
    }
    auto* memory = REX_KERNEL_MEMORY();
    if (!memory)
    {
        return false;
    }
    auto* heap = memory->LookupHeap(address);
    if (!heap || memory->LookupHeap(address + size - 1) != heap)
    {
        return false;
    }
    const auto access = heap->QueryRangeAccess(address, address + size - 1);
    if (access == rex::memory::PageAccess::kNoAccess || (write && (static_cast<int>(access) & static_cast<int>(rex::memory::PageAccess::kReadWrite)) != static_cast<int>(rex::memory::PageAccess::kReadWrite)))
    {
        return false;
    }
    // The page table can mark a range readable with no host pages behind it, so
    // the host mapping is checked as well.
    const uint8_t* host = memory->virtual_membase() + address;
    const uint8_t* end  = host + size;
    while (host < end)
    {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(host, &info, sizeof(info)) || info.State != MEM_COMMIT || (info.Protect & PAGE_GUARD) != 0)
        {
            return false;
        }
        // PAGE_EXECUTE alone is execute-only, so it is neither readable nor writable.
        constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        constexpr DWORD kWritable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if ((info.Protect & (write ? kWritable : kReadable)) == 0)
        {
            return false;
        }
        host = static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize;
    }
    return true;
}

uint32_t Load32(const uint8_t* base, uint32_t address)
{
    if (!Accessible(address, 4))
    {
        return 0;
    }
    const uint8_t* source = base + address;
    return uint32_t{ source[0] } << 24 | uint32_t{ source[1] } << 16 | uint32_t{ source[2] } << 8 | uint32_t{ source[3] };
}

uint16_t Load16(const uint8_t* base, uint32_t address)
{
    if (!Accessible(address, 2))
    {
        return 0;
    }
    return static_cast<uint16_t>(uint16_t{ base[address] } << 8 | base[address + 1]);
}

uint8_t Load8(const uint8_t* base, uint32_t address)
{
    return Accessible(address, 1) ? base[address] : 0;
}

void Store32(uint8_t* base, uint32_t address, uint32_t value)
{
    base[address]     = static_cast<uint8_t>(value >> 24);
    base[address + 1] = static_cast<uint8_t>(value >> 16);
    base[address + 2] = static_cast<uint8_t>(value >> 8);
    base[address + 3] = static_cast<uint8_t>(value);
}

std::string ReadCString(const uint8_t* base, uint32_t address, size_t limit)
{
    std::string text;
    for (size_t index = 0; index < limit && Accessible(address + static_cast<uint32_t>(index), 1); ++index)
    {
        const char character = static_cast<char>(base[address + index]);
        if (character == 0)
        {
            break;
        }
        text.push_back(character);
    }
    return text;
}

bool ReadBytes(const uint8_t* base, uint32_t address, uint32_t size, std::vector<uint8_t>& out)
{
    if (!Accessible(address, size))
    {
        return false;
    }
    out.resize(size);
    if (!gpu::guest_d3d::CopyGuestGuarded(out.data(), base + address, size))
    {
        out.clear();
        return false;
    }
    return true;
}

std::optional<uint32_t> AtomicAdd32(uint8_t* base, uint32_t address, int32_t delta)
{
    if ((address & 3) || !Accessible(address, 4, true))
    {
        return std::nullopt;
    }
    auto*    cell = reinterpret_cast<volatile uint32_t*>(base + address);
    uint32_t seen = *cell;
    for (;;)
    {
        const uint32_t current = _byteswap_ulong(seen);
        const uint32_t wanted  = _byteswap_ulong(current + static_cast<uint32_t>(delta));
        const uint32_t before  = static_cast<uint32_t>(_InterlockedCompareExchange(reinterpret_cast<volatile long*>(cell), static_cast<long>(wanted), static_cast<long>(seen)));
        if (before == seen)
        {
            return current;
        }
        seen = before;
    }
}

PPCFunc* ResolveFunction(uint32_t address)
{
    auto* runtime = rex::Runtime::instance();
    auto* table   = runtime ? runtime->function_dispatcher() : nullptr;
    return table && address ? table->GetFunction(address) : nullptr;
}

void RecordFailure(std::string text)
{
    RunState&       s = state();
    std::lock_guard lock(s.failureMutex);
    if (s.failures.size() < 256)
    {
        s.failures.push_back(std::move(text));
    }
}

std::vector<std::string> Failures()
{
    RunState&       s = state();
    std::lock_guard lock(s.failureMutex);
    return s.failures;
}

GuestCaller::GuestCaller(PPCContext& threadContext, uint8_t* base, uint32_t stackPointer, uint32_t returnAddress)
: thread_(threadContext)
, base_(base)
, sp_((stackPointer - kCallerCapacity) & ~0xFu)
, callerSp_(stackPointer)
, return_(returnAddress)
{
}

uint8_t* GuestCaller::base() const
{
    return base_;
}

uint32_t GuestCaller::Call(PPCFunc* function, uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8)
{
    Args args;
    args.r[0] = r3;
    args.r[1] = r4;
    args.r[2] = r5;
    args.r[3] = r6;
    args.r[4] = r7;
    args.r[5] = r8;
    return CallWide(function, args);
}

uint32_t GuestCaller::CallWide(PPCFunc* function, const Args& args)
{
    PPCContext call{};
    call.r1.u64  = sp_;
    call.r13     = thread_.r13;
    call.fpscr   = thread_.fpscr;
    call.lr      = return_;
    call.r3.u64  = args.r[0];
    call.r4.u64  = args.r[1];
    call.r5.u64  = args.r[2];
    call.r6.u64  = args.r[3];
    call.r7.u64  = args.r[4];
    call.r8.u64  = args.r[5];
    call.r9.u64  = args.r[6];
    call.r10.u64 = args.r[7];
    Store32(base_, sp_, callerSp_);
    Store32(base_, sp_ + 0x54, args.stack54);
    Store32(base_, sp_ + 0x5C, args.stack5c);

    // The callee's FPSCR stays in the call context; the host control word it
    // mirrors goes back to what the intercepted thread had.
    struct HostFloatScope
    {
        uint32_t saved = PPCFPSCRRegister::Platform::getcsr();

        ~HostFloatScope()
        {
            PPCFPSCRRegister::Platform::setcsr(saved);
        }
    } floatScope;

    function(call, base_);
    return call.r3.u32;
}

std::optional<uint32_t> GuestCaller::CallAddress(uint32_t address, uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8)
{
    PPCFunc* function = ResolveFunction(address);
    if (!function)
    {
        RecordFailure(fmt::format("guest function {} is not registered", Hex32(address)));
        return std::nullopt;
    }
    return Call(function, r3, r4, r5, r6, r7, r8);
}

std::optional<uint32_t> GuestCaller::CallVirtual(uint32_t object, uint32_t slot, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8)
{
    const uint32_t vtable   = Load32(base_, object);
    PPCFunc*       function = vtable ? ResolveFunction(Load32(base_, vtable + slot * 4)) : nullptr;
    if (!function)
    {
        RecordFailure(fmt::format("virtual slot {} of object {} is not a registered guest function", slot, Hex32(object)));
        return std::nullopt;
    }
    return Call(function, object, r4, r5, r6, r7, r8);
}

std::optional<uint32_t> GuestCaller::CallVirtualWide(uint32_t object, uint32_t slot, Args args)
{
    const uint32_t vtable   = Load32(base_, object);
    PPCFunc*       function = vtable ? ResolveFunction(Load32(base_, vtable + slot * 4)) : nullptr;
    if (!function)
    {
        RecordFailure(fmt::format("virtual slot {} of object {} is not a registered guest function", slot, Hex32(object)));
        return std::nullopt;
    }
    args.r[0] = object;
    return CallWide(function, args);
}

void AddRef(uint8_t* base, uint32_t object)
{
    if (!AtomicAdd32(base, object + kRefCountOffset, 1))
    {
        RecordFailure(fmt::format("cannot add a reference to {}", Hex32(object)));
    }
}

std::optional<uint32_t> ReleaseRef(GuestCaller& caller, uint32_t object)
{
    uint8_t*   base     = caller.base();
    const auto previous = AtomicAdd32(base, object + kRefCountOffset, -1);
    if (!previous)
    {
        RecordFailure(fmt::format("object {} has no writable reference count", Hex32(object)));
        return std::nullopt;
    }
    if (*previous == 0)
    {
        AtomicAdd32(base, object + kRefCountOffset, 1);
        RecordFailure(fmt::format("release of {} with no references", Hex32(object)));
        return std::nullopt;
    }
    if (*previous == 1 && !caller.CallVirtual(object, kDeleteSlot))
    {
        return std::nullopt;
    }
    return *previous - 1;
}

void ConfigureCapture(const std::filesystem::path& outputRoot)
{
    RunState&       s = state();
    std::lock_guard lock(s.mutex);
    s.root = outputRoot;
}

void BeginTakeover(std::thread::id owner)
{
    RunState&       s = state();
    std::lock_guard lock(s.mutex);
    s.takeover = true;
    s.owner    = owner;
}

uint32_t BeginRun()
{
    RunState&       s = state();
    std::lock_guard lock(s.mutex);
    s.run           = true;
    s.pointCompiles = static_cast<uint32_t>(s.captures.size());
    return s.pointCompiles;
}

void ConfigureRun(uint32_t imageBase, uint32_t imageSize)
{
    RunState&       s = state();
    std::lock_guard lock(s.mutex);
    s.imageBase = imageBase;
    s.imageSize = imageSize;
    s.runMode.store(true, std::memory_order_release);
}

RunSnapshot SnapshotRun()
{
    RunState&       s = state();
    std::lock_guard lock(s.mutex);
    RunSnapshot     snapshot;
    snapshot.captures      = s.captures;
    snapshot.descriptors   = s.rows;
    snapshot.creates       = s.createLedger.creates;
    snapshot.lateEntries   = s.lateEntries;
    snapshot.lateCreates   = s.createLedger.late;
    snapshot.pointReached  = s.run;
    snapshot.pointCompiles = s.pointCompiles;
    return snapshot;
}

std::vector<CompileCapture> Captures()
{
    RunState&       s = state();
    std::lock_guard lock(s.mutex);
    return s.captures;
}

std::vector<DescriptorRow> Descriptors()
{
    RunState&       s = state();
    std::lock_guard lock(s.mutex);
    return s.rows;
}

bool SealCaptures(std::chrono::milliseconds timeout)
{
    RunState&        s = state();
    std::unique_lock lock(s.mutex);
    // Sealing first means a compile that enters while waiting is late, not
    // silently admitted after the drain check.
    s.sealed               = true;
    const bool     drained = s.idle.wait_for(lock, timeout, [&s]
                                             {
                                             return s.inFlight == 0;
                                             });
    const uint32_t pending = s.inFlight;
    const bool     run     = s.runMode.load();
    lock.unlock();
    if (!drained)
    {
        RecordFailure(run ? fmt::format("{} compile(s) or create(s) were still running when the captures were sealed; the manifest lists them as incomplete", pending) : fmt::format("{} compile(s) were still running when the captures were sealed; the manifest lists them as incomplete", pending));
    }
    return drained;
}

uint32_t LateEntries()
{
    RunState&       s = state();
    std::lock_guard lock(s.mutex);
    return s.lateEntries;
}

namespace
{

bool writeCaptureFiles(const std::filesystem::path& root, const CompileCapture& capture)
{
    const std::filesystem::path stem = root / CaptureFileStem(capture);
    std::error_code             error;
    std::filesystem::create_directories(stem.parent_path(), error);
    bool ok = true;
    if (capture.hlslStatus == CopyStatus::kOk && !writeFile(stem.string() + ".hlsl", capture.hlsl.data(), capture.hlsl.size()))
    {
        RecordFailure("cannot write " + stem.string() + ".hlsl");
        ok = false;
    }
    if (capture.containerStatus == CopyStatus::kOk && !writeFile(stem.string() + ".container.bin", capture.container.data(), capture.container.size()))
    {
        RecordFailure("cannot write " + stem.string() + ".container.bin");
        ok = false;
    }
    return ok;
}

class CaptureWindow
{
public:
    explicit CaptureWindow(int32_t descriptor)
    {
        RunState&             s = state();
        std::vector<uint32_t> running;
        {
            std::lock_guard lock(s.mutex);
            s.windowOpen       = true;
            s.windowDescriptor = descriptor;
            s.windowPass       = -1;
            s.windowStage.clear();
            s.windowCaptures.clear();
            for (CompileCapture& capture : s.captures)
            {
                if (!capture.complete && capture.incompleteReason.empty() && capture.overlapDescriptor < 0)
                {
                    capture.overlapDescriptor = descriptor;
                    running.push_back(capture.index);
                }
            }
        }
        for (const uint32_t index : running)
        {
            RecordFailure(fmt::format("capture {} was already compiling on another thread when descriptor {} began generating", index, descriptor));
        }
    }

    ~CaptureWindow()
    {
        Close();
    }

    CaptureWindow(const CaptureWindow&)            = delete;
    CaptureWindow& operator=(const CaptureWindow&) = delete;

    void BeginScope(int32_t pass, std::string stage)
    {
        RunState&       s = state();
        std::lock_guard lock(s.mutex);
        s.windowPass     = pass;
        s.windowStage    = std::move(stage);
        scopeStart_      = s.windowCaptures.size();
        scopeEmitsStart_ = s.emitCalls;
    }

    std::vector<uint32_t> EndScope(uint32_t& emits)
    {
        RunState&             s = state();
        std::lock_guard       lock(s.mutex);
        std::vector<uint32_t> slice(s.windowCaptures.begin() + static_cast<std::ptrdiff_t>(scopeStart_), s.windowCaptures.end());
        emits        = s.emitCalls - scopeEmitsStart_;
        s.windowPass = -1;
        s.windowStage.clear();
        return slice;
    }

    std::vector<uint32_t> Close()
    {
        RunState&             s = state();
        std::lock_guard       lock(s.mutex);
        std::vector<uint32_t> captures;
        if (open_)
        {
            open_    = false;
            captures = std::move(s.windowCaptures);
            s.windowCaptures.clear();
            s.windowOpen = false;
        }
        return captures;
    }

private:
    bool     open_            = true;
    size_t   scopeStart_      = 0;
    uint32_t scopeEmitsStart_ = 0;
};

constexpr uint32_t kFileWrapperReturn = 0x8257EEC4; // 8257EEA0 calls 8257EDC8 (rerevved_recomp.3.cpp:9727)
constexpr uint32_t kFileWrapperFrame  = 112;        // its stwu, so its saved LR sits at SP+104
constexpr uint32_t kPathLimit         = 260;        // 8254B330 copies the path with limit 260 (rerevved_recomp.192.cpp:9127)

thread_local uint32_t compileDepth = 0;

struct CompileDepthScope
{
    CompileDepthScope()
    {
        ++compileDepth;
    }

    ~CompileDepthScope()
    {
        --compileDepth;
    }
};

} // namespace

// Argument layout from the generated code: 8257EE38 takes r3 source, r4 length, r7 entry,
// r8 profile, r9 flags, r10 shader cell, SP+0x54 error cell; 8257EDC8 takes r3 path, r6 entry,
// r7 profile, r8 flags, r9 shader cell, r10 error cell. SP is the caller's.
void ObserveCompile(PPCContext& ctx, uint8_t* base, PPCFunc* original, CompileEntry entry)
{
    RunState&               s    = state();
    const bool              file = entry == CompileEntry::kFile;
    CompileCapture          record;
    const uint32_t          callerSp = ctx.r1.u32;
    const uint32_t          entryLr  = ctx.lr;
    const CompileDepthScope depth;
    record.entryFunction     = CompileEntryName(entry);
    uint32_t   hlslPointer   = 0;
    uint32_t   shaderCell    = 0;
    uint32_t   errorCell     = 0;
    const auto readArguments = [&]
    {
        record.caller = file && entryLr == kFileWrapperReturn ? Load32(base, callerSp + kFileWrapperFrame - 8) : entryLr;
        if (file)
        {
            record.sourcePath = ReadCString(base, ctx.r3.u32, kPathLimit);
            record.hlslStatus = CopyStatus::kEmpty;
            record.entry      = ReadCString(base, ctx.r6.u32);
            record.profile    = ReadCString(base, ctx.r7.u32);
            record.flags      = ctx.r8.u32;
            shaderCell        = ctx.r9.u32;
            errorCell         = ctx.r10.u32;
        }
        else
        {
            hlslPointer       = ctx.r3.u32;
            record.hlslLength = ctx.r4.u32;
            record.entry      = ReadCString(base, ctx.r7.u32);
            record.profile    = ReadCString(base, ctx.r8.u32);
            record.flags      = ctx.r9.u32;
            shaderCell        = ctx.r10.u32;
            errorCell         = Load32(base, callerSp + 0x54);
        }
        if (record.stage.empty())
        {
            record.stage = record.profile.size() >= 2 ? record.profile.substr(0, 2) : std::string("??");
        }
    };
    // Direct and stock read the arguments first and then reserve the index and
    // phase. Run mode reserves first, under the lock BeginRun takes, so a delayed
    // read cannot move a compile across the run point.
    const bool runMode = s.runMode.load();
    if (!runMode)
    {
        readArguments();
    }
    std::vector<uint32_t> concurrentWith;
    {
        std::unique_lock lock(s.mutex);
        if (s.sealed)
        {
            ++s.lateEntries;
            lock.unlock();
            if (!runMode)
            {
                RecordFailure(fmt::format("a compile from {} entered after the captures were sealed and was blocked", Hex32(record.caller)));
            }
            lock.lock();
            s.idle.wait(lock, []
                        {
                            return false;
                        });
        }
        record.index = static_cast<uint32_t>(s.captures.size());
        if (s.windowOpen && s.owner == std::this_thread::get_id())
        {
            record.phase      = "generation";
            record.descriptor = s.windowDescriptor;
            record.pass       = s.windowPass;
            if (!s.windowStage.empty())
            {
                record.stage = s.windowStage;
            }
            s.windowCaptures.push_back(record.index);
        }
        else
        {
            record.phase = EntryPhase(s.run, s.takeover);
            if (s.windowOpen)
            {
                record.overlapDescriptor = s.windowDescriptor;
            }
            for (CompileCapture& running : s.captures)
            {
                if (!running.complete && running.incompleteReason.empty() && running.phase != "generation")
                {
                    running.concurrentBoot = true;
                    record.concurrentBoot  = true;
                    concurrentWith.push_back(running.index);
                }
            }
        }
        s.captures.push_back(record);
        ++s.inFlight;
    }
    if (!runMode)
    {
        for (const uint32_t other : concurrentWith)
        {
            RecordFailure(fmt::format("capture {} compiled at the same time as capture {}; their order is not deterministic", record.index, other));
        }
        if (record.overlapDescriptor >= 0)
        {
            RecordFailure(fmt::format("capture {} compiled on another thread while descriptor {} was generating", record.index, record.overlapDescriptor));
        }
    }
    else
    {
        readArguments();
    }
    if (record.phase == "boot")
    {
        record.family = ClassifyBootCapture(record.caller, record.entry);
    }
    const ReadFn read = [base](uint32_t address, uint32_t size, std::vector<uint8_t>& out)
    {
        return ReadBytes(base, address, size, out);
    };
    if (!file)
    {
        std::vector<uint8_t> bytes;
        record.hlslStatus = CopyBuffer(record.hlslLength, hlslPointer, kMaxHlslBytes, read, bytes);
        record.hlsl.assign(bytes.begin(), bytes.end());
    }

    original(ctx, base);
    record.hresult = ctx.r3.u32;

    GuestCaller caller(ctx, base, callerSp, entryLr);
    const auto  bufferBytes = [&](uint32_t object, size_t limit, std::vector<uint8_t>& out)
    {
        const uint32_t vtable = Load32(base, object);
        PPCFunc*       data   = vtable ? ResolveFunction(Load32(base, vtable + kBufferData * 4)) : nullptr;
        PPCFunc*       size   = vtable ? ResolveFunction(Load32(base, vtable + kBufferSize * 4)) : nullptr;
        if (!data || !size)
        {
            out.clear();
            return CopyStatus::kUnreadable;
        }
        const uint32_t length  = caller.Call(size, object);
        const uint32_t pointer = caller.Call(data, object);
        return CopyBuffer(length, pointer, limit, read, out);
    };
    if (static_cast<int32_t>(record.hresult) >= 0 && shaderCell)
    {
        const uint32_t object  = Load32(base, shaderCell);
        record.containerStatus = object ? bufferBytes(object, kMaxContainerBytes, record.container) : CopyStatus::kEmpty;
    }
    else if (errorCell)
    {
        if (const uint32_t errorObject = Load32(base, errorCell))
        {
            std::vector<uint8_t> text;
            if (bufferBytes(errorObject, kMaxHlslBytes, text) == CopyStatus::kOk)
            {
                record.errors.assign(text.begin(), text.end());
            }
        }
    }

    if (file)
    {
        // The source is read inside the source object's own method (slot 1,
        // rerevved_recomp.143.cpp:10519-10526); no buffer exists at this entry to copy.
        record.incompleteReason = "source_not_captured";
    }
    else if (record.hlslStatus != CopyStatus::kOk)
    {
        record.incompleteReason = std::string("source_") + CopyStatusName(record.hlslStatus);
    }
    else if (static_cast<int32_t>(record.hresult) >= 0 && record.containerStatus != CopyStatus::kOk)
    {
        record.incompleteReason = std::string("container_") + CopyStatusName(record.containerStatus);
    }
    std::filesystem::path root;
    {
        std::lock_guard lock(s.mutex);
        root = s.root;
    }
    if (!writeCaptureFiles(root, record) && record.incompleteReason.empty())
    {
        record.incompleteReason = "files_not_written";
    }
    record.complete = record.incompleteReason.empty();
    if (!record.complete)
    {
        RecordFailure(fmt::format("capture {} is incomplete: {}", record.index, record.incompleteReason));
    }
    {
        std::lock_guard lock(s.mutex);
        record.overlapDescriptor = s.captures[record.index].overlapDescriptor;
        record.concurrentBoot    = s.captures[record.index].concurrentBoot;
        s.captures[record.index] = record;
        --s.inFlight;
    }
    s.idle.notify_all();
    if (runMode)
    {
        REXLOG_INFO("Shader harness: compile {} {} {} caller {} hresult {} at {} ms", record.index, record.phase, record.stage, Hex32(record.caller), Hex32(record.hresult), MillisecondsSinceProcessStart());
    }
}

void ObserveCreate(PPCContext& ctx, uint8_t* base, PPCFunc* original, CreateStage stage)
{
    RunState&             s = state();
    CreateCapture         record;
    std::vector<uint32_t> visible;
    std::filesystem::path root;
    bool                  admitted = false;
    {
        std::lock_guard lock(s.mutex);
        if (const auto index = AdmitCreate(s.createLedger, s.sealed, EntryPhase(s.run, s.takeover)))
        {
            admitted              = true;
            record.index          = *index;
            record.phase          = s.createLedger.creates[*index].phase;
            record.pointer        = ctx.r3.u32;
            record.pointerInImage = record.pointer >= s.imageBase && record.pointer - s.imageBase < s.imageSize;
            record.imageOffset    = record.pointerInImage ? record.pointer - s.imageBase : 0;
            visible               = CopiedCompiles(s.captures);
            root                  = s.root;
            ++s.inFlight;
        }
    }
    if (!admitted)
    {
        original(ctx, base);
        return;
    }
    record.stage         = CreateStageName(stage);
    record.entryFunction = CreateFunctionName(stage);
    record.caller        = ctx.r12.u32;
    if (const auto* thread = rex::system::XThread::GetCurrentThread())
    {
        record.thread = thread->thread_id();
    }
    const ReadFn read = [base](uint32_t address, uint32_t size, std::vector<uint8_t>& out)
    {
        return ReadBytes(base, address, size, out);
    };
    record.status = CopyContainerAtPointer(record.pointer, kMaxContainerBytes, read, record.container, record.length);
    {
        std::lock_guard lock(s.mutex);
        MatchCreateToCompiles(s.captures, visible, record);
    }
    bool filed = true;
    if (CreateNeedsFile(record))
    {
        const std::filesystem::path path = root / (CreateFileStem(record) + ".container.bin");
        std::error_code             error;
        std::filesystem::create_directories(path.parent_path(), error);
        filed = writeFile(path, record.container.data(), record.container.size());
        if (!filed)
        {
            RecordFailure("cannot write " + path.string());
        }
    }
    record.complete = CreateIsComplete(record.status, filed);
    {
        std::lock_guard lock(s.mutex);
        s.createLedger.creates[record.index] = record;
        --s.inFlight;
    }
    s.idle.notify_all();
    REXLOG_INFO("Shader harness: create {} {} {} caller {} thread {} pointer {} image {} match {} at {} ms", record.index, record.phase, record.stage, Hex32(record.caller), record.thread, Hex32(record.pointer), record.pointerInImage, record.compileMatch.basis, MillisecondsSinceProcessStart());
    original(ctx, base);
}

void ObserveCompileCore(PPCContext& ctx, uint8_t* base, PPCFunc* original)
{
    if (compileDepth == 0)
    {
        RecordFailure(fmt::format("a compile reached 8257EC58 outside a captured entry, from {}", Hex32(ctx.lr)));
    }
    original(ctx, base);
}

void ObserveEmit(PPCContext& ctx, uint8_t* base, PPCFunc* original)
{
    {
        RunState&       s = state();
        std::lock_guard lock(s.mutex);
        if (s.windowOpen && s.owner == std::this_thread::get_id())
        {
            ++s.emitCalls;
        }
    }
    original(ctx, base);
}

GuestDescriptor::GuestDescriptor(GuestCaller& caller)
: caller_(caller)
{
    const auto storage = caller_.CallAddress(kAllocNew, 20);
    if (!storage || !*storage)
    {
        RecordFailure("the guest allocator returned no descriptor storage");
        return;
    }
    address_ = *storage;
    caller_.CallAddress(kDescriptorInit, address_);
    ledgerAllocated("descriptor", address_);
}

GuestDescriptor::~GuestDescriptor()
{
    if (!address_)
    {
        return;
    }
    caller_.CallAddress(kFixedStringAssign, address_, kEmptyStringCell);
    caller_.CallAddress(kAllocDelete, address_);
    ledgerReleased("descriptor", address_);
}

uint32_t GuestDescriptor::address() const
{
    return address_;
}

bool GuestDescriptor::valid() const
{
    return address_ != 0;
}

void GuestDescriptor::AssignMaterialName(uint32_t material)
{
    caller_.CallAddress(kFixedStringAssign, address_, material + kMaterialNameOffset);
}

void GuestDescriptor::SetWords(const std::array<uint32_t, 4>& words)
{
    for (uint32_t index = 0; index < 4; ++index)
    {
        Store32(caller_.base(), address_ + 4 + index * 4, words[index]);
    }
}

std::array<uint32_t, 4> GuestDescriptor::Words() const
{
    std::array<uint32_t, 4> words{};
    for (uint32_t index = 0; index < 4; ++index)
    {
        words[index] = Load32(caller_.base(), address_ + 4 + index * 4);
    }
    return words;
}

std::string GuestDescriptor::Name() const
{
    return ReadCString(caller_.base(), Load32(caller_.base(), address_));
}

const char* GenerationModeName(GenerationMode mode)
{
    return mode == GenerationMode::kDirect ? "direct" : mode == GenerationMode::kStock ? "stock"
                                                                                       : "run";
}

namespace
{

SplitDescriptor readSplit(const uint8_t* base, uint32_t address)
{
    SplitDescriptor split;
    split.name = ReadCString(base, Load32(base, address));
    for (uint32_t index = 0; index < 4; ++index)
    {
        split.words[index] = Load32(base, address + 4 + index * 4);
    }
    return split;
}

void initPassRecords(uint8_t* base, GuestCaller& caller, uint32_t passes, uint32_t capacity)
{
    for (uint32_t index = 0; index < capacity; ++index)
    {
        const uint32_t record = passes + index * kPassRecordBytes;
        caller.CallAddress(kPassStringInit, record + kPassVsOffset);
        caller.CallAddress(kPassStringInit, record + kPassGsOffset);
        caller.CallAddress(kPassStringInit, record + kPassPsOffset);
        for (uint32_t byte = 0; byte < 4; ++byte)
        {
            base[record + kPassFlagsOffset + byte] = 0;
        }
        Store32(base, record + kPassWord64, 0);
        Store32(base, record + kPassWord68, 0);
        Store32(base, record + kPassWord72, 0);
        base[record + kPassByte76] = 0;
        base[record + kPassByte77] = 0;
        Store32(base, record + kPassWord80, 6);
        Store32(base, record + kPassWord84, 7);
    }
}

void destroyPassRecords(uint8_t* base, GuestCaller& caller, uint32_t array)
{
    const uint32_t count = Load32(base, array);
    for (uint32_t index = count; index-- > 0;)
    {
        caller.CallAddress(kPassRecordDestroy, array + 4 + index * kPassRecordBytes);
    }
    caller.CallAddress(kAllocDelete, array, kPassRecordBytes);
    ledgerReleased("pass_array", array);
}

bool stageProfilesMatch(const std::vector<uint32_t>& indices, const std::string& stage)
{
    const std::vector<CompileCapture> all = Captures();
    for (const uint32_t index : indices)
    {
        if (all[index].profile.compare(0, 3, stage + "_") != 0)
        {
            return false;
        }
    }
    return true;
}

// Deletes the slot 27 program through its deleting destructor, as the failure paths of
// 82383460 do (82383828, 823839E4).
class ProgramHolder
{
public:
    ProgramHolder(GuestCaller& caller, uint32_t program)
    : caller_(caller)
    , program_(program)
    {
        ledgerAllocated("program", program_);
    }

    ~ProgramHolder()
    {
        caller_.CallVirtual(program_, kProgramDelete, 1);
        ledgerReleased("program", program_);
    }

    ProgramHolder(const ProgramHolder&)            = delete;
    ProgramHolder& operator=(const ProgramHolder&) = delete;

    uint32_t address() const
    {
        return program_;
    }

private:
    GuestCaller& caller_;
    uint32_t     program_;
};

// Reads a returned stage's container back from its shader object, which holds it whether
// the stage compiled now or came from the guest's cache (setter 82549C98).
std::optional<ContainerDigests> stageContainer(GuestCaller& caller, uint32_t object)
{
    uint8_t* const base   = caller.base();
    const uint32_t vtable = Load32(base, object);
    if (vtable != kPixelShaderVtable && vtable != kVertexShaderVtable)
    {
        return std::nullopt;
    }
    const uint32_t       length = Load32(base, object + kShaderContainerLen);
    std::vector<uint8_t> bytes;
    if (!length || length > kMaxContainerBytes || !ReadBytes(base, Load32(base, object + kShaderContainerPtr), length, bytes))
    {
        return std::nullopt;
    }
    return SummarizeContainer(bytes);
}

// A stage that compiled in its window must hold one of those compiles' whole container;
// one that compiled nothing reuses the earliest capture with the same exact container.
std::string attributeStage(GuestCaller& caller, StageRow& row, const char* stageName, uint32_t object)
{
    if (!row.returned)
    {
        return {};
    }
    const auto digests = stageContainer(caller, object);
    if (digests && digests->layoutOk)
    {
        row.objectWordSha256 = digests->microcodeWordSha256;
    }
    if (!row.captures.empty())
    {
        if (!digests || !digests->layoutOk)
        {
            return fmt::format("the {} stage compiled but its shader object holds no readable container", stageName);
        }
        return MatchOwnCompiles(Captures(), row.captures, *digests, stageName);
    }
    row.uncaptured = true;
    if (!digests || !digests->layoutOk)
    {
        row.reuseBasis = "object_container_unreadable";
        return fmt::format("the {} stage compiled nothing and its shader object holds no readable container", stageName);
    }
    const ReuseMatch match = FindReuse(Captures(), *digests);
    row.reuseBasis         = match.basis;
    if (match.capture < 0)
    {
        return fmt::format("the {} stage compiled nothing and matches no single earlier capture ({})", stageName, match.basis);
    }
    row.uncaptured           = false;
    row.reusedCapture        = match.capture;
    row.reusedCaptures       = match.captures;
    row.reuseSourceAmbiguous = match.sourceAmbiguous;
    return {};
}

std::string runPass(GuestCaller& caller, CaptureWindow& window, uint32_t material, uint32_t passes, uint32_t work, uint32_t program, uint32_t passIndex, uint32_t passState, PassRow& pass)
{
    uint8_t* const base   = caller.base();
    const uint32_t record = passes + passIndex * kPassRecordBytes;
    pass.index            = passIndex;
    for (uint32_t byte = 0; byte < 4; ++byte)
    {
        pass.recordFlags[byte] = base[record + kPassFlagsOffset + byte];
    }
    pass.vs = readSplit(base, record + kPassVsOffset);
    pass.gs = readSplit(base, record + kPassGsOffset);
    pass.ps = readSplit(base, record + kPassPsOffset);

    const auto ready = caller.CallVirtual(program, kProgramReady);
    if (!ready || (*ready & 0xFF) == 0)
    {
        return fmt::format("pass {}: the program is not ready (slot 17 returned false; stock returns 16)", passIndex);
    }

    for (uint32_t offset = kWorkCells; offset < kWorkBytes; offset += 4)
    {
        Store32(base, work + offset, 0);
    }
    uint32_t cells[3];
    uint32_t stages[3];
    for (uint32_t stage = 0; stage < 3; ++stage)
    {
        cells[stage]  = work + kWorkCells + stage * kCellBytes;
        stages[stage] = work + kWorkStages + stage * 4;
    }

    struct StageCall
    {
        uint32_t    slot;
        uint32_t    descriptorOffset;
        const char* name;
        StageRow*   row;
    };

    const StageCall calls[3] = {
        { kSlotVertex, kPassVsOffset, "vs", &pass.vsStage },
        { kSlotGeometry, kPassGsOffset, "gs", &pass.gsStage },
        { kSlotPixel, kPassPsOffset, "ps", &pass.psStage },
    };
    std::string failure;
    uint32_t    results[3]{};
    for (uint32_t stage = 0; stage < 3; ++stage)
    {
        std::optional<uint32_t> result;
        window.BeginScope(static_cast<int32_t>(passIndex), calls[stage].name);
        result                     = caller.CallVirtual(material, calls[stage].slot, record + calls[stage].descriptorOffset, cells[stage]);
        results[stage]             = result.value_or(0);
        calls[stage].row->returned = results[stage] != 0;
        calls[stage].row->captures = window.EndScope(calls[stage].row->emitCalls);
        caller.CallAddress(kSmartPointerAssign, stages[stage], results[stage]);
        if (results[stage])
        {
            RunState&       s = state();
            std::lock_guard lock(s.mutex);
            ++s.stageRefs.taken;
        }
    }
    if (!results[0] || !results[2])
    {
        failure = fmt::format("pass {}: slot {} returned no {} shader object", passIndex, results[0] ? 23 : 21, results[0] ? "pixel" : "vertex");
    }
    const auto compose = caller.CallVirtual(material, kSlotCompose, results[0], results[1], results[2]);
    pass.compose       = compose.value_or(0xFFFFFFFFu);
    if (failure.empty() && pass.compose != 0)
    {
        failure = fmt::format("pass {}: slot 25 returned {}", passIndex, pass.compose);
    }
    if (failure.empty() && !stageProfilesMatch(pass.vsStage.captures, "vs"))
    {
        failure = fmt::format("pass {}: the vertex stage compiled a non-vertex profile", passIndex);
    }
    if (failure.empty() && !stageProfilesMatch(pass.psStage.captures, "ps"))
    {
        failure = fmt::format("pass {}: the pixel stage compiled a non-pixel profile", passIndex);
    }

    // 82383E5C walks the stages: stage check (vtable +88, r6 = address of the key [stage+8]),
    // binding (+92, r5 = the key as the check left it), then slot 26 (+104) per output cell
    // element. A false check returns 16; a missing binding or false slot 26 returns 32.
    for (uint32_t stage = 0; failure.empty() && stage < 3; ++stage)
    {
        const uint32_t object = Load32(base, stages[stage]);
        if (!object)
        {
            continue;
        }
        Store32(base, work + kWorkKey, Load32(base, object + kStageKey));
        const auto check = caller.CallVirtual(program, kProgramStageCheck, passState, object, work + kWorkKey);
        if (!check || (*check & 0xFF) == 0)
        {
            failure = fmt::format("pass {}: the program rejected the {} stage (slot 22 returned false; stock returns 16)", passIndex, calls[stage].name);
            break;
        }
        const uint32_t key    = Load32(base, work + kWorkKey);
        const auto     target = caller.CallVirtual(program, kProgramStageBind, passState, key, 0);
        if (!target || *target == 0)
        {
            failure = fmt::format("pass {}: the program bound nothing for the {} stage (slot 23 returned null; stock returns 32)", passIndex, calls[stage].name);
            break;
        }
        const uint32_t elementArray = Load32(base, cells[stage]);
        const uint32_t elementCount = Load32(base, cells[stage] + kCellCount);
        if (elementCount > kMaxCellElements)
        {
            failure = fmt::format("pass {}: the {} stage cell holds {} elements, above the limit of {}", passIndex, calls[stage].name, elementCount, kMaxCellElements);
            break;
        }
        for (uint32_t element = 0; element < elementCount; ++element)
        {
            const uint32_t value = Load32(base, elementArray + element * 4);
            if (!value)
            {
                continue;
            }
            GuestCaller::Args args;
            args.r[1]       = program;
            args.r[2]       = *target;
            args.r[3]       = value;
            args.r[4]       = record + kPassVsOffset;
            args.r[5]       = record + kPassGsOffset;
            args.r[6]       = record + kPassPsOffset;
            args.r[7]       = record + kPassWord64;
            args.stack54    = passState;
            args.stack5c    = key;
            const auto bind = caller.CallVirtualWide(material, kSlotBind, args);
            if (!bind || (*bind & 0xFF) == 0)
            {
                failure = fmt::format("pass {}: slot 26 rejected element {} of the {} stage (stock returns 32)", passIndex, element, calls[stage].name);
                break;
            }
        }
    }

    for (uint32_t stage = 0; stage < 3; ++stage)
    {
        const std::string reason = attributeStage(caller, *calls[stage].row, calls[stage].name, results[stage]);
        if (!reason.empty() && failure.empty())
        {
            failure = fmt::format("pass {}: {}", passIndex, reason);
        }
    }

    for (uint32_t stage = 3; stage-- > 0;)
    {
        caller.CallAddress(kCellClear, cells[stage]);
        if (const uint32_t array = Load32(base, cells[stage]))
        {
            caller.CallAddress(kCellFree, array, 3);
        }
    }
    for (uint32_t stage = 3; stage-- > 0;)
    {
        const uint32_t object = Load32(base, stages[stage]);
        if (!object)
        {
            continue;
        }
        const auto      after = ReleaseRef(caller, object);
        RunState&       s     = state();
        std::lock_guard lock(s.mutex);
        if (after && *after == 0)
        {
            ++s.stageRefs.destroyed;
        }
        else if (after)
        {
            ++s.stageRefs.retained;
            s.stageRefs.maxRetained = std::max(s.stageRefs.maxRetained, *after);
        }
    }
    return failure;
}

std::string failedCompiles(const std::vector<uint32_t>& indices)
{
    const std::vector<CompileCapture> all = Captures();
    std::string                       text;
    for (const uint32_t index : indices)
    {
        const CompileCapture& capture = all[index];
        const bool            file    = capture.entryFunction == "8257EDC8";
        if (static_cast<int32_t>(capture.hresult) < 0 || (!file && capture.hlslStatus != CopyStatus::kOk) || capture.containerStatus != CopyStatus::kOk)
        {
            text += fmt::format("{}capture {} {} hresult {} hlsl {} container {} errors: {}", text.empty() ? "" : "; ", index, capture.profile, Hex32(capture.hresult), CopyStatusName(capture.hlslStatus), CopyStatusName(capture.containerStatus), capture.errors.substr(0, 200));
        }
    }
    return text;
}

std::string generateDirect(GuestCaller& caller, CaptureWindow& window, uint32_t material, uint32_t descriptor, DescriptorRow& row)
{
    uint8_t* const base     = caller.base();
    const uint32_t capacity = Load32(base, material + kMaterialPassCapacity);
    if (!capacity || capacity > kMaxPassCapacity)
    {
        return fmt::format("material pass capacity {} is outside 1..{}", capacity, kMaxPassCapacity);
    }
    const auto array = caller.CallAddress(kAllocNewArray, capacity * kPassRecordBytes + 4);
    if (!array || !*array)
    {
        return "the guest allocator returned no pass storage";
    }
    ledgerAllocated("pass_array", *array);
    Store32(base, *array, capacity);
    const uint32_t passes = *array + 4;
    initPassRecords(base, caller, passes, capacity);

    const auto  work = caller.CallAddress(kAllocNew, kWorkBytes);
    std::string failure;
    if (!work || !*work)
    {
        failure = "the guest allocator returned no work storage";
    }
    else
    {
        ledgerAllocated("work_block", *work);
        Store32(base, *work + kWorkCount, 0);
        const auto split     = caller.CallVirtual(material, kSlotSplit, descriptor, passes, capacity, *work + kWorkCount);
        row.splitReturn      = split.value_or(0xFFFFFFFFu);
        const uint32_t count = Load32(base, *work + kWorkCount);
        if (!split || row.splitReturn != 0)
        {
            failure = fmt::format("slot 24 returned {}", row.splitReturn);
        }
        else if (count == 0 || count > capacity)
        {
            failure = fmt::format("slot 24 produced {} passes for a capacity of {}", count, capacity);
        }
        else
        {
            const auto created = caller.CallVirtual(material, kSlotProgram, descriptor);
            if (!created || *created == 0)
            {
                failure = "slot 27 returned no program";
            }
            else
            {
                ProgramHolder program(caller, *created);
                const auto    described = caller.CallVirtual(material, kSlotDescribe, program.address(), descriptor, passes, count);
                if (!described || (*described & 0xFF) == 0)
                {
                    failure = "slot 28 rejected the program (stock deletes it and fails)";
                }
                else
                {
                    caller.CallVirtual(program.address(), kProgramPassFlag, base[passes + kPassFlagsOffset]);
                    for (uint32_t pass = 0; failure.empty() && pass < count; ++pass)
                    {
                        const uint32_t record = passes + pass * kPassRecordBytes;
                        PassRow        passRow;
                        passRow.index = pass;
                        Store32(base, *work + kWorkState, 0);
                        const auto wanted = caller.CallVirtual(program.address(), kProgramPassState, *work + kWorkState);
                        if (!wanted || (*wanted & 0xFF) == 0)
                        {
                            passRow.skipped = true;
                            row.passes.push_back(std::move(passRow));
                            continue;
                        }
                        const uint32_t passState = Load32(base, *work + kWorkState);
                        // A record whose byte +61 is set also goes through the program's pass
                        // setup (+80) with bytes +62, +76, +77 and words +80, +84.
                        if (base[record + kPassFlagsOffset + 1] != 0)
                        {
                            GuestCaller::Args args;
                            args.r[1]        = passState;
                            args.r[2]        = base[record + kPassFlagsOffset + 2];
                            args.r[3]        = base[record + kPassByte76];
                            args.r[4]        = Load32(base, record + kPassWord80);
                            args.r[5]        = base[record + kPassByte77];
                            args.r[6]        = Load32(base, record + kPassWord84);
                            const auto setup = caller.CallVirtualWide(program.address(), kProgramPassSetup, args);
                            if (!setup || (*setup & 0xFF) == 0)
                            {
                                passRow.failure = fmt::format("pass {}: the program's pass setup (slot 20) rejected the record", pass);
                                failure         = passRow.failure;
                                row.passes.push_back(std::move(passRow));
                                break;
                            }
                        }
                        failure         = runPass(caller, window, material, passes, *work, program.address(), pass, passState, passRow);
                        passRow.failure = failure;
                        row.passes.push_back(std::move(passRow));
                    }
                }
            }
        }
        caller.CallAddress(kAllocDelete, *work);
        ledgerReleased("work_block", *work);
    }
    destroyPassRecords(base, caller, *array);
    return failure;
}

std::string generateStock(GuestCaller& caller, uint32_t material, uint32_t descriptor)
{
    const auto result = caller.CallAddress(kStockGenerate, material, descriptor);
    if (!result || *result == 0)
    {
        return "slot 19 returned no shader program";
    }
    return {};
}

} // namespace

GenerationOutcome GenerateFromDescriptor(GuestCaller& caller, uint32_t material, GuestDescriptor& descriptor, std::string source, GenerationMode mode)
{
    RunState&                     s     = state();
    const std::string             name  = descriptor.Name();
    const std::array<uint32_t, 4> words = descriptor.Words();
    GenerationOutcome             outcome;
    const std::string             key = fmt::format("{}|{}|{}|{}|{}", name, words[0], words[1], words[2], words[3]);
    DescriptorRow                 row;
    {
        std::lock_guard lock(s.mutex);
        const auto      found = s.rowKeys.find(key);
        if (found != s.rowKeys.end())
        {
            DescriptorRow& existing = s.rows[found->second];
            if (std::find(existing.sources.begin(), existing.sources.end(), source) == existing.sources.end())
            {
                existing.sources.push_back(std::move(source));
            }
            outcome.index     = found->second;
            outcome.duplicate = true;
            outcome.ok        = existing.status == "ok";
            return outcome;
        }
        row.index = static_cast<uint32_t>(s.rows.size());
        row.name  = name;
        row.words = words;
        row.sources.push_back(std::move(source));
        outcome.index  = row.index;
        s.rowKeys[key] = row.index;
        s.rows.push_back(row);
    }

    std::string failure;
    {
        CaptureWindow window(static_cast<int32_t>(row.index));
        failure      = mode == GenerationMode::kDirect ? generateDirect(caller, window, material, descriptor.address(), row) : generateStock(caller, material, descriptor.address());
        row.captures = window.Close();
    }
    row.generated                    = true;
    const std::string compileFailure = failedCompiles(row.captures);
    row.failure                      = failure;
    if (!compileFailure.empty())
    {
        row.failure += (row.failure.empty() ? "" : "; ") + compileFailure;
    }
    for (const PassRow& pass : row.passes)
    {
        for (const StageRow* stage : { &pass.vsStage, &pass.gsStage, &pass.psStage })
        {
            if (stage->uncaptured)
            {
                row.failure += fmt::format("{}pass {}: a returned stage compiled nothing and matched no earlier capture", row.failure.empty() ? "" : "; ", pass.index);
            }
        }
    }
    row.status = row.failure.empty() ? "ok" : "failed";
    if (!row.failure.empty())
    {
        RecordFailure(fmt::format("descriptor {} ({}): {}", row.index, row.sources.front(), row.failure));
    }
    outcome.ok = row.failure.empty();
    {
        std::lock_guard lock(s.mutex);
        s.rows[outcome.index] = std::move(row);
    }
    return outcome;
}

std::string ManifestText(GenerationMode mode)
{
    ManifestInput input;
    input.mode        = GenerationModeName(mode);
    input.captures    = Captures();
    input.descriptors = Descriptors();
    {
        RunState&       s = state();
        std::lock_guard lock(s.mutex);
        input.lateEntries = s.lateEntries;
    }
    return SerializeManifest(input);
}

std::string ManifestText(GenerationMode mode, const RunSnapshot& snapshot)
{
    ManifestInput input;
    input.mode        = GenerationModeName(mode);
    input.captures    = snapshot.captures;
    input.descriptors = snapshot.descriptors;
    input.creates     = snapshot.creates;
    input.lateEntries = snapshot.lateEntries;
    return SerializeManifest(input);
}

namespace
{

bool writeManifestText(const std::filesystem::path& path, const std::string& text)
{
    const std::filesystem::path temporary = path.string() + ".tmp";
    std::error_code             error;
    if (!writeFile(temporary, text.data(), text.size()))
    {
        return false;
    }
    std::filesystem::rename(temporary, path, error);
    return !error;
}

} // namespace

bool WriteManifest(const std::filesystem::path& path, GenerationMode mode)
{
    return writeManifestText(path, ManifestText(mode));
}

bool WriteManifest(const std::filesystem::path& path, GenerationMode mode, const RunSnapshot& snapshot)
{
    return writeManifestText(path, ManifestText(mode, snapshot));
}

std::string LifetimeJson()
{
    RunState&       s = state();
    std::lock_guard lock(s.mutex);
    std::string     kinds;
    for (const auto& [kind, counters] : s.ledger)
    {
        kinds += fmt::format("{}{{\"kind\":{},\"allocated\":{},\"released\":{}}}", kinds.empty() ? "" : ",", JsonQuote(kind), counters.allocated, counters.released);
    }
    std::string outstanding;
    for (const auto& [address, kind] : s.live)
    {
        outstanding += fmt::format("{}{{\"kind\":{},\"address\":{}}}", outstanding.empty() ? "" : ",", JsonQuote(kind), JsonQuote(Hex32(address)));
    }
    return fmt::format("{{\"owned\":[{}],\"outstanding\":[{}],\"stage_objects\":{{\"references_taken\":{},\"destroyed_on_release\":{},\"retained_after_release\":{},\"max_count_after_release\":{}}}}}", kinds, outstanding, s.stageRefs.taken, s.stageRefs.destroyed, s.stageRefs.retained, s.stageRefs.maxRetained);
}

RunVerdict DecideRun(const RunTimes& times)
{
    if (times.resume < 0 || times.resume >= times.deadline)
    {
        return { kRunTimeout, "timeout" };
    }
    if (times.exitSeen || (times.exit >= 0 && times.exit < times.deadline))
    {
        return { kRunEarlyExit, "guest main thread exited before the limit" };
    }
    return { kRunCompleted, "completed" };
}

int RunExitCode(int verdict, bool manifestWritten, bool summaryWritten)
{
    return manifestWritten && summaryWritten ? verdict : kRunFailed;
}

} // namespace rerevved::offline
