#include "gpu/offline/guest_shader_generator.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>

using namespace rerevved::offline;

namespace
{

void matchCopied(const std::vector<CompileCapture>& captures, CreateCapture& create)
{
    MatchCreateToCompiles(captures, CopiedCompiles(captures), create);
}

void put32(std::vector<uint8_t>& out, size_t offset, uint32_t value)
{
    out[offset]     = static_cast<uint8_t>(value >> 24);
    out[offset + 1] = static_cast<uint8_t>(value >> 16);
    out[offset + 2] = static_cast<uint8_t>(value >> 8);
    out[offset + 3] = static_cast<uint8_t>(value);
}

// A pixel container: nine header words, stage metadata at 0x24 naming the
// microcode bytes at physical offset 0, virtual size 0x60, bytes 00, 01, ...
// The extractor accepts microcode only in whole 12-byte instruction slots.
std::vector<uint8_t> container(uint32_t headerWord7, uint32_t microcodeBytes = 24)
{
    std::vector<uint8_t> data(0x60 + microcodeBytes, 0);
    put32(data, 0, 0x102A1100);
    put32(data, 4, 0x60);
    put32(data, 8, microcodeBytes);
    put32(data, 24, 0x24);
    put32(data, 28, headerWord7);
    put32(data, 0x24 + 4, microcodeBytes);
    for (uint32_t index = 0; index < microcodeBytes; ++index)
    {
        data[0x60 + index] = static_cast<uint8_t>(index);
    }
    return data;
}

CompileCapture capture(uint32_t index, const char* phase, const char* stage)
{
    CompileCapture value;
    value.index           = index;
    value.phase           = phase;
    value.family          = "other";
    value.caller          = 0x82302434;
    value.entry           = "main";
    value.profile         = "vs_1_1";
    value.stage           = stage;
    value.hlsl            = "synthetic-source";
    value.hlslLength      = static_cast<uint32_t>(value.hlsl.size());
    value.hlslStatus      = CopyStatus::kOk;
    value.containerStatus = CopyStatus::kEmpty;
    return value;
}

} // namespace

TEST_CASE("guest_shader_generator", "[ctest][guest-shader-generator][timeout-60]")
{
    SECTION("manifest order and content do not depend on input order")
    {
        ManifestInput forward;
        forward.mode = "direct";
        forward.captures.push_back(capture(0, "boot", "vs"));
        forward.captures.push_back(capture(1, "generation", "ps"));
        forward.captures.push_back(capture(2, "generation", "vs"));
        DescriptorRow first;
        first.index = 0;
        first.name  = "a";
        DescriptorRow second;
        second.index        = 1;
        second.name         = "b";
        forward.descriptors = { first, second };

        ManifestInput shuffled = forward;
        std::reverse(shuffled.captures.begin(), shuffled.captures.end());
        std::reverse(shuffled.descriptors.begin(), shuffled.descriptors.end());

        const std::string text = SerializeManifest(forward);
        CHECK(text == SerializeManifest(shuffled));
        CHECK(text == SerializeManifest(forward));

        const size_t at0 = text.find("\"index\":0,\"phase\":\"boot\"");
        const size_t at1 = text.find("\"index\":1,\"phase\":\"generation\"");
        const size_t at2 = text.find("\"index\":2,\"phase\":\"generation\"");
        REQUIRE(at0 != std::string::npos);
        REQUIRE(at1 != std::string::npos);
        REQUIRE(at2 != std::string::npos);
        CHECK(at0 < at1);
        CHECK(at1 < at2);
        CHECK(text.find("\"caller\":\"0x82302434\"") != std::string::npos);
        CHECK(text.find("capture/0000-boot-vs.hlsl") != std::string::npos);
        CHECK(text.find(":\\") == std::string::npos);
        CHECK(text.find('\r') == std::string::npos);
    }

    SECTION("container, microcode and word digests are separate")
    {
        const ContainerDigests base = SummarizeContainer(container(0));
        REQUIRE(base.layoutOk);
        CHECK(base.stage == "ps");
        CHECK(base.microcodeOffset == 0x60);
        CHECK(base.microcodeSize == 24);
        CHECK(base.containerSha256 == "9fdf625e122a2904734e37971402eb80918fd53897a52bfcc3d8b3e1df9fe116");
        CHECK(base.microcodeSha256 == "1d64add2a6388367c9bc2d1f1b384b069a6ef382cdaaa89771dd103e28613a25");
        CHECK(base.microcodeWordSha256 == "3208d2e94135edcb9fc4a81ab9fb1c25a97c6989ceea4fd1065378b285c75206");

        // A header-only change moves the container digest and nothing else.
        const ContainerDigests changed = SummarizeContainer(container(1));
        REQUIRE(changed.layoutOk);
        CHECK(changed.containerSha256 == "4c89ccb6736f11053e760a28c85dd120b3740536a6936887fe55f92028629c96");
        CHECK(changed.microcodeSha256 == base.microcodeSha256);
        CHECK(changed.microcodeWordSha256 == base.microcodeWordSha256);
        CHECK(base.microcodeSha256 != base.microcodeWordSha256);
    }

    SECTION("containers the extractor rejects are refused with its reasons")
    {
        CHECK(SummarizeContainer(std::vector<uint8_t>(8, 0)).reason == "header_truncated");
        CHECK(SummarizeContainer(std::vector<uint8_t>(0x78, 0)).reason == "bad_flags");
        std::vector<uint8_t> shortData = container(0);
        shortData.resize(0x68);
        CHECK(SummarizeContainer(shortData).reason == "extent_exceeds_source");
        std::vector<uint8_t> tooBig = container(0);
        put32(tooBig, 0x24 + 4, 36);
        CHECK(SummarizeContainer(tooBig).reason == "microcode_extent");

        // 16 bytes are a whole number of words but not of 12-byte slots:
        // extract-native-shaders.py decode_instructions rejects the microcode.
        const ContainerDigests sixteen = SummarizeContainer(container(0, 16));
        CHECK_FALSE(sixteen.layoutOk);
        CHECK(sixteen.reason == "microcode_extent");
        CHECK(sixteen.microcodeWordSha256.empty());
        CHECK(SummarizeContainer(container(0, 12)).layoutOk);
        CHECK(SummarizeContainer(container(0, 36)).layoutOk);
        CHECK_FALSE(SummarizeContainer(container(0, 0)).layoutOk);
    }

    SECTION("the manifest records the entry, overlap, reuse and uncaptured stages")
    {
        ManifestInput input;
        input.mode          = "direct";
        CompileCapture file = capture(0, "generation", "vs");
        file.entryFunction  = CompileEntryName(CompileEntry::kFile);
        file.sourcePath     = "synthetic/path";
        file.hlsl.clear();
        file.hlslLength         = 0;
        file.hlslStatus         = CopyStatus::kEmpty;
        file.incompleteReason   = "source_not_captured";
        CompileCapture other    = capture(1, "background", "ps");
        other.overlapDescriptor = 0;
        input.lateEntries       = 2;
        input.captures          = { file, other };
        DescriptorRow row;
        row.index = 0;
        row.name  = "a";
        PassRow pass;
        pass.vsStage.returned      = true;
        pass.vsStage.captures      = { 0 };
        pass.psStage.returned      = true;
        pass.psStage.reusedCapture = 0;
        pass.psStage.reuseBasis    = "container_sha256";
        pass.gsStage.returned      = true;
        pass.gsStage.uncaptured    = true;
        row.captures               = { 0 };
        row.passes                 = { pass };
        input.descriptors          = { row };
        const std::string text     = SerializeManifest(input);
        CHECK(text.find("\"entry_function\":\"8257EDC8\"") != std::string::npos);
        CHECK(text.find("\"entry_function\":\"8257EE38\"") == std::string::npos);
        CHECK(text.find("\"source_path\":\"synthetic/path\"") != std::string::npos);
        CHECK(text.find("\"overlap_descriptor\":0") != std::string::npos);
        CHECK(text.find("\"incomplete\":2") != std::string::npos);
        CHECK(text.find("\"incomplete_reasons\":{\"in_flight\":1,\"source_not_captured\":1}") != std::string::npos);
        CHECK(text.find("\"late\":2") != std::string::npos);
        CHECK(text.find("\"overlapped\":1") != std::string::npos);
        CHECK(text.find("\"uncaptured_stages\":1") != std::string::npos);
        CHECK(text.find("\"reused_capture\":0,\"reused_captures\":[],\"reuse_source_ambiguous\":false,\"reuse_basis\":\"container_sha256\"") != std::string::npos);
        CHECK(text.find("\"uncaptured\":true") != std::string::npos);
    }

    SECTION("a cached stage matches on its container digest, never on microcode words alone")
    {
        const auto finished = [](uint32_t index, const std::vector<uint8_t>& bytes)
        {
            CompileCapture value  = capture(index, "boot", "ps");
            value.profile         = "ps_1_1";
            value.containerStatus = CopyStatus::kOk;
            value.container       = bytes;
            value.complete        = true;
            return value;
        };
        // Same microcode words, different header word 7: distinct containers.
        const ContainerDigests variantOne = SummarizeContainer(container(1));
        const ContainerDigests variantTwo = SummarizeContainer(container(2));
        const ContainerDigests variantNew = SummarizeContainer(container(3));
        REQUIRE(variantOne.microcodeWordSha256 == variantTwo.microcodeWordSha256);
        REQUIRE(variantOne.containerSha256 != variantTwo.containerSha256);

        const std::vector<CompileCapture> both{ finished(0, container(1)), finished(1, container(2)) };
        const ReuseMatch                  exact = FindReuse(both, variantTwo);
        CHECK(exact.capture == 1);
        CHECK(exact.basis == "container_sha256");

        const ReuseMatch ambiguous = FindReuse(both, variantNew);
        CHECK(ambiguous.capture == -1);
        CHECK(ambiguous.basis == "ambiguous_microcode_words");

        const std::vector<CompileCapture> single{ finished(0, container(1)) };
        const ReuseMatch                  wordsOnly = FindReuse(single, variantNew);
        CHECK(wordsOnly.capture == -1);
        CHECK(wordsOnly.basis == "microcode_words_only");

        // The lowest of identical containers wins; an unfinished capture never
        // matches.
        CompileCapture running = finished(0, container(3));
        running.complete       = false;
        const std::vector<CompileCapture> repeated{ running, finished(2, container(3)), finished(3, container(3)) };
        CHECK(FindReuse(repeated, variantNew).capture == 2);
        // Identical containers from different sources: exact, every index listed,
        // source ambiguous. The same source twice is not ambiguous.
        CompileCapture sourceA = finished(2, container(3));
        CompileCapture sourceB = finished(3, container(3));
        sourceB.hlsl           = "other-synthetic-source";
        const ReuseMatch same  = FindReuse({ finished(2, container(3)), finished(3, container(3)) }, variantNew);
        CHECK_FALSE(same.sourceAmbiguous);
        const ReuseMatch differ = FindReuse({ sourceA, sourceB }, variantNew);
        CHECK(differ.basis == "container_sha256");
        CHECK(differ.sourceAmbiguous);
        CHECK(differ.captures == std::vector<uint32_t>{ 2, 3 });
        CHECK(differ.capture == 2);
        CHECK(FindReuse({ running }, variantNew).basis == "no_earlier_capture");
    }

    SECTION("a stage's own compile must hold the object's whole container")
    {
        const auto finished = [](uint32_t index, const std::vector<uint8_t>& bytes)
        {
            CompileCapture value  = capture(index, "boot", "ps");
            value.containerStatus = CopyStatus::kOk;
            value.container       = bytes;
            value.complete        = true;
            return value;
        };
        const std::vector<CompileCapture> compiles{ finished(0, container(1)), finished(1, container(2)) };
        const ContainerDigests            same  = SummarizeContainer(container(2));
        const ContainerDigests            other = SummarizeContainer(container(3));
        REQUIRE(same.microcodeWordSha256 == other.microcodeWordSha256);
        CHECK(MatchOwnCompiles(compiles, { 0, 1 }, same, "pixel").empty());
        const std::string refused = MatchOwnCompiles(compiles, { 0, 1 }, other, "pixel");
        CHECK_FALSE(refused.empty());
        CHECK(refused.find("container differs") != std::string::npos);
        CHECK(refused != MatchOwnCompiles(compiles, { 0, 1 }, SummarizeContainer(container(1, 36)), "pixel"));
        CHECK_FALSE(MatchOwnCompiles(compiles, { 0 }, same, "pixel").empty());
    }

    SECTION("a create's container is sized from its own header")
    {
        const std::vector<uint8_t> bytes  = container(0);
        int                        calls  = 0;
        const ReadFn               reader = [&](uint32_t address, uint32_t size, std::vector<uint8_t>& out)
        {
            ++calls;
            if (address < 0x1000 || address - 0x1000 + size > bytes.size())
            {
                return false;
            }
            out.assign(bytes.begin() + (address - 0x1000), bytes.begin() + (address - 0x1000) + size);
            return true;
        };
        std::vector<uint8_t> out;
        uint64_t             length = 0;
        CHECK(CopyContainerAtPointer(0x1000, 1 << 20, reader, out, length) == CopyStatus::kOk);
        CHECK(length == bytes.size());
        CHECK(out == bytes);
        CHECK(calls == 2);

        // An over-limit extent is refused after the header read alone.
        calls = 0;
        CHECK(CopyContainerAtPointer(0x1000, bytes.size() - 1, reader, out, length) == CopyStatus::kOverLimit);
        CHECK(length == bytes.size());
        CHECK(out.empty());
        CHECK(calls == 1);

        // Two header sizes that overflow 32 bits are not truncated.
        std::vector<uint8_t> huge(12, 0);
        put32(huge, 4, 0xFFFFFFFF);
        put32(huge, 8, 0xFFFFFFFF);
        const ReadFn hugeReader = [&](uint32_t, uint32_t size, std::vector<uint8_t>& bytesOut)
        {
            bytesOut.assign(huge.begin(), huge.begin() + size);
            return true;
        };
        CHECK(CopyContainerAtPointer(0x1000, ~size_t{ 0 }, hugeReader, out, length) == CopyStatus::kOverLimit);
        CHECK(length == 0x1FFFFFFFEull);

        const std::vector<uint8_t> zero(12, 0);
        const ReadFn               zeroReader = [&](uint32_t, uint32_t size, std::vector<uint8_t>& bytesOut)
        {
            bytesOut.assign(zero.begin(), zero.begin() + size);
            return true;
        };
        CHECK(CopyContainerAtPointer(0x1000, 1 << 20, zeroReader, out, length) == CopyStatus::kEmpty);
        CHECK(length == 0);
        CHECK(CopyContainerAtPointer(0x10, 1 << 20, reader, out, length) == CopyStatus::kUnreadable);
        CHECK(length == 0);

        // A readable header whose body lies past the mapping.
        const ReadFn headerOnly = [&](uint32_t address, uint32_t size, std::vector<uint8_t>& bytesOut)
        {
            if (size != 12)
            {
                return false;
            }
            bytesOut.assign(bytes.begin() + address - 0x1000, bytes.begin() + address - 0x1000 + size);
            return true;
        };
        CHECK(CopyContainerAtPointer(0x1000, 1 << 20, headerOnly, out, length) == CopyStatus::kUnreadable);
        CHECK(length == bytes.size());
        CHECK(out.empty());
    }

    SECTION("a create matches an earlier compile by container digest")
    {
        const auto compiled = [](uint32_t index, const std::vector<uint8_t>& bytes, const char* source)
        {
            CompileCapture value  = capture(index, "run", "ps");
            value.containerStatus = CopyStatus::kOk;
            value.container       = bytes;
            value.hlsl            = source;
            value.complete        = true;
            return value;
        };
        const auto created = [](const std::vector<uint8_t>& bytes)
        {
            CreateCapture value;
            value.stage     = "ps";
            value.status    = CopyStatus::kOk;
            value.length    = bytes.size();
            value.container = bytes;
            return value;
        };
        std::vector<CompileCapture> compiles{ compiled(0, container(1), "a"), compiled(1, container(2), "a"), compiled(2, container(1), "b") };

        CreateCapture exact = created(container(1));
        matchCopied(compiles, exact);
        CHECK(exact.compileMatch.basis == "container_sha256");
        CHECK(exact.compileMatch.capture == 0);
        CHECK(exact.compileMatch.captures == std::vector<uint32_t>{ 0, 2 });
        CHECK(exact.compileMatch.sourceAmbiguous);
        CHECK_FALSE(CreateNeedsFile(exact));

        // Same microcode words under a header no compile produced.
        CreateCapture words = created(container(3));
        matchCopied(compiles, words);
        CHECK(words.compileMatch.basis == "ambiguous_microcode_words");
        CHECK(words.compileMatch.capture == -1);
        CHECK(CreateNeedsFile(words));

        CreateCapture other = created(container(3, 36));
        matchCopied(compiles, other);
        CHECK(other.compileMatch.basis == "no_earlier_capture");
        matchCopied({ compiles[0] }, words);
        CHECK(words.compileMatch.basis == "microcode_words_only");

        // A compile still running has no container yet, and a file compile that
        // has one still matches.
        CompileCapture running = capture(3, "run", "ps");
        CompileCapture file    = compiled(4, container(5), "");
        file.incompleteReason  = "source_not_captured";
        file.complete          = false;
        CreateCapture third    = created(container(5));
        matchCopied({ running, file }, third);
        CHECK(third.compileMatch.capture == 4);
        CHECK(third.compileMatch.captures == std::vector<uint32_t>{ 4 });
        CHECK_FALSE(third.compileMatch.sourceAmbiguous);

        // A container the layout check rejects is still compared byte for byte.
        std::vector<uint8_t> broken = container(0);
        put32(broken, 0, 0x12345678);
        CreateCapture bad = created(broken);
        matchCopied({ compiled(7, broken, "x") }, bad);
        CHECK(bad.compileMatch.basis == "container_sha256");
        CHECK(bad.compileMatch.capture == 7);

        CreateCapture unread;
        unread.status = CopyStatus::kUnreadable;
        matchCopied(compiles, unread);
        CHECK(unread.compileMatch.basis == "not_copied");
        CHECK_FALSE(CreateNeedsFile(unread));
    }

    SECTION("run mode lists creates in index order and direct mode does not")
    {
        CreateCapture first;
        first.index          = 0;
        first.phase          = "boot";
        first.stage          = "vs";
        first.entryFunction  = CreateFunctionName(CreateStage::kVertex);
        first.caller         = 0x82001234;
        first.thread         = 7;
        first.pointer        = 0x82100040;
        first.pointerInImage = true;
        first.imageOffset    = 0x100040;
        first.status         = CopyStatus::kOk;
        first.container      = container(1);
        first.length         = first.container.size();
        matchCopied({}, first);
        CreateCapture second;
        second.index         = 1;
        second.phase         = "run";
        second.stage         = "ps";
        second.entryFunction = CreateFunctionName(CreateStage::kPixel);
        second.status        = CopyStatus::kUnreadable;
        second.length        = 99;
        matchCopied({}, second);

        ManifestInput input;
        input.mode = "run";
        input.captures.push_back(capture(0, "boot", "vs"));
        input.captures.push_back(capture(1, "run", "ps"));
        input.creates          = { second, first };
        const std::string text = SerializeManifest(input);
        CHECK(text == SerializeManifest(input));
        CHECK(text.find("\"mode\":\"run\"") != std::string::npos);
        CHECK(text.find("\"background\":0,\"run\":1,\"failed_compiles\"") != std::string::npos);
        const size_t at0 = text.find("{\"index\":0,\"phase\":\"boot\",\"entry_function\":\"826945E8\",\"stage\":\"vs\",\"caller\":\"0x82001234\",\"thread\":7,\"pointer\":\"0x82100040\",\"pointer_in_image\":true,\"image_offset\":1048640,");
        const size_t at1 = text.find("{\"index\":1,\"phase\":\"run\",\"entry_function\":\"826944D8\",\"stage\":\"ps\"");
        REQUIRE(at0 != std::string::npos);
        REQUIRE(at1 != std::string::npos);
        CHECK(text.find("\"creates\":[") < at0);
        CHECK(at0 < at1);
        CHECK(text.find("\"file\":\"create/0000-vs.container.bin\"") != std::string::npos);
        CHECK(text.find("\"compile_match\":{\"basis\":\"no_earlier_capture\",\"capture\":-1,\"captures\":[],\"source_ambiguous\":false}") != std::string::npos);
        CHECK(text.find("\"container\":{\"status\":\"unreadable\",\"length\":99,\"file\":\"\"}") != std::string::npos);
        CHECK(text.find("\"compile_match\":{\"basis\":\"not_copied\"") != std::string::npos);

        // A create that equals a compile names that capture and writes no file.
        CompileCapture compile  = capture(0, "boot", "vs");
        compile.containerStatus = CopyStatus::kOk;
        compile.container       = container(1);
        compile.complete        = true;
        CreateCapture same      = first;
        matchCopied({ compile }, same);
        input.creates             = { same };
        const std::string matched = SerializeManifest(input);
        CHECK(matched.find("\"file\":\"create/") == std::string::npos);
        CHECK(matched.find("\"compile_match\":{\"basis\":\"container_sha256\",\"capture\":0,\"captures\":[0],") != std::string::npos);

        input.mode               = "direct";
        const std::string direct = SerializeManifest(input);
        CHECK(direct.find("creates") == std::string::npos);
        CHECK(direct.find("\"run\":") == std::string::npos);
        CHECK(direct.ends_with("\n]}\n"));
    }

    SECTION("a create reserves its index and phase before its record exists")
    {
        CHECK(std::string(EntryPhase(false, false)) == "boot");
        CHECK(std::string(EntryPhase(false, true)) == "background");
        CHECK(std::string(EntryPhase(true, false)) == "run");

        CreateLedger ledger;
        const auto   first = AdmitCreate(ledger, false, EntryPhase(false, false));
        // A slower create keeps the index it reserved while a later one finishes.
        const auto second = AdmitCreate(ledger, false, EntryPhase(true, false));
        REQUIRE(first.has_value());
        REQUIRE(second.has_value());
        CHECK(*first == 0);
        CHECK(*second == 1);
        CHECK(ledger.creates[0].phase == "boot");
        CHECK(ledger.creates[1].phase == "run");
        CHECK_FALSE(ledger.creates[0].complete);
        ledger.creates[*second].complete = true;
        ledger.creates[*first].complete  = true;
        CHECK(ledger.creates[0].index == 0);

        // Sealed: counted as late and given no index.
        CHECK_FALSE(AdmitCreate(ledger, true, "run").has_value());
        CHECK(ledger.late == 1);
        CHECK(ledger.creates.size() == 2);

        // An unfinished create is listed, marked incomplete.
        ManifestInput input;
        input.mode                 = "run";
        ledger.creates[1].complete = false;
        input.creates              = ledger.creates;
        const std::string text     = SerializeManifest(input);
        CHECK(text.find("\"complete\":true}") != std::string::npos);
        CHECK(text.find("\"complete\":false}") != std::string::npos);
    }

    SECTION("a create is matched only against compiles that had finished on entry")
    {
        CompileCapture early  = capture(0, "boot", "ps");
        early.containerStatus = CopyStatus::kOk;
        early.container       = container(1);
        early.complete        = true;
        CompileCapture later  = capture(1, "run", "ps");
        later.container       = container(2);

        std::vector<CompileCapture> compiles{ early, later };
        const std::vector<uint32_t> visible = CopiedCompiles(compiles);
        CHECK(visible == std::vector<uint32_t>{ 0 });

        // The second compile finishes after the create entered.
        compiles[1].containerStatus = CopyStatus::kOk;
        compiles[1].complete        = true;
        CHECK(CopiedCompiles(compiles) == std::vector<uint32_t>{ 0, 1 });

        CreateCapture create;
        create.status    = CopyStatus::kOk;
        create.container = container(2);
        MatchCreateToCompiles(compiles, visible, create);
        CHECK(create.compileMatch.basis == "microcode_words_only");
        CHECK(create.compileMatch.capture == -1);
        MatchCreateToCompiles(compiles, CopiedCompiles(compiles), create);
        CHECK(create.compileMatch.basis == "container_sha256");
        CHECK(create.compileMatch.capture == 1);
    }

    SECTION("a create is complete only when copied and filed")
    {
        CHECK(CreateIsComplete(CopyStatus::kOk, true));
        CHECK_FALSE(CreateIsComplete(CopyStatus::kOk, false));
        CHECK_FALSE(CreateIsComplete(CopyStatus::kUnreadable, true));
        CHECK_FALSE(CreateIsComplete(CopyStatus::kOverLimit, true));
        CHECK_FALSE(CreateIsComplete(CopyStatus::kEmpty, true));
    }

    SECTION("the run point is part of the snapshot")
    {
        const RunSnapshot before = SnapshotRun();
        CHECK_FALSE(before.pointReached);
        CHECK(before.pointCompiles == 0);
        const uint32_t    compiles = BeginRun();
        const RunSnapshot after    = SnapshotRun();
        CHECK(after.pointReached);
        CHECK(after.pointCompiles == compiles);
        CHECK(after.captures.size() == compiles);
    }

    SECTION("a run outcome follows the recorded event times")
    {
        // Resumed in time and still running at the deadline.
        CHECK(DecideRun({ 4000, 115000, -1 }).code == kRunCompleted);
        CHECK(DecideRun({ 4000, 115000, -1 }).message == "completed");
        // The guest exited before the deadline, whichever waiter noticed first.
        CHECK(DecideRun({ 4000, 115000, 60000 }).code == kRunEarlyExit);
        // An exit after the deadline does not make the run early.
        CHECK(DecideRun({ 4000, 115000, 115001 }).code == kRunCompleted);
        CHECK(DecideRun({ 4000, 115000, 115000 }).code == kRunCompleted);
        // Never resumed, or resumed at or after the deadline: the watchdog result.
        CHECK(DecideRun({ -1, 115000, -1 }).code == kRunTimeout);
        CHECK(DecideRun({ 115000, 115000, -1 }).code == kRunTimeout);
        CHECK(DecideRun({ 120000, 115000, 130000 }).code == kRunTimeout);
        CHECK(DecideRun({ -1, -1, -1 }).code == kRunTimeout);
        // Found already terminated at the deadline: a late waiter's recorded
        // time, or none, cannot make it complete.
        CHECK(DecideRun({ 4000, 115000, -1, true }).code == kRunEarlyExit);
        CHECK(DecideRun({ 4000, 115000, 115020, true }).code == kRunEarlyExit);
        CHECK(DecideRun({ 4000, 115000, -1, false }).code == kRunCompleted);
    }

    SECTION("a manifest or summary that was not written fails the run")
    {
        CHECK(RunExitCode(kRunCompleted, true, true) == kRunCompleted);
        CHECK(RunExitCode(kRunEarlyExit, true, true) == kRunEarlyExit);
        CHECK(RunExitCode(kRunCompleted, false, true) == kRunFailed);
        CHECK(RunExitCode(kRunCompleted, true, false) == kRunFailed);
        CHECK(RunExitCode(kRunEarlyExit, false, true) == kRunFailed);
        CHECK(RunExitCode(kRunEarlyExit, true, false) == kRunFailed);
    }

    SECTION("a direct manifest is the plain one")
    {
        ManifestInput input;
        input.mode        = "direct";
        input.captures    = Captures();
        input.descriptors = Descriptors();
        input.lateEntries = LateEntries();
        CHECK(ManifestText(GenerationMode::kDirect) == SerializeManifest(input));
        CHECK(ManifestText(GenerationMode::kDirect).find("\"creates\"") == std::string::npos);
    }

    SECTION("sealing with nothing in flight returns at once")
    {
        CHECK(SealCaptures(std::chrono::milliseconds(0)));
    }

    SECTION("buffer copy is bounded before the reader runs")
    {
        int                  calls = 0;
        std::vector<uint8_t> out;
        const ReadFn         reader = [&](uint32_t, uint32_t size, std::vector<uint8_t>& bytes)
        {
            ++calls;
            bytes.assign(size, 7);
            return true;
        };
        CHECK(CopyBuffer(0, 0x1000, 64, reader, out) == CopyStatus::kEmpty);
        CHECK(CopyBuffer(65, 0x1000, 64, reader, out) == CopyStatus::kOverLimit);
        CHECK(calls == 0);
        CHECK(CopyBuffer(64, 0x1000, 64, reader, out) == CopyStatus::kOk);
        CHECK(calls == 1);
        CHECK(out.size() == 64);
        const ReadFn unreadable = [](uint32_t, uint32_t, std::vector<uint8_t>&)
        {
            return false;
        };
        CHECK(CopyBuffer(4, 0x1000, 64, unreadable, out) == CopyStatus::kUnreadable);
        CHECK(out.empty());
    }
}
