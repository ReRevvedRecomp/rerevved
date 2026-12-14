// native_guest_page_proof_hosts: the validated kernel read and word store of a proven word through the page proof's host
// address. native_page_proof_hosts consumes IndexedBuffer roots in tool-mode heaps with the option off and on; each must
// leave the same result, guest bytes and page proof and pin counts, including the refusals of an unwritable or unmapped
// object page and a writable check over two pages. page_proof_hosts_bench (hidden) consumes the IndexedBuffer roots of a
// frame capture (REREVVED_CONSUME_BENCH_CAPTURE) in passes alternating the option, the order flipping every pair
// (REREVVED_CONSUME_BENCH_PASSES pairs, 15), and requires the same results, bytes and counts in both modes.
#include "gpu/guest_d3d/guest_page_proofs.h"
#include "gpu/guest_d3d/indexed_buffer_consume.h"
#include "gpu/guest_d3d/native_draw_dispatch.h"
#include "gpu/guest_d3d/native_draw_hook.h"
#include "gpu/guest_d3d/ring_stubs.h"

#if REREVVED_DEVELOPER
#include "gpu/guest_d3d/frame_replay.h"
#endif

#include <rex/kernel/init.h>
#include <rex/memory/utils.h>
#include <rex/ppc/context.h>
#include <rex/runtime.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace rerevved::gpu::guest_d3d;
using rex::X_STATUS;

namespace
{

// A writable 64 KiB region, a read-only one after it, and an unmapped one after that.
constexpr std::uint32_t kRegion = 0x40100000, kReadOnly = kRegion + 0x10000, kUnmapped = kRegion + 0x30000;
constexpr std::uint32_t kPcr = kRegion + 0xB000, kStack = kRegion + 0xF000, kCaller = 0x8250C768;

struct HostRoot
{
    const char*   what;
    std::uint32_t graphics, vertex;
    bool          consumed;
};

struct Outcome
{
    bool                      consumed = false;
    std::vector<std::uint8_t> bytes;
    NativeDrawPageProofCounts counts;

    bool operator==(const Outcome& other) const
    {
        return consumed == other.consumed && bytes == other.bytes && counts.hits == other.counts.hits && counts.queries == other.counts.queries &&
               counts.pinHits == other.counts.pinHits && counts.pinProofs == other.counts.pinProofs;
    }
};

void put(std::uint8_t* base, std::uint32_t address, std::uint32_t value)
{
    rex::memory::store_and_swap<std::uint32_t>(base + address, value);
}

std::uint32_t get(const std::uint8_t* base, std::uint32_t address)
{
    return rex::memory::load_and_swap<std::uint32_t>(base + address);
}

// Restores the option and removes the dispatcher.
struct Installed
{
    ~Installed()
    {
        SetNativeDrawPageProofHosts(false);
        ringStubsActive.store(false);
        ringStubsValidatedDevice.store(0);
        (void)RemoveNativeDrawDispatcher(std::chrono::seconds(10));
    }
};

NativeDrawDispatchConfig kernelConfig()
{
    NativeDrawDispatchConfig config;
    config.mode            = NativeDrawMode::Skip;
    config.devicePin       = true;
    config.dirtyClearBlock = true;
    return config;
}

} // namespace

TEST_CASE("native_page_proof_hosts_slots", "[ctest][native-draw-dispatch][timeout-60]")
{
    std::array<std::uint8_t, 2 * 4096> bytes{};
    GuestPageProofs                    proofs;
    const auto                         hosted = [&](std::uint32_t low, std::uint32_t) -> std::optional<GuestPageProofs::PageAnswer>
    {
        return GuestPageProofs::PageAnswer{ 3, bytes.data() + (low & 0x1000) };
    };
    const auto plain = [](std::uint32_t, std::uint32_t) -> std::optional<std::uint8_t>
    {
        return std::uint8_t{ 1 };
    };
    REQUIRE(proofs.Access(0x10000010, 0x10000013, hosted) == std::uint8_t{ 3 });
    REQUIRE(proofs.RecentHost() == bytes.data());
    REQUIRE(proofs.Access(0x10001FF0, 0x10001FF3, plain) == std::uint8_t{ 1 });
    UNSCOPED_INFO("a page asked without a host keeps none");
    REQUIRE(proofs.RecentHost() == nullptr);
    UNSCOPED_INFO("a later answer of the first page names its host again, without a query");
    REQUIRE((proofs.Access(0x10000FFC, 0x10000FFF, plain) == std::uint8_t{ 3 } && proofs.RecentHost() == bytes.data() && proofs.queries == 2 && proofs.hits == 1));
    UNSCOPED_INFO("the recent page answers alone, counted as a hit, with the word's host address");
    std::uint8_t access = 0;
    REQUIRE((proofs.RecentHit(0x10000100, 0x10000103, access) == bytes.data() + 0x100 && access == 3 && proofs.hits == 2));
    UNSCOPED_INFO("another page, a span over two pages and a page without a host leave the answer to Access, uncounted");
    REQUIRE((proofs.RecentHit(0x10001000, 0x10001003, access) == nullptr && proofs.RecentHit(0x10000FFE, 0x10001001, access) == nullptr && proofs.hits == 2));
    REQUIRE(proofs.Access(0x10001FF0, 0x10001FF3, plain) == std::uint8_t{ 1 });
    REQUIRE((proofs.RecentHit(0x10001FF0, 0x10001FF3, access) == nullptr && proofs.hits == 3));
}

TEST_CASE("native_page_proof_hosts", "[ctest][native-draw-dispatch][timeout-60]")
{
    rex::Runtime runtime(std::filesystem::path{});
    REQUIRE(runtime.Setup(rex::RuntimeConfig{ .kernel_init = rex::kernel::InitializeKernel, .tool_mode = true }) == X_STATUS_SUCCESS);
    auto* memory = runtime.memory();
    REQUIRE(memory != nullptr);
    constexpr std::uint32_t kAllocation = rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit;
    auto*                   heap        = memory->LookupHeap(kRegion);
    REQUIRE((heap && heap->AllocFixed(kRegion, 0x10000, 0x10000, kAllocation, rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite) &&
             heap->AllocFixed(kReadOnly, 0x10000, 0x10000, kAllocation, rex::memory::kMemoryProtectRead)));
    auto* base = memory->virtual_membase();

    NativeDrawDispatcher dispatcher(kernelConfig());
    REQUIRE(InstallNativeDrawDispatcher(dispatcher));
    const Installed installed;
    ringStubsActive.store(true);

    // A dirty 0x80000 root with a VS and no PS or declaration: consumed with the shadow words G+0x2920/0x2924 and the stamp
    // VS+64 the update stores, and the dirty clears.
    const auto prepare = [&](const HostRoot& root)
    {
        std::memset(base + kRegion, 0, 0x10000);
        const auto g = root.graphics, vs = root.vertex;
        put(base, g + 0x14, 0x80000);
        put(base, g + 0x30, kRegion + 0x8000);
        put(base, g + 0x34, kRegion + 0x9000);
        put(base, g + 0x38, kRegion + 0x9000);
        put(base, g + 0x2954, 5);
        put(base, g + 0x2A9C, 7);
        put(base, g + 0x3198, vs);
        if (vs >= kRegion && vs < kRegion + 0x10000)
        {
            put(base, vs + 0x370, 0x12345678);
            put(base, vs + 0x374, 0x0000AAAA);
        }
        put(base, kPcr + 0x70, kStack + 0x800);
        put(base, kPcr + 0x74, kStack - 0x2000);
        ringStubsValidatedDevice.store(g);
    };
    const auto run = [&](const HostRoot& root, bool hosts)
    {
        SetNativeDrawPageProofHosts(hosts);
        prepare(root);
        PPCContext ctx{};
        ctx.r1.u64  = kStack;
        ctx.r3.u64  = root.graphics;
        ctx.r4.u64  = 4;
        ctx.r6.u64  = 3;
        ctx.r7.u64  = 6;
        ctx.r13.u64 = kPcr;
        ctx.lr      = kCaller;
        Outcome outcome;
        (void)TakeNativeDrawPageProofCounts();
        {
            const NativeDrawScope scope(NativeDrawHook::IndexedBuffer, ctx, base);
            outcome.consumed = ConsumeIndexedBuffer(scope, ctx, false);
        }
        outcome.counts = TakeNativeDrawPageProofCounts();
        outcome.bytes.assign(base + kRegion, base + kRegion + 0x20000);
        return outcome;
    };

    const HostRoot roots[] = {
        { "a consumed dirty root", kRegion + 0x1000, kRegion + 0x5000, true },
        { "a VS on a read-only page refuses at the stamp's writable check", kRegion + 0x1000, kReadOnly + 0x4000, false },
        { "a VS on an unmapped page refuses at its first word", kRegion + 0x1000, kUnmapped + 0x4000, false },
        // G+0x2920 is 4 bytes short of a page end, so the 12-byte shadow check spans two pages and takes the per-word path.
        { "a shadow check over two pages", kRegion + 0x16D8, kRegion + 0x6000, true },
    };
    // The device pin outlives a root (it is proven once per frame and device), so each root runs once before the
    // compared runs, which then both find it held.
    for (const auto& root : roots)
    {
        (void)run(root, false);
        const auto off = run(root, false);
        UNSCOPED_INFO(root.what);
        REQUIRE(off.consumed == root.consumed);
        if (root.consumed)
        {
            UNSCOPED_INFO("the consumed root stores the shadows and the stamp");
            REQUIRE((get(base, root.graphics + 0x2920) == 0x12345678 && get(base, root.graphics + 0x2924) == 0x0000AAAA && get(base, root.vertex + 64) == 7 && get(base, root.graphics + 0x14) == 0));
            UNSCOPED_INFO("the consume asked page proofs");
            REQUIRE((off.counts.queries > 0 && off.counts.hits > 0));
        }
        const auto on = run(root, true);
        UNSCOPED_INFO(root.what);
        UNSCOPED_INFO(std::format("off: consumed {} hits {} queries {} pin hits {} pin proofs {}; on: consumed {} hits {} queries {} pin hits {} pin proofs {}; bytes equal {}", off.consumed, off.counts.hits, off.counts.queries, off.counts.pinHits, off.counts.pinProofs, on.consumed, on.counts.hits, on.counts.queries, on.counts.pinHits, on.counts.pinProofs, on.bytes == off.bytes));
        REQUIRE(on == off);
    }
}

#if REREVVED_DEVELOPER

namespace
{

std::string benchEnvironment(const char* name)
{
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string();
}

struct BenchSpan
{
    std::uint32_t                                    address = 0;
    std::shared_ptr<const std::vector<std::uint8_t>> bytes;
};

struct BenchRoot
{
    NativeDrawSubmission   submission;
    std::vector<BenchSpan> spans;
    bool                   dirty = false; // a 0x1E0000 bit at G+0x14
};

struct BenchPass
{
    double                     allNs = 0, dirtyNs = 0, cleanNs = 0;
    std::vector<bool>          consumed;
    std::vector<std::uint64_t> digests;
    NativeDrawPageProofCounts  counts;
};

double median(std::vector<double> values)
{
    std::ranges::sort(values);
    const auto middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}

double nsSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
}

} // namespace

TEST_CASE("page_proof_hosts_bench", "[.][renderer-research][page-proof-hosts-bench][timeout-900]")
{
    const auto directory = benchEnvironment("REREVVED_CONSUME_BENCH_CAPTURE");
    if (directory.empty())
        SKIP("set REREVVED_CONSUME_BENCH_CAPTURE to a frame capture directory");
    const auto   passesText = benchEnvironment("REREVVED_CONSUME_BENCH_PASSES");
    const auto   passes     = passesText.empty() ? std::size_t{ 15 } : std::clamp<std::size_t>(std::stoul(passesText), 3, 101);
    CaptureFiles capture;
    std::string  error;
    const bool   loaded = CaptureFiles::Load(directory, capture, error);
    UNSCOPED_INFO("the capture loads: " + error);
    REQUIRE(loaded);

    // Each IndexedBuffer root with its device view and every word its build read, at their captured addresses.
    std::vector<BenchRoot>  roots;
    std::uint32_t           graphics = 0;
    std::set<std::uint32_t> pages;
    for (const auto& set : capture.sets)
        for (const auto& draw : set.draws)
        {
            if (draw.submission.hook != NativeDrawHook::IndexedBuffer)
                continue;
            BenchRoot root;
            root.submission = draw.submission;
            bool viewed     = false;
            for (const auto& item : draw.items)
            {
                if ((item.kind != CapturedItem::Kind::Read && item.kind != CapturedItem::Kind::View) || item.physical || !item.size || item.size >= (1U << 24) ||
                    item.address + item.size > (std::uint64_t{ 1 } << 32))
                    continue;
                auto bytes = capture.Blob(item.bytes);
                if (!bytes || bytes->size() != item.size)
                    continue;
                const auto address = static_cast<std::uint32_t>(item.address);
                if (item.kind == CapturedItem::Kind::View && address == root.submission.Graphics() && item.size == 0x3500)
                {
                    viewed     = true;
                    root.dirty = ((std::uint32_t{ (*bytes)[0x14] } << 24 | std::uint32_t{ (*bytes)[0x15] } << 16) & 0x1E0000) != 0;
                }
                for (std::uint64_t page = address >> 16; page <= (item.address + item.size - 1) >> 16; ++page)
                    pages.insert(static_cast<std::uint32_t>(page << 16));
                root.spans.push_back({ address, std::move(bytes) });
            }
            if (!viewed)
                continue;
            if (!graphics)
                graphics = root.submission.Graphics();
            if (root.submission.Graphics() == graphics)
                roots.push_back(std::move(root));
        }
    UNSCOPED_INFO("the capture holds IndexedBuffer roots with a device view");
    REQUIRE(!roots.empty());

    rex::Runtime runtime(std::filesystem::path{});
    REQUIRE(runtime.Setup(rex::RuntimeConfig{ .kernel_init = rex::kernel::InitializeKernel, .tool_mode = true }) == X_STATUS_SUCCESS);
    auto* memory = runtime.memory();
    REQUIRE(memory != nullptr);
    constexpr std::uint32_t kAllocation = rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit;
    constexpr std::uint32_t kWritable   = rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite;
    // The KPCR goes on a page no root uses.
    std::uint32_t pcr = 0x4F000000;
    while (pages.contains(pcr))
        pcr += 0x10000;
    pages.insert(pcr);
    for (const auto page : pages)
    {
        auto* heap = memory->LookupHeap(page);
        UNSCOPED_INFO(std::format("the page {:#x} is committed", page));
        REQUIRE((heap && heap->AllocFixed(page, 0x10000, 0x10000, kAllocation, kWritable)));
    }
    auto* base = memory->virtual_membase();

    NativeDrawDispatcher dispatcher(kernelConfig());
    REQUIRE(InstallNativeDrawDispatcher(dispatcher));
    const Installed installed;
    ringStubsValidatedDevice.store(graphics);
    ringStubsActive.store(true);

    // Writes the root's bytes and a KPCR whose stack reach is clear of the objects, as in the game.
    const auto prepare = [&](const BenchRoot& root, PPCContext& ctx)
    {
        for (const auto& span : root.spans)
            std::memcpy(base + span.address, span.bytes->data(), span.bytes->size());
        const auto sp = root.submission.stack;
        rex::memory::store_and_swap<std::uint32_t>(base + pcr + 0x70, sp + 0x2000);
        rex::memory::store_and_swap<std::uint32_t>(base + pcr + 0x74, sp - 0x10000);
        ctx              = {};
        ctx.r1.u64       = sp;
        ctx.r13.u64      = pcr;
        ctx.lr           = root.submission.caller;
        const auto& args = root.submission.arguments;
        ctx.r3.u64       = args[0];
        ctx.r4.u64       = args[1];
        ctx.r5.u64       = args[2];
        ctx.r6.u64       = args[3];
        ctx.r7.u64       = args[4];
        ctx.r8.u64       = args[5];
        ctx.r9.u64       = args[6];
        ctx.r10.u64      = args[7];
    };
    // FNV-1a over the bytes of the root's spans.
    const auto digest = [&](const BenchRoot& root)
    {
        std::uint64_t hash = 0xCBF29CE484222325ULL;
        for (const auto& span : root.spans)
            for (std::size_t i = 0; i < span.bytes->size(); ++i)
                hash = (hash ^ base[span.address + i]) * 0x100000001B3ULL;
        return hash;
    };
    const auto pass = [&](bool hosts)
    {
        SetNativeDrawPageProofHosts(hosts);
        (void)TakeNativeDrawPageProofCounts();
        BenchPass     result;
        std::uint64_t dirtyRoots = 0;
        for (const auto& root : roots)
        {
            PPCContext ctx;
            prepare(root, ctx);
            bool   consumed = false;
            double ns       = 0;
            {
                const NativeDrawScope scope(NativeDrawHook::IndexedBuffer, ctx, base);
                const auto            start = std::chrono::steady_clock::now();
                consumed                    = ConsumeIndexedBuffer(scope, ctx, false);
                ns                          = nsSince(start);
            }
            result.allNs += ns;
            (root.dirty ? result.dirtyNs : result.cleanNs) += ns;
            dirtyRoots += root.dirty;
            result.consumed.push_back(consumed);
            result.digests.push_back(digest(root));
        }
        result.counts = TakeNativeDrawPageProofCounts();
        result.allNs /= double(roots.size());
        result.dirtyNs /= double(std::max<std::uint64_t>(dirtyRoots, 1));
        result.cleanNs /= double(std::max<std::uint64_t>(roots.size() - dirtyRoots, 1));
        return result;
    };

    (void)pass(false);
    (void)pass(true);
    std::vector<double> ns[2][3];
    BenchPass           last[2];
    bool                same = true;
    for (std::size_t i = 0; i < passes; ++i)
        for (const bool hosts : { (i & 1) != 0, (i & 1) == 0 })
        {
            last[hosts] = pass(hosts);
            ns[hosts][0].push_back(last[hosts].allNs);
            ns[hosts][1].push_back(last[hosts].dirtyNs);
            ns[hosts][2].push_back(last[hosts].cleanNs);
            if (i || !hosts)
            {
                const auto& a = last[0];
                const auto& b = last[1];
                if (!a.consumed.empty() && !b.consumed.empty())
                    same = same && a.consumed == b.consumed && a.digests == b.digests && a.counts.hits == b.counts.hits && a.counts.queries == b.counts.queries &&
                           a.counts.pinHits == b.counts.pinHits && a.counts.pinProofs == b.counts.pinProofs;
            }
        }

    std::size_t dirtyRoots = 0, consumedRoots = 0;
    for (std::size_t i = 0; i < roots.size(); ++i)
    {
        dirtyRoots += roots[i].dirty;
        consumedRoots += last[0].consumed[i];
    }
    std::cout << std::format("BENCH page_proof_hosts roots={} dirty={} consumed={} pairs={} page_hits={} page_queries={} pin_hits={}\n", roots.size(), dirtyRoots, consumedRoots, passes, last[0].counts.hits, last[0].counts.queries, last[0].counts.pinHits);
    const char* names[] = { "all", "dirty", "clean" };
    for (std::size_t k = 0; k < 3; ++k)
        std::cout << std::format("BENCH {} ns_per_root off_median={:.1f} on_median={:.1f} drop={:.1f} off_min={:.1f} on_min={:.1f}\n", names[k], median(ns[0][k]), median(ns[1][k]), median(ns[0][k]) - median(ns[1][k]), *std::ranges::min_element(ns[0][k]), *std::ranges::min_element(ns[1][k]));
    for (std::size_t i = 0; i < passes; ++i)
        std::cout << std::format("BENCH pair {} all off={:.1f} on={:.1f} drop={:.1f}\n", i, ns[0][0][i], ns[1][0][i], ns[0][0][i] - ns[1][0][i]);
    UNSCOPED_INFO("every root consumes or refuses alike, leaves the same guest bytes and asks the same proofs in both modes");
    REQUIRE((same && last[1].consumed == last[0].consumed && last[1].digests == last[0].digests && last[1].counts.hits == last[0].counts.hits &&
             last[1].counts.queries == last[0].counts.queries && last[1].counts.pinHits == last[0].counts.pinHits));
}

#endif
