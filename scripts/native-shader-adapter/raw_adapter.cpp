#include "pch.h"
#include "shader_recompiler.h"
#include <fstream>
#include <algorithm>
#include <cstdio>
#include <iostream>
#include <random>
#include <stdexcept>

static std::vector<uint8_t> read(const char* path, size_t maximum)
{
    auto size = std::filesystem::file_size(path);
    if (size > maximum) throw std::runtime_error("raw adapter input exceeds byte bound");
    std::vector<uint8_t> bytes(size);
    std::ifstream file(path, std::ios::binary);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), bytes.size()))
        throw std::runtime_error("raw adapter input could not be read");
    return bytes;
}

static void writeFresh(const char* path, const std::string& text)
{
    if (std::filesystem::exists(path)) throw std::runtime_error("raw adapter output must be fresh");
    std::ofstream output(path, std::ios::binary);
    output << text;
    output.close();
    if (!output) throw std::runtime_error("raw adapter output could not be written");
}

// Outputs are staged beside their targets and renamed once both are written;
// a failure removes whatever was published.
static std::string normalized(const char* path)
{
    std::string text = std::filesystem::absolute(path).lexically_normal().generic_string();
    for (char& c : text) c = char(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

static void publishPair(const char* firstPath, const std::string& first, const char* secondPath, const std::string& second)
{
    if (normalized(firstPath) == normalized(secondPath)) throw std::runtime_error("raw adapter outputs must be distinct");
    if (std::filesystem::exists(firstPath) || std::filesystem::exists(secondPath))
        throw std::runtime_error("raw adapter output must be fresh");
    // Staging files are created exclusively under unpredictable names, so an
    // existing file is never opened, and cleanup removes only what this run made.
    std::vector<std::string> created;
    std::random_device entropy;
    const auto stageFile = [&](const char* target, const std::string& text)
    {
        for (int attempt = 0; attempt < 16; ++attempt)
        {
            const std::string path = fmt::format("{}.stage-{:08x}{:08x}", target, entropy(), entropy());
            FILE* file = std::fopen(path.c_str(), "wbx");
            if (!file) continue;
            created.push_back(path);
            const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
            if (std::fclose(file) != 0 || !written) throw std::runtime_error("raw adapter output could not be written");
            return path;
        }
        throw std::runtime_error("raw adapter output could not be staged");
    };
    std::string publishedPath;
    try
    {
        const std::string firstStage = stageFile(firstPath, first);
        const std::string secondStage = stageFile(secondPath, second);
        std::filesystem::rename(firstStage, firstPath);
        created.erase(std::remove(created.begin(), created.end(), firstStage), created.end());
        publishedPath = firstPath;
        std::filesystem::rename(secondStage, secondPath);
        created.erase(std::remove(created.begin(), created.end(), secondStage), created.end());
    }
    catch (...)
    {
        std::error_code ignored;
        for (const std::string& path : created) std::filesystem::remove(path, ignored);
        if (!publishedPath.empty()) std::filesystem::remove(publishedPath, ignored);
        throw;
    }
}

namespace
{

constexpr uint64_t kHeaderBytes = 36;
constexpr size_t kMaxName = 4096;
constexpr size_t kMaxListWords = 4096;
constexpr uint32_t kMaxTypeDepth = 8;
// Float constants are one unified file: vertex c0..c255, then pixel c0..c255.
constexpr uint32_t kPixelFirstRegister = 256;
constexpr uint64_t kUnifiedDwords = 2048;

[[noreturn]] void reject(const std::string& reason)
{
    throw std::runtime_error("container: " + reason);
}

// Every read of container bytes goes through an extent, so no offset taken
// from the container is dereferenced before it is checked against its region.
struct Extent
{
    const std::vector<uint8_t>& bytes;
    uint64_t limit;

    uint32_t u32(uint64_t offset, const char* what) const
    {
        if (offset > limit || limit - offset < 4) reject(what);
        const uint8_t* p = bytes.data() + offset;
        return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
    }
    uint32_t u16(uint64_t offset, const char* what) const
    {
        if (offset > limit || limit - offset < 2) reject(what);
        const uint8_t* p = bytes.data() + offset;
        return uint32_t(p[0]) << 8 | p[1];
    }
    std::vector<uint32_t> run(uint64_t offset, uint64_t count, const char* what) const
    {
        if (offset > limit || count > (limit - offset) / 4) reject(what);
        std::vector<uint32_t> values(count);
        for (uint64_t i = 0; i < count; ++i) values[i] = u32(offset + i * 4, what);
        return values;
    }
    std::string cString(uint64_t offset, const char* what) const
    {
        if (offset >= limit) reject(what);
        std::string text;
        for (uint64_t i = offset; i < limit && text.size() <= kMaxName; ++i)
        {
            if (!bytes[i]) return text;
            text += char(bytes[i]);
        }
        reject(what);
    }
};

struct TypeRecord
{
    uint32_t parameterClass, parameterType, rows, columns, elements;
};

struct Constant
{
    std::string name;
    uint32_t registerSet, registerIndex, registerCount;
    TypeRecord type;
    bool hasDefault;
};

struct FloatDefinition
{
    uint32_t registerIndex, dwords, physicalOffset;
    std::vector<uint32_t> values;
};

struct IntDefinition
{
    uint32_t registerIndex;
    std::vector<uint32_t> values;
    uint32_t extraWord;
};

struct Definitions
{
    std::vector<uint32_t> header;
    std::vector<FloatDefinition> floats;
    std::vector<IntDefinition> ints;
    std::vector<uint32_t> trailing;
};

struct Parsed
{
    bool pixel = false;
    std::vector<uint32_t> header;
    uint64_t virtualSize = 0, physicalSize = 0;
    bool hasConstants = false;
    std::vector<Constant> constants;
    bool hasDefinitions = false;
    Definitions definitions;
    std::vector<uint32_t> stageHeader;
    uint32_t microcodeOffset = 0, microcodeBytes = 0;
    std::vector<uint32_t> words;
    std::vector<uint32_t> interpolators;
    std::vector<uint32_t> fieldWords; // vertex shader words before its elements
    std::vector<uint32_t> vertexElements;
    std::vector<std::vector<uint32_t>> linkageLists;
    uint32_t outputs = 0;
};

TypeRecord parseType(const Extent& table, uint64_t offset, uint32_t depth)
{
    if (depth > kMaxTypeDepth || offset < 28 || offset > table.limit || table.limit - offset < 16)
        reject("constant type extent");
    TypeRecord type{ table.u16(offset, "constant type"), table.u16(offset + 2, "constant type"),
        table.u16(offset + 4, "constant type"), table.u16(offset + 6, "constant type"),
        table.u16(offset + 8, "constant type") };
    const uint32_t members = table.u16(offset + 10, "constant type");
    const uint32_t info = table.u32(offset + 12, "constant type");
    if (members)
    {
        if (info < 28 || uint64_t(info) + uint64_t(members) * 8 > table.limit)
            reject("constant member extent");
        for (uint32_t i = 0; i < members; ++i)
        {
            table.cString(table.u32(info + uint64_t(i) * 8, "constant member"), "constant member name");
            parseType(table, table.u32(info + uint64_t(i) * 8 + 4, "constant member"), depth + 1);
        }
    }
    return type;
}

void parseConstantTable(const std::vector<uint8_t>& bytes, uint64_t offset, uint64_t virtualSize, Parsed& parsed)
{
    const Extent region{ bytes, virtualSize };
    if (offset < kHeaderBytes || offset + 4 > virtualSize) reject("constant table offset");
    const uint64_t size = region.u32(offset, "constant table offset");
    const uint64_t base = offset + 4;
    if (size < 28 || base + size > virtualSize) reject("constant table extent");
    // Table offsets are relative to the table after its four-byte wrapper, so
    // a copy cut at the table end keeps every nested offset inside it.
    const std::vector<uint8_t> tableBytes(bytes.begin() + base, bytes.begin() + base + size);
    const Extent local{ tableBytes, size };
    const uint32_t count = local.u32(12, "constant table header");
    const uint32_t infoOffset = local.u32(16, "constant table header");
    if (count > size / 20 || uint64_t(infoOffset) + uint64_t(count) * 20 > size) reject("constant info extent");
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint64_t record = uint64_t(infoOffset) + uint64_t(i) * 20;
        Constant constant{};
        constant.name = local.cString(local.u32(record, "constant name"), "constant name extent");
        constant.registerSet = local.u16(record + 4, "constant record");
        constant.registerIndex = local.u16(record + 6, "constant record");
        constant.registerCount = local.u16(record + 8, "constant record");
        if (constant.registerSet > 3) reject("constant register set");
        constant.type = parseType(local, local.u32(record + 12, "constant record"), 0);
        const uint32_t defaultOffset = local.u32(record + 16, "constant record");
        if (defaultOffset)
        {
            const uint64_t unit = constant.registerSet == 0 ? 4 : constant.registerSet == 3 ? 0 : 16;
            const uint64_t length = unit * constant.registerCount;
            if (defaultOffset + length > size || (!length && defaultOffset >= size)) reject("constant default extent");
            constant.hasDefault = true;
        }
        parsed.constants.push_back(constant);
    }
    parsed.hasConstants = true;
}

void parseDefinitions(const std::vector<uint8_t>& bytes, uint64_t offset, uint64_t virtualSize, uint64_t physicalSize, Parsed& parsed)
{
    const Extent region{ bytes, virtualSize };
    if (offset < kHeaderBytes || offset + 20 > virtualSize) reject("definition table offset");
    Definitions& definitions = parsed.definitions;
    definitions.header = region.run(offset, 5, "definition table offset");
    const uint64_t size = definitions.header[4];
    if (size % 4 || offset + 20 + size > virtualSize) reject("definition table extent");
    const auto table = region.run(offset + 20, size / 4, "definition table extent");
    const Extent physical{ bytes, virtualSize + physicalSize };
    size_t position = 0;
    for (;;)
    {
        if (position >= table.size()) reject("definition floats are unterminated");
        const uint32_t head = table[position];
        if (head == 0) { ++position; break; }
        if (position + 2 > table.size()) reject("definition float extent");
        FloatDefinition item{ head >> 16, head & 0xFFFF, table[position + 1], {} };
        // The guest literal loader stops at a zero count and keeps each record
        // inside its own stage's half of the unified float constant file.
        if (!item.dwords) reject("definition float record has no dwords");
        const uint64_t firstDword = uint64_t(item.registerIndex) * 4;
        if (parsed.pixel ? item.registerIndex < kPixelFirstRegister || firstDword + item.dwords > kUnifiedDwords
                         : firstDword + item.dwords > kPixelFirstRegister * 4)
            reject("definition float register is outside its stage");
        if (item.physicalOffset % 4 || uint64_t(item.physicalOffset) + uint64_t(item.dwords) * 4 > physicalSize)
            reject("definition float physical extent");
        item.values = physical.run(virtualSize + item.physicalOffset, item.dwords, "definition float physical extent");
        definitions.floats.push_back(std::move(item));
        position += 2;
    }
    for (;;)
    {
        if (position >= table.size()) reject("definition ints are unterminated");
        const uint32_t head = table[position];
        if (head == 0) { ++position; break; }
        const uint32_t count = head & 0xFFFF;
        // Each record carries one word after its values.
        if (position + 2 + size_t(count) > table.size()) reject("definition int extent");
        IntDefinition item{ head >> 16, { table.begin() + position + 1, table.begin() + position + 1 + count },
            table[position + 1 + count] };
        definitions.ints.push_back(std::move(item));
        position += 2 + size_t(count);
    }
    definitions.trailing.assign(table.begin() + position, table.end());
    parsed.hasDefinitions = true;
}

// Control flow is two 48-bit instructions per three words, ahead of the first
// exec clause. A call or loop must land on a real instruction; a jump may
// land one past the last. The walker does not re-check either.
void validateControlFlow(const std::vector<uint32_t>& words)
{
    const uint64_t slots = words.size() / 3;
    uint64_t boundary = slots;
    std::vector<std::pair<uint32_t, uint32_t>> targets;
    for (uint64_t pair = 0; pair < boundary; ++pair)
    {
        const uint64_t w0 = words[pair * 3], w1 = words[pair * 3 + 1], w2 = words[pair * 3 + 2];
        const uint64_t instructions[2] = { w0 | (w1 & 0xFFFF) << 32, (w1 >> 16) | w2 << 16 };
        for (const uint64_t cf : instructions)
        {
            const uint32_t opcode = uint32_t(cf >> 44);
            if (opcode == 7 || opcode == 8 || opcode == 9 || opcode == 11)
                targets.emplace_back(opcode, uint32_t(cf & 0x1FFF));
            if (opcode != 1 && opcode != 2 && opcode != 3 && opcode != 4 && opcode != 5 && opcode != 6 &&
                opcode != 13 && opcode != 14)
                continue;
            const uint64_t address = cf & 4095, count = (cf >> 12) & 7;
            if (address <= pair || address + count > slots) reject("exec clause extent");
            boundary = std::min(boundary, address);
        }
    }
    for (const auto& [opcode, target] : targets)
        if (target > boundary * 2 - (opcode == 11 ? 0 : 1)) reject("control-flow target");
}

Parsed parseContainer(const std::vector<uint8_t>& bytes)
{
    Parsed parsed;
    if (bytes.size() < kHeaderBytes) reject("header is truncated");
    const Extent whole{ bytes, bytes.size() };
    parsed.header = whole.run(0, 9, "header is truncated");
    if (parsed.header[0] != 0x102A1101 && parsed.header[0] != 0x102A1100) reject("flags are not a shader container");
    parsed.pixel = parsed.header[0] == 0x102A1100;
    parsed.virtualSize = parsed.header[1];
    parsed.physicalSize = parsed.header[2];
    if (parsed.virtualSize < kHeaderBytes) reject("virtual size is below the header");
    // The file is exactly the container: no neighbouring magic bounds it.
    if (parsed.virtualSize + parsed.physicalSize != bytes.size()) reject("extent does not equal the file");
    const uint64_t virtualSize = parsed.virtualSize, physicalSize = parsed.physicalSize;
    if (parsed.header[4]) parseConstantTable(bytes, parsed.header[4], virtualSize, parsed);
    if (parsed.header[5]) parseDefinitions(bytes, parsed.header[5], virtualSize, physicalSize, parsed);

    const Extent region{ bytes, virtualSize };
    const uint64_t stageOffset = parsed.header[6];
    const uint64_t minimum = parsed.pixel ? 8 : 9;
    if (stageOffset < kHeaderBytes || stageOffset + minimum * 4 > virtualSize) reject("stage metadata extent");
    const uint64_t available = (virtualSize - stageOffset) / 4;
    parsed.stageHeader = region.run(stageOffset, minimum, "stage metadata extent");
    const auto& meta = parsed.stageHeader;
    parsed.microcodeOffset = meta[0];
    parsed.microcodeBytes = meta[1];
    if (meta[0] % 4 || meta[1] % 12 || !meta[1]) reject("microcode alignment");
    if (uint64_t(meta[0]) + meta[1] > physicalSize) reject("microcode extent");
    const Extent physical{ bytes, virtualSize + physicalSize };
    parsed.words = physical.run(virtualSize + meta[0], meta[1] / 4, "microcode extent");
    validateControlFlow(parsed.words);
    const uint64_t slots = meta[1] / 12;
    const uint64_t interpolatorCount = (meta[5] >> 5) & 0x1F;
    auto run = [&](uint64_t first, uint64_t length, const char* what)
    {
        if (first > available || length > available - first) reject(what);
        return region.run(stageOffset + first * 4, length, what);
    };
    if (parsed.pixel)
    {
        parsed.outputs = meta[7];
        parsed.interpolators = run(8, interpolatorCount, "interpolator extent");
        return parsed;
    }
    const uint64_t skipped = meta[6], elements = meta[7];
    parsed.fieldWords = run(9, skipped, "fetch record extent");
    parsed.vertexElements = run(9 + skipped, elements, "fetch record extent");
    const uint64_t base = 9 + skipped + elements;
    parsed.interpolators = run(base, interpolatorCount, "interpolator extent");
    for (const uint32_t element : parsed.vertexElements)
        if ((element & 0xFFF) >= slots) reject("vertex element target");
    const uint64_t first = base + interpolatorCount;
    for (const uint32_t record : parsed.interpolators)
    {
        std::vector<uint32_t> list;
        for (size_t step = 0;; ++step)
        {
            if (step == kMaxListWords) reject("linkage list is unterminated");
            const uint64_t index = first + ((record >> 16) & 0xFFF) + step;
            if (index >= available) reject("linkage list is unterminated");
            const uint32_t entry = region.u32(stageOffset + index * 4, "linkage extent");
            if ((entry & 0xFFF) >= slots) reject("linkage target extent");
            list.push_back(entry);
            if (entry & 0x1000) break;
        }
        parsed.linkageLists.push_back(std::move(list));
    }
    return parsed;
}

std::string jsonString(const std::string& text)
{
    std::string out = "\"";
    for (const unsigned char c : text)
    {
        if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
        else if (c < 0x20 || c >= 0x7F) out += fmt::format("\\u{:04x}", unsigned(c));
        else out += char(c);
    }
    return out + "\"";
}

std::string jsonWords(const std::vector<uint32_t>& values)
{
    std::string out = "[";
    for (size_t i = 0; i < values.size(); ++i)
        out += (i ? ", " : "") + std::to_string(values[i]);
    return out + "]";
}

std::string metadataJson(const Parsed& parsed, const ContainerStage& stage)
{
    const char* dimensions[] = { "1d", "2d", "3d", "cube" };
    std::string out = "{\n";
    out += "  \"schema_version\": 1,\n  \"control_abi_version\": 1,\n";
    out += fmt::format("  \"stage\": \"{}\",\n", parsed.pixel ? "ps" : "vs");
    out += fmt::format("  \"container\": {{\"length\": {}, \"header\": {}}},\n",
        parsed.virtualSize + parsed.physicalSize, jsonWords(parsed.header));
    out += fmt::format("  \"microcode\": {{\"physical_offset\": {}, \"bytes\": {}}},\n",
        parsed.microcodeOffset, parsed.microcodeBytes);
    out += fmt::format("  \"stage_header\": {},\n", jsonWords(parsed.stageHeader));
    out += "  \"interpolators\": [";
    for (size_t i = 0; i < parsed.interpolators.size(); ++i)
    {
        const uint32_t w = parsed.interpolators[i];
        out += fmt::format("{}\n    {{\"word\": {}, \"usage_index\": {}, \"usage\": {}, \"register\": {}, \"list_index\": {}}}",
            i ? "," : "", w, w & 0xF, (w >> 4) & 0xF, (w >> 8) & 0xF, (w >> 16) & 0xFFF);
    }
    out += parsed.interpolators.empty() ? "],\n" : "\n  ],\n";
    out += "  \"vertex_elements\": [";
    for (size_t i = 0; i < parsed.vertexElements.size(); ++i)
    {
        const uint32_t w = parsed.vertexElements[i];
        out += fmt::format("{}\n    {{\"word\": {}, \"address\": {}, \"usage\": {}, \"usage_index\": {}}}",
            i ? "," : "", w, w & 0xFFF, (w >> 12) & 0xF, (w >> 16) & 0xF);
    }
    out += parsed.vertexElements.empty() ? "],\n" : "\n  ],\n";
    out += "  \"linkage_lists\": [";
    for (size_t i = 0; i < parsed.linkageLists.size(); ++i)
        out += fmt::format("{}{}", i ? ", " : "", jsonWords(parsed.linkageLists[i]));
    out += "],\n";
    out += "  \"constants\": [";
    for (size_t i = 0; i < parsed.constants.size(); ++i)
    {
        const Constant& c = parsed.constants[i];
        out += fmt::format("{}\n    {{\"name\": {}, \"register_set\": {}, \"register_index\": {}, \"register_count\": {}, "
            "\"type\": [{}, {}, {}, {}, {}], \"has_default\": {}}}",
            i ? "," : "", jsonString(c.name), c.registerSet, c.registerIndex, c.registerCount,
            c.type.parameterClass, c.type.parameterType, c.type.rows, c.type.columns, c.type.elements,
            c.hasDefault ? "true" : "false");
    }
    out += parsed.constants.empty() ? "],\n" : "\n  ],\n";
    if (parsed.hasDefinitions)
    {
        const Definitions& d = parsed.definitions;
        out += fmt::format("  \"literals\": {{\n    \"header\": {},\n    \"float\": [", jsonWords(d.header));
        for (size_t i = 0; i < d.floats.size(); ++i)
        {
            // Dword k lands on stage register stage_register + k / 4, component k % 4.
            const FloatDefinition& f = d.floats[i];
            const uint32_t stageRegister = parsed.pixel ? f.registerIndex - kPixelFirstRegister : f.registerIndex;
            std::string positions;
            for (uint32_t k = 0; k < f.dwords; ++k)
                positions += fmt::format("{}[{}, {}]", k ? ", " : "", stageRegister + k / 4, k % 4);
            out += fmt::format("{}\n      {{\"register\": {}, \"stage_register\": {}, \"dwords\": {}, "
                "\"physical_offset\": {}, \"values\": {}, \"positions\": [{}]}}",
                i ? "," : "", f.registerIndex, stageRegister, f.dwords, f.physicalOffset, jsonWords(f.values), positions);
        }
        out += d.floats.empty() ? "],\n    \"int4\": [" : "\n    ],\n    \"int4\": [";
        for (size_t i = 0; i < d.ints.size(); ++i)
            out += fmt::format("{}\n      {{\"register\": {}, \"values\": {}, \"extra_word\": {}}}",
                i ? "," : "", d.ints[i].registerIndex, jsonWords(d.ints[i].values), d.ints[i].extraWord);
        out += d.ints.empty() ? "],\n" : "\n    ],\n";
        out += fmt::format("    \"trailing_words\": {}\n  }},\n", jsonWords(d.trailing));
    }
    else
        out += "  \"literals\": null,\n";

    out += "  \"textures\": [";
    bool firstTexture = true;
    for (const auto& [slot, dimension] : stage.textureSlots)
    {
        out += fmt::format("{}\n    {{\"slot\": {}, \"dimension\": \"{}\"}}", firstTexture ? "" : ",", slot, dimensions[dimension]);
        firstTexture = false;
    }
    out += stage.textureSlots.empty() ? "],\n" : "\n  ],\n";
    out += "  \"register_lod\": {\"zero_descriptor_bias_slots\": [";
    bool first = true;
    for (const uint32_t slot : stage.zeroBiasSlots)
    {
        out += fmt::format("{}{}", first ? "" : ", ", slot);
        first = false;
    }
    out += fmt::format("], \"effective_ps_c0_x_bits\": {}}},\n", stage.cubeChain ? "1069547520" : "null");
    if (parsed.pixel)
    {
        std::string targets;
        for (uint32_t i = 0; i < 4; ++i)
            if (stage.colorExports & (1u << i))
                targets += fmt::format("{}{}", targets.empty() ? "" : ", ", i);
        out += fmt::format("  \"outputs\": {{\"metadata_mask\": {}, \"color_targets\": [{}], \"depth\": {}, "
            "\"metadata_depth\": {}, \"alpha_test_applicable\": {}, \"supported_alpha_functions\": [4, 6]}},\n",
            parsed.outputs, targets, stage.depthExport ? "true" : "false",
            (parsed.outputs & 0x10) ? "true" : "false", (stage.colorExports & 1) ? "true" : "false");
        // The interpolator registers the stage declares: the inputs whose
        // sample mode (center or centroid) is part of the stage's signature.
        std::set<uint32_t> inputs;
        for (const uint32_t w : parsed.interpolators) inputs.insert((w >> 8) & 0xF);
        std::string registers;
        for (const uint32_t input : inputs) registers += fmt::format("{}{}", registers.empty() ? "" : ", ", input);
        out += fmt::format("  \"inputs\": [{}],\n", registers);
    }
    else
    {
        out += fmt::format("  \"vertex_texture_fetch\": {},\n", stage.vertexTextureFetch ? "true" : "false");
        out += "  \"fetch_sites\": [";
        for (size_t i = 0; i < stage.fetchSites.size(); ++i)
        {
            const auto& site = stage.fetchSites[i];
            bool recorded = false;
            for (const uint32_t element : parsed.vertexElements)
                recorded |= (element & 0xFFF) == site.slot;
            out += fmt::format("{}\n    {{\"index\": {}, \"slot\": {}, \"destination_register\": {}, \"has_record\": {}, "
                "\"mini_fetch\": {}, \"predicated\": {}, \"predicate_condition\": {}, \"words\": [{}, {}, {}]}}",
                i ? "," : "", i, site.slot, (site.words[0] >> 12) & 63, recorded ? "true" : "false",
                (site.words[1] >> 30) & 1 ? "true" : "false", (site.words[1] >> 31) & 1 ? "true" : "false",
                (site.words[2] >> 31) & 1, site.words[0], site.words[1], site.words[2]);
        }
        out += stage.fetchSites.empty() ? "],\n" : "\n  ],\n";
        std::string destinations;
        for (const uint32_t destination : stage.fetchDestinations)
            destinations += fmt::format("{}{}", destinations.empty() ? "" : ", ", destination);
        out += fmt::format("  \"fetch_destination_registers\": [{}],\n", destinations);
        out += "  \"export_sites\": [";
        for (size_t i = 0; i < stage.exportSites.size(); ++i)
        {
            const auto& site = stage.exportSites[i];
            out += fmt::format("{}\n    {{\"index\": {}, \"slot\": {}, \"record\": {}, \"original_destination\": {}}}",
                i ? "," : "", i, site.slot, site.record, site.destination);
        }
        out += stage.exportSites.empty() ? "],\n" : "\n  ],\n";
    }
    out += fmt::format("  \"uses_loops\": {}\n}}\n", stage.usesLoops ? "true" : "false");
    return out;
}

int runContainer(char** argv)
{
    const auto bytes = read(argv[2], 4 * 1024 * 1024);
    const auto header = read(argv[4], 1024 * 1024);
    Parsed parsed = parseContainer(bytes);
    if (parsed.words.size() > 16384) reject("microcode exceeds the instruction bound");
    ContainerStage stage;
    for (const auto& list : parsed.linkageLists)
    {
        std::vector<uint32_t> slots;
        for (const uint32_t entry : list) slots.push_back(entry & 0xFFF);
        stage.linkageSlots.push_back(std::move(slots));
    }
    ShaderRecompiler recompiler;
    recompiler.recompileRaw(parsed.words, parsed.pixel,
        std::string_view(reinterpret_cast<const char*>(header.data()), header.size()), nullptr, &stage);
    // Both documents exist before any file does, so a failure here leaves none.
    publishPair(argv[3], recompiler.out, argv[5], metadataJson(parsed, stage));
    std::cout << "container " << (parsed.pixel ? "ps" : "vs") << ": " << parsed.words.size() << " words\n";
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc == 6 && std::string_view(argv[1]) == "--container")
            return runContainer(argv);
        if (argc != 8 || std::string_view(argv[1]) != "--raw" ||
            (std::string_view(argv[2]) != "vs" && std::string_view(argv[2]) != "ps"))
            throw std::runtime_error("usage: adapter --raw vs|ps words.le registers.le output.hlsl common.h hash\n"
                                     "       adapter --container container.bin output.hlsl common.h metadata.json");
        auto bytes = read(argv[3], 65536);
        auto registers = read(argv[4], 0x5003 * 4);
        if (bytes.empty() || bytes.size() % 12 || registers.size() != 0x5003 * 4)
            throw std::runtime_error("raw adapter instruction or register extent is invalid");
        auto header = read(argv[6], 1024 * 1024);
        std::vector<uint32_t> words(bytes.size() / 4);
        for (size_t i = 0; i < words.size(); ++i)
            words[i] = bytes[i * 4] | uint32_t(bytes[i * 4 + 1]) << 8 |
                       uint32_t(bytes[i * 4 + 2]) << 16 | uint32_t(bytes[i * 4 + 3]) << 24;
        std::vector<uint32_t> registerWords(registers.size() / 4);
        for (size_t i = 0; i < registerWords.size(); ++i)
            registerWords[i] = registers[i * 4] | uint32_t(registers[i * 4 + 1]) << 8 |
                               uint32_t(registers[i * 4 + 2]) << 16 | uint32_t(registers[i * 4 + 3]) << 24;
        ShaderRecompiler recompiler;
        recompiler.recompileRaw(words, std::string_view(argv[2]) == "ps",
            std::string_view(reinterpret_cast<const char*>(header.data()), header.size()), &registerWords);
        writeFresh(argv[5], recompiler.out);
        std::cout << "raw " << argv[2] << " " << argv[7] << ": " << words.size() << " words\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
