#include "custom_civilization_lobby.h"
#include "gfx_movie_rows.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using Bytes = std::vector<uint8_t>;
using rerevved::gfx_movie_rows::Movie;

constexpr uint16_t kTagEnd          = 0;
constexpr uint16_t kTagShowFrame    = 1;
constexpr uint16_t kTagPlace2       = 26;
constexpr uint16_t kTagPlace3       = 70;
constexpr uint16_t kTagDefineSprite = 39;
constexpr uint16_t kTagFrameLabel   = 43;
constexpr uint16_t kTagRemove2      = 28;
constexpr uint16_t kTagImage        = 1001;

struct Bits
{
    Bytes  bytes;
    size_t count = 0;

    void Put(unsigned width, uint32_t value)
    {
        for (unsigned i = width; i > 0; --i, ++count)
        {
            if (count % 8 == 0)
            {
                bytes.push_back(0);
            }
            bytes.back() |= static_cast<uint8_t>(((value >> (i - 1)) & 1) << (7 - count % 8));
        }
    }
};

void put16(Bytes& out, uint16_t value)
{
    out.push_back(static_cast<uint8_t>(value));
    out.push_back(static_cast<uint8_t>(value >> 8));
}

void put32(Bytes& out, uint32_t value)
{
    put16(out, static_cast<uint16_t>(value));
    put16(out, static_cast<uint16_t>(value >> 16));
}

Bytes tag(uint16_t code, const Bytes& body)
{
    Bytes out;
    if (body.size() < 63)
    {
        put16(out, static_cast<uint16_t>((code << 6) | body.size()));
    }
    else
    {
        put16(out, static_cast<uint16_t>((code << 6) | 63));
        put32(out, static_cast<uint32_t>(body.size()));
    }
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

Bytes place(uint16_t         depth,
            uint16_t         character,
            int32_t          x,
            int32_t          y,
            std::string_view name,
            bool             withTransform = true,
            uint16_t         clipDepth     = 0)
{
    Bytes body{ static_cast<uint8_t>((withTransform ? 0x2e : 0x26) | (clipDepth != 0 ? 0x40 : 0)) };
    put16(body, depth);
    put16(body, character);
    Bits matrix;
    matrix.Put(1, 0);
    matrix.Put(1, 0);
    matrix.Put(5, 16);
    matrix.Put(16, static_cast<uint32_t>(x) & 0xffff);
    matrix.Put(16, static_cast<uint32_t>(y) & 0xffff);
    body.insert(body.end(), matrix.bytes.begin(), matrix.bytes.end());
    Bits transform;
    transform.Put(1, 0);
    transform.Put(1, 1);
    transform.Put(4, 10);
    for (int i = 0; i < 4; ++i)
    {
        transform.Put(10, i == 3 ? 0 : 256);
    }
    if (withTransform)
    {
        body.insert(body.end(), transform.bytes.begin(), transform.bytes.end());
    }
    body.insert(body.end(), name.begin(), name.end());
    body.push_back(0);
    if (clipDepth != 0)
    {
        put16(body, clipDepth);
    }
    return tag(kTagPlace2, body);
}

Bytes movie(const std::vector<Bytes>& tags)
{
    Bytes out{ 'G', 'F', 'X', 8, 0, 0, 0, 0 };
    Bits  rect;
    rect.Put(5, 16);
    rect.Put(16, 0);
    rect.Put(16, 25600);
    rect.Put(16, 0);
    rect.Put(16, 14400);
    out.insert(out.end(), rect.bytes.begin(), rect.bytes.end());
    put16(out, 0x1e00);
    put16(out, 1);
    for (const Bytes& part : tags)
    {
        out.insert(out.end(), part.begin(), part.end());
    }
    const Bytes end = tag(kTagEnd, {});
    out.insert(out.end(), end.begin(), end.end());
    const size_t size = out.size();
    out[4]            = static_cast<uint8_t>(size);
    out[5]            = static_cast<uint8_t>(size >> 8);
    out[6]            = static_cast<uint8_t>(size >> 16);
    out[7]            = static_cast<uint8_t>(size >> 24);
    return out;
}

struct ParsedTag
{
    uint16_t code = 0;
    Bytes    body;
    Bytes    raw;
};

std::vector<ParsedTag> walk(const Bytes& data, size_t begin, size_t end)
{
    std::vector<ParsedTag> tags;
    size_t                 at = begin;
    while (at < end)
    {
        const uint16_t header = static_cast<uint16_t>(data[at] | (data[at + 1] << 8));
        size_t         size   = header & 63;
        size_t         body   = at + 2;
        if (size == 63)
        {
            size = data[body] | (data[body + 1] << 8) | (data[body + 2] << 16) |
                   (static_cast<size_t>(data[body + 3]) << 24);
            body += 4;
        }
        ParsedTag parsed;
        parsed.code = static_cast<uint16_t>(header >> 6);
        parsed.body.assign(data.begin() + static_cast<ptrdiff_t>(body),
                           data.begin() + static_cast<ptrdiff_t>(body + size));
        parsed.raw.assign(data.begin() + static_cast<ptrdiff_t>(at),
                          data.begin() + static_cast<ptrdiff_t>(body + size));
        tags.push_back(parsed);
        at = body + size;
    }
    return tags;
}

std::vector<ParsedTag> topLevel(const Bytes& data)
{
    const size_t rectBytes = (5 + 4 * static_cast<size_t>(data[8] >> 3) + 7) / 8;
    return walk(data, 8 + rectBytes + 4, data.size());
}

struct Placed
{
    uint16_t    depth     = 0;
    uint16_t    character = 0;
    bool        scaled    = false;
    int32_t     scale     = 0;
    int32_t     scaleY    = 0;
    uint16_t    clipDepth = 0;
    int32_t     x         = 0;
    int32_t     y         = 0;
    std::string name;
};

uint32_t readBits(const Bytes& data, size_t& bit, unsigned width)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i, ++bit)
    {
        value = (value << 1) | ((data[bit >> 3] >> (7 - (bit & 7))) & 1);
    }
    return value;
}

int32_t readSigned(const Bytes& data, size_t& bit, unsigned width)
{
    if (width == 0)
    {
        return 0;
    }
    uint32_t value = readBits(data, bit, width);
    if ((value >> (width - 1)) & 1)
    {
        value |= ~uint32_t{ 0 } << width;
    }
    return static_cast<int32_t>(value);
}

Placed decodePlace(const Bytes& body)
{
    Placed placed;
    placed.depth     = static_cast<uint16_t>(body[1] | (body[2] << 8));
    placed.character = static_cast<uint16_t>(body[3] | (body[4] << 8));
    size_t bit       = 5 * 8;
    placed.scaled    = readBits(body, bit, 1) != 0;
    if (placed.scaled)
    {
        const unsigned width = readBits(body, bit, 5);
        placed.scale         = readSigned(body, bit, width);
        placed.scaleY        = readSigned(body, bit, width);
    }
    readBits(body, bit, 1);
    const unsigned width = readBits(body, bit, 5);
    placed.x             = readSigned(body, bit, width);
    placed.y             = readSigned(body, bit, width);

    const size_t transformStart = (bit + 7) / 8;
    size_t       transformBytes = 0;
    if ((body[0] & 0x08) != 0)
    {
        bit            = transformStart * 8 + 2;
        transformBytes = (6 + size_t{ readBits(body, bit, 4) } * 4 + 7) / 8;
    }
    size_t end = body.size();
    if ((body[0] & 0x40) != 0)
    {
        placed.clipDepth = static_cast<uint16_t>(body[end - 2] | (body[end - 1] << 8));
        end -= 2;
    }
    if ((body[0] & 0x20) != 0)
    {
        placed.name.assign(body.begin() + static_cast<ptrdiff_t>(transformStart + transformBytes),
                           body.begin() + static_cast<ptrdiff_t>(end - 1));
    }
    return placed;
}

std::vector<Placed> places(const std::vector<ParsedTag>& tags)
{
    std::vector<Placed> out;
    for (const ParsedTag& parsed : tags)
    {
        if (parsed.code == kTagPlace2)
        {
            out.push_back(decodePlace(parsed.body));
        }
    }
    return out;
}

Bytes label(std::string_view text)
{
    Bytes body(text.begin(), text.end());
    body.push_back(0);
    return tag(kTagFrameLabel, body);
}

Bytes sprite(uint16_t id, uint16_t frames, const std::vector<Bytes>& children)
{
    Bytes body;
    put16(body, id);
    put16(body, frames);
    for (const Bytes& child : children)
    {
        body.insert(body.end(), child.begin(), child.end());
    }
    const Bytes end = tag(kTagEnd, {});
    body.insert(body.end(), end.begin(), end.end());
    return tag(kTagDefineSprite, body);
}

Bytes image(uint16_t id, std::string_view name)
{
    Bytes body;
    put16(body, id);
    put16(body, 14);
    put16(body, 64);
    put16(body, 64);
    const std::string file = std::string(name) + ".dds";
    for (std::string_view text : { name, std::string_view(file) })
    {
        body.push_back(static_cast<uint8_t>(text.size()));
        body.insert(body.end(), text.begin(), text.end());
    }
    return tag(kTagImage, body);
}

Bytes badgePlace(uint16_t character)
{
    Bytes body{ 0x16 };
    put16(body, 1);
    put16(body, character);
    body.insert(body.end(), { 0x00, 0x00, 0x00 });
    return tag(kTagPlace2, body);
}

// Images 22 and 23 (Ribbon4, Ribbon5), shape 223 filled with 23, sprite 224, clip 225 with
// place_1..place_5. Variant 1 also labels place_6; variant 2 names image 23 Ribbon9.
std::vector<Bytes> badgeTags(int variant = 0)
{
    const Bytes        shape = tag(2, { 0xdf, 0x00, 0x00, 0x01, 0x41, 0x17, 0x00, 0x00, 0x00, 0x00 });
    std::vector<Bytes> frames;
    for (int place = 1; place <= 4; ++place)
    {
        frames.push_back(label("place_" + std::to_string(place)));
        frames.push_back(tag(kTagShowFrame, {}));
    }
    frames.push_back(tag(kTagRemove2, { 0x01, 0x00 }));
    frames.push_back(label("place_5"));
    frames.push_back(badgePlace(224));
    frames.push_back(tag(kTagShowFrame, {}));
    frames.push_back(tag(kTagShowFrame, {}));
    if (variant == 1)
    {
        frames.push_back(label("place_6"));
        frames.push_back(tag(kTagShowFrame, {}));
    }
    return { image(22, "Ribbon4"),
             image(23, variant == 2 ? "Ribbon9" : "Ribbon5"),
             shape,
             sprite(224, 1, { badgePlace(223), tag(kTagShowFrame, {}) }),
             sprite(225, variant == 1 ? 7 : 6, frames) };
}

// extraRow: 0 none, 1 an existing port5 in the row form, 2 one without a colour transform.
// maskEnd, when set, adds a mask at depth 150 that hides depths up to maskEnd.
Bytes winLoseMovie(int32_t                   port3Y           = 9586,
                   int                       extraRow         = 0,
                   bool                      frameBeforePort4 = false,
                   uint16_t                  maskEnd          = 0,
                   bool                      endFrame         = true,
                   const std::vector<Bytes>& badges           = {})
{
    std::vector<Bytes> tags = badges;
    if (maskEnd != 0)
    {
        tags.push_back(place(150, 300, 0, 0, "mask", true, maskEnd));
    }
    tags.push_back(place(1, 182, 21369, 13155, "buttonHelp"));
    tags.push_back(place(17, 236, 6607, 8119, "port2"));
    tags.push_back(place(46, 236, 6607, 6652, "port1"));
    tags.push_back(place(75, 236, 6607, port3Y, "port3"));
    if (frameBeforePort4)
    {
        tags.push_back(tag(kTagShowFrame, {}));
    }
    tags.push_back(place(104, 236, 6607, 11053, "port4"));
    if (extraRow != 0)
    {
        tags.push_back(place(120, 236, 6607, 12520, "port5", extraRow == 1));
    }
    tags.push_back(place(133, 248, 12800, 4559, "theTopBar"));
    tags.push_back(place(163, 266, 8686, 1818, "port0"));
    if (endFrame)
    {
        tags.push_back(tag(kTagShowFrame, {}));
    }
    return movie(tags);
}

// maskEnd, when set, adds a mask at depth 3 that hides depths up to maskEnd.
Bytes histographMovie(int32_t  row3Y           = 2794,
                      bool     plainRow7       = false,
                      bool     frameBeforeRow6 = false,
                      uint16_t maskEnd         = 0,
                      bool     endFrame        = true)
{
    std::vector<Bytes> children;
    if (maskEnd != 0)
    {
        children.push_back(place(3, 300, 0, 0, "mask", true, maskEnd));
    }
    const int32_t ys[] = { 0, 1397, row3Y, 4191, 5588, 6985 };
    for (int i = 0; i < 6; ++i)
    {
        if (i == 5 && frameBeforeRow6)
        {
            children.push_back(tag(kTagShowFrame, {}));
        }
        children.push_back(place(static_cast<uint16_t>(1 + 5 * i),
                                 194,
                                 -1423,
                                 ys[i],
                                 "playerInfo" + std::to_string(i + 1)));
    }
    if (plainRow7)
    {
        children.push_back(place(31, 194, -1423, 8382, "playerInfo7", false));
    }
    if (endFrame)
    {
        children.push_back(tag(kTagShowFrame, {}));
    }
    children.push_back(tag(kTagEnd, {}));
    Bytes spriteBody{ 195, 0, 1, 0 };
    for (const Bytes& child : children)
    {
        spriteBody.insert(spriteBody.end(), child.begin(), child.end());
    }
    return movie({ tag(kTagDefineSprite, spriteBody),
                   place(70, 195, 6177, 2663, "playerInfoPanel"),
                   tag(kTagShowFrame, {}) });
}

Bytes constantPool(std::string_view text)
{
    Bytes action{ 0x88, 0, 0, 1, 0 };
    action.insert(action.end(), text.begin(), text.end());
    action.push_back(0);
    action[1] = static_cast<uint8_t>(action.size() - 3);
    return action;
}

// Push constant 0 and the integer `value`, then DefineLocal.
Bytes defineNumOptions(uint8_t value)
{
    return { 0x96, 7, 0, 8, 0, 7, value, 0, 0, 0, 0x3c };
}

// Root script that defines numOptions as `value`. Variant 1 gives the root 5 and puts the
// retail push in a function body (3: DefineFunction2); variant 2 replaces the pool before the
// push; variant 4 puts a truncated DefineFunction2 before it.
Bytes numOptionsScript(uint8_t value, int variant = 0)
{
    Bytes body = constantPool("numOptions");
    if (variant == 1 || variant == 3)
    {
        const Bytes inner = defineNumOptions(4);
        const Bytes root  = defineNumOptions(5);
        const auto  size  = static_cast<uint8_t>(inner.size());
        // Variant 3 is a DefineFunction2 with one register parameter.
        const Bytes action = variant == 1 ? Bytes{ 0x9b, 6, 0, 'f', 0, 0, 0, size, 0 }
                                          : Bytes{ 0x8e, 12, 0, 'f', 0, 1, 0, 4, 0, 0, 1, 'a', 0, size, 0 };
        body.insert(body.end(), root.begin(), root.end());
        body.insert(body.end(), action.begin(), action.end());
        body.insert(body.end(), inner.begin(), inner.end());
    }
    else
    {
        if (variant == 4)
        {
            // A DefineFunction2 cut off after two bytes.
            body.insert(body.end(), { 0x8e, 2, 0, 0, 0 });
        }
        if (variant == 2)
        {
            const Bytes other = constantPool("other");
            body.insert(body.end(), other.begin(), other.end());
        }
        const Bytes push = defineNumOptions(value);
        body.insert(body.end(), push.begin(), push.end());
    }
    body.push_back(0);
    return tag(12, body);
}

// Shape definition whose bounds are xmin, xmax, ymin, ymax in twips.
Bytes shapeDefinition(uint16_t id, const int32_t (&bounds)[4])
{
    Bytes body;
    put16(body, id);
    Bits rect;
    rect.Put(5, 16);
    for (const int32_t value : bounds)
    {
        rect.Put(16, static_cast<uint32_t>(value) & 0xffff);
    }
    body.insert(body.end(), rect.bytes.begin(), rect.bytes.end());
    body.insert(body.end(), { 0, 0, 0 });
    return tag(2, body);
}

struct StagingOptions
{
    int32_t  infoBar2Y      = 4256;
    uint8_t  numOptions     = 4;
    uint16_t maskClip       = 61;
    uint16_t maskChar       = 193;
    bool     extraAtDepth44 = false;
    bool     extraAtDepth81 = false;
    int32_t  boardsX        = 13113;
    bool     endFrame       = true;
    bool     withScript     = true;
    int      scriptVariant  = 0;
    bool     withShape      = true;
    int32_t  shapeYMax      = 8267;
    uint16_t missingSprite  = 0;
};

// Retail lobby structure: root script, sprite 216 holding the rows, the mask and the root placement.
Bytes stagingMovie(const StagingOptions& options = {})
{
    std::vector<Bytes> children;
    if (options.extraAtDepth81)
    {
        children.push_back(place(81, 300, 0, 0, "extra81"));
    }
    if (options.extraAtDepth44)
    {
        children.push_back(place(44, 300, 0, 0, "extra"));
    }
    const int32_t  clockY[]   = { 3491, 5611, 7702 };
    const int32_t  checkY[]   = { 3457, 5577, 7668 };
    const int32_t  portrait[] = { 2126, 4253, 6380 };
    const int32_t  barY[]     = { 2128, options.infoBar2Y, 6384 };
    const uint16_t clockD[]   = { 62, 68, 74 };
    const uint16_t checkD[]   = { 66, 72, 78 };
    const uint16_t portD[]    = { 55, 57, 59 };
    const uint16_t barD[]     = { 12, 26, 40 };
    for (int i = 2; i >= 0; --i)
    {
        const std::string n = std::to_string(i + 1);
        children.push_back(place(checkD[i], 177, 6775, checkY[i], "theCheckMark" + n));
        children.push_back(place(clockD[i], 184, 6802, clockY[i], "theClock" + n));
    }
    for (int i = 2; i >= 0; --i)
    {
        children.push_back(place(portD[i], 194, -1914, portrait[i], "portraitImage" + std::to_string(i + 1), false));
    }
    children.push_back(tag(kTagPlace2, { 0x46, 54, 0, static_cast<uint8_t>(options.maskChar), 0, 0, static_cast<uint8_t>(options.maskClip), 0 }));
    for (int i = 2; i >= 0; --i)
    {
        children.push_back(place(barD[i], 210, -1862, barY[i], "infoBar" + std::to_string(i + 1)));
    }
    children.push_back(place(1, 215, -1862, 0, "infoBar0"));
    if (options.endFrame)
    {
        children.push_back(tag(kTagShowFrame, {}));
    }
    std::vector<Bytes> top;
    if (options.withScript)
    {
        top.push_back(numOptionsScript(options.numOptions, options.scriptVariant));
    }
    top.push_back(sprite(216, 1, children));
    top.push_back(place(29, 216, options.boardsX, 2257, "theBoards"));
    top.push_back(tag(kTagShowFrame, {}));
    const int32_t bounds[] = { -1818, -189, 42, options.shapeYMax };
    if (options.withShape)
    {
        top.push_back(shapeDefinition(193, bounds));
    }
    for (const uint16_t id : { 215, 210, 194, 184, 177 })
    {
        if (id != options.missingSprite)
        {
            top.push_back(sprite(id, 1, { tag(kTagShowFrame, {}) }));
        }
    }
    return movie(top);
}

struct StagingRow
{
    const char* name;
    uint16_t    character;
    uint16_t    depth;
    int32_t     x;
    int32_t     y;
};

// Rows 4..6 of each column, as pinned values: each continues from row 3 at the
// 2128 twip row pitch.
constexpr StagingRow kStagingAdded[] = {
    { "infoBar4", 210, 44, -1862, 8512 },
    { "infoBar5", 210, 48, -1862, 10640 },
    { "infoBar6", 210, 52, -1862, 12768 },
    { "portraitImage4", 194, 80, -1914, 8508 },
    { "portraitImage5", 194, 82, -1914, 10636 },
    { "portraitImage6", 194, 84, -1914, 12764 },
    { "theClock4", 184, 86, 6802, 9830 },
    { "theClock5", 184, 92, 6802, 11958 },
    { "theClock6", 184, 98, 6802, 14086 },
    { "theCheckMark4", 177, 90, 6775, 9796 },
    { "theCheckMark5", 177, 96, 6775, 11924 },
    { "theCheckMark6", 177, 102, 6775, 14052 },
};

Bytes poolOf(const std::vector<std::string_view>& names)
{
    Bytes action{ 0x88, 0, 0, static_cast<uint8_t>(names.size()), 0 };
    for (const std::string_view name : names)
    {
        action.insert(action.end(), name.begin(), name.end());
        action.push_back(0);
    }
    action[1] = static_cast<uint8_t>(action.size() - 3);
    return action;
}

void append(Bytes& out, const Bytes& more)
{
    out.insert(out.end(), more.begin(), more.end());
}

Bytes pushName(uint8_t index)
{
    return { 0x96, 2, 0, 8, index };
}

// `Push name; GetVariable; Push limit; Less2; Not; If`.
Bytes lessGuard(uint8_t nameIndex, uint8_t limit)
{
    Bytes out = pushName(nameIndex);
    out.push_back(0x1c);
    append(out, { 0x96, 5, 0, 7, limit, 0, 0, 0, 0x48, 0x12, 0x9d, 2, 0, 0, 0 });
    return out;
}

// The same with the limit read as `myArray.length` (register 2, constant `lengthIndex`).
Bytes lengthGuard(uint8_t nameIndex, uint8_t lengthIndex)
{
    Bytes out = pushName(nameIndex);
    out.push_back(0x1c);
    append(out, { 0x96, 4, 0, 4, 2, 8, lengthIndex, 0x4e, 0x48, 0x12, 0x9d, 2, 0, 0, 0 });
    return out;
}

Bytes defineLocalInteger(uint8_t nameIndex, uint8_t value)
{
    return { 0x96, 7, 0, 8, nameIndex, 7, value, 0, 0, 0, 0x3c };
}

Bytes scriptTag(const Bytes& actions)
{
    Bytes body = actions;
    body.push_back(0);
    return tag(12, body);
}

// Every placement is long form, as the retail team clips are.
Bytes longPlace(uint16_t depth, uint16_t character, int32_t x, int32_t y, std::string_view name, uint16_t clipDepth = 0)
{
    const Bytes shortForm = place(depth, character, x, y, name, false, clipDepth);
    Bytes       out;
    put16(out, static_cast<uint16_t>((kTagPlace2 << 6) | 63));
    put32(out, static_cast<uint32_t>(shortForm.size() - 2));
    out.insert(out.end(), shortForm.begin() + 2, shortForm.end());
    return out;
}

struct WhosWinningOptions
{
    int              bars            = 5; // team0.. placed in the path
    uint8_t          guardLimit      = 5; // root `numTeams < n`
    uint8_t          hideLimit       = 5; // root `r < n`
    uint8_t          minHeight       = 12;
    uint8_t          maxHeight       = 20;
    bool             lengthFromArray = false;
    uint8_t          loopLimit       = 5;   // SetLengths `i < n`
    uint16_t         codeSize        = 292; // declared size of SetLengths
    std::string_view lengthName      = "length";
    int32_t          team3Y          = 1877;
    uint16_t         team2Depth      = 34;
    uint16_t         starDepth       = 46;
    uint16_t         extraDepth      = 0; // an unnamed placement at this depth
    bool             extraBeforeStar = false;
    uint16_t         maskClip        = 0; // a clip layer at depth 40 hiding up to this depth
    bool             endFrame        = true;
    bool             withPath        = true;
    bool             withBarSprite   = true;
    bool             withRootScript  = true;
    bool             withMaxHeight   = true;
    bool             twiceHeight     = false; // a second theMinHeightStatic definition
    uint16_t         removeDepth     = 0;     // depth of a RemoveObject (kind 1) or RemoveObject2 (kind 2)
    int              removeKind      = 0;

    static WhosWinningOptions Patched()
    {
        WhosWinningOptions options;
        options.bars            = 7;
        options.guardLimit      = 7;
        options.hideLimit       = 7;
        options.minHeight       = 9;
        options.maxHeight       = 15;
        options.lengthFromArray = true;
        return options;
    }
};

// Retail Who's Winning structure: root script, bar sprite 94 with the height script and
// sprite 121 with the team clips, the star and the SetLengths script.
Bytes whosWinningMovie(const WhosWinningOptions& options = {})
{
    std::vector<Bytes> top;
    if (options.withBarSprite)
    {
        Bytes heights = poolOf({ "theMinHeightStatic", "theMaxHeightStatic" });
        append(heights, defineLocalInteger(0, options.minHeight));
        if (options.withMaxHeight)
        {
            append(heights, defineLocalInteger(1, options.maxHeight));
        }
        if (options.twiceHeight)
        {
            append(heights, defineLocalInteger(0, options.minHeight));
        }
        top.push_back(sprite(94, 1, { scriptTag(heights), tag(kTagShowFrame, {}) }));
    }

    if (options.withPath)
    {
        std::vector<Bytes> children;
        children.push_back(place(5, 83, 0, 0, "portMask", false, 13));
        if (options.maskClip != 0)
        {
            children.push_back(place(40, 300, 0, 0, "clip", false, options.maskClip));
        }
        for (int i = 0; i < options.bars; ++i)
        {
            const uint16_t depth = i == 2 ? options.team2Depth : static_cast<uint16_t>(i < 5 ? 26 + 4 * i : 43 + (i - 5));
            children.push_back(longPlace(depth, 94, 3443, i == 3 ? options.team3Y : 1877, "team" + std::to_string(i)));
        }
        if (options.extraBeforeStar)
        {
            children.push_back(longPlace(47, 300, 0, 0, "extra"));
        }
        children.push_back(longPlace(options.starDepth, 99, 0, 0, "theStar"));
        if (options.extraDepth != 0)
        {
            children.push_back(longPlace(options.extraDepth, 300, 0, 0, "other"));
        }

        Bytes lengths = poolOf({ "SetLengths", "i", options.lengthName });
        append(lengths, pushName(0));
        Bytes function{ 0x8e, 17, 0, 0, 1, 0, 3, 0x29, 0, 2, 'm', 'y', 'A', 'r', 'r', 'a', 'y', 0 };
        put16(function, options.codeSize);
        append(lengths, function);
        Bytes code = options.lengthFromArray ? lengthGuard(1, 2) : lessGuard(1, options.loopLimit);
        code.resize(options.codeSize, 0x17);
        append(lengths, code);
        append(lengths, lessGuard(1, 5));
        children.push_back(scriptTag(lengths));
        if (options.removeKind == 1)
        {
            Bytes body;
            put16(body, 300);
            put16(body, options.removeDepth);
            children.push_back(tag(5, body));
        }
        else if (options.removeKind == 2)
        {
            Bytes body;
            put16(body, options.removeDepth);
            children.push_back(tag(kTagRemove2, body));
        }
        if (options.endFrame)
        {
            children.push_back(tag(kTagShowFrame, {}));
        }
        top.push_back(sprite(121, 1, children));
    }

    if (options.withRootScript)
    {
        Bytes root = poolOf({ "StartBuilding", "r", "numTeams" });
        append(root, lessGuard(2, options.guardLimit));
        append(root, lessGuard(1, options.hideLimit));
        top.push_back(scriptTag(root));
    }
    top.push_back(tag(kTagShowFrame, {}));
    return movie(top);
}

size_t countBytes(const Bytes& haystack, const Bytes& needle)
{
    size_t count = 0;
    for (auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end());
         it != haystack.end();
         it = std::search(it + 1, haystack.end(), needle.begin(), needle.end()))
    {
        ++count;
    }
    return count;
}

const ParsedTag* findSprite(const std::vector<ParsedTag>& tags, uint16_t id)
{
    for (const ParsedTag& parsed : tags)
    {
        if (parsed.code == kTagDefineSprite && (parsed.body[0] | (parsed.body[1] << 8)) == id)
        {
            return &parsed;
        }
    }
    return nullptr;
}

uint16_t placedCharacter(const ParsedTag& placed)
{
    return static_cast<uint16_t>(placed.body[3] | (placed.body[4] << 8));
}

bool refused(Movie kind, const Bytes& source)
{
    const auto result = rerevved::gfx_movie_rows::PatchMovie(kind, source);
    return result.bytes.empty() && !result.reason.empty();
}

} // namespace

TEST_CASE("gfx_movie_rows_find_movie", "[ctest][gfx-movie-rows]")
{
    using rerevved::gfx_movie_rows::FindRowsMovie;
    using rerevved::gfx_movie_rows::RowsMovieName;
    CHECK((FindRowsMovie("gfx_winlosescreenrows.gfx") == Movie::WinLoseScreen));
    CHECK((FindRowsMovie("ui\\sub/GFX_HISTOGRAPHROWS.GFX") == Movie::Histograph));
    CHECK((FindRowsMovie(RowsMovieName(Movie::WinLoseScreen)) == Movie::WinLoseScreen));
    CHECK((FindRowsMovie(RowsMovieName(Movie::Histograph)) == Movie::Histograph));
    CHECK((FindRowsMovie("lobby/gfx_stagingscreenrows.gfx") == Movie::StagingScreen));
    CHECK((FindRowsMovie(RowsMovieName(Movie::StagingScreen)) == Movie::StagingScreen));
    CHECK(RowsMovieName(Movie::StagingScreen) == "GFX_StagingScreenRows.gfx");
    CHECK(!FindRowsMovie("GFX_StagingScreen.gfx"));
    CHECK((FindRowsMovie("ui/gfx_whoswinningrows.gfx") == Movie::WhosWinning));
    CHECK((FindRowsMovie(RowsMovieName(Movie::WhosWinning)) == Movie::WhosWinning));
    CHECK(RowsMovieName(Movie::WhosWinning) == "GFX_WhosWinningRows.gfx");
    CHECK(!FindRowsMovie("GFX_WhosWinning.gfx"));
    CHECK(!FindRowsMovie("GFX_WinLoseScreen.gfx"));
    CHECK(!FindRowsMovie("GFX_Histograph.gfx"));
    CHECK(!FindRowsMovie("ui/"));
}

TEST_CASE("gfx_movie_rows_win_lose_adds_place_rows", "[ctest][gfx-movie-rows]")
{
    const Bytes source = winLoseMovie();
    const auto  result = rerevved::gfx_movie_rows::PatchMovie(Movie::WinLoseScreen, source);
    REQUIRE(!result.bytes.empty());
    CHECK(result.reason.empty());

    const Bytes& patched = result.bytes;
    CHECK((patched[4] | (patched[5] << 8) | (patched[6] << 16)) ==
          static_cast<int>(patched.size()));

    const auto          tags = topLevel(patched);
    const auto          rows = places(tags);
    std::vector<Placed> ports;
    for (const Placed& placed : rows)
    {
        if (placed.name.rfind("port", 0) == 0 && placed.name != "port0")
        {
            ports.push_back(placed);
        }
    }
    REQUIRE(ports.size() == 6);

    const std::string names[] = { "port1", "port2", "port3", "port4", "port5", "port6" };
    for (int i = 0; i < 6; ++i)
    {
        const Placed* row = nullptr;
        for (const Placed& candidate : ports)
        {
            if (candidate.name == names[i])
            {
                row = &candidate;
            }
        }
        REQUIRE(row != nullptr);
        UNSCOPED_INFO(names[i]);
        CHECK(row->character == 236);
        CHECK(row->scaled);
        CHECK(row->scale == 41943);
        CHECK(row->x == 8786);
        CHECK(row->y == 6598 + 980 * i);
    }
    UNSCOPED_INFO("new rows take unused depths");
    for (const Placed& placed : ports)
    {
        if (placed.name == "port5")
        {
            CHECK(placed.depth == 164);
        }
        if (placed.name == "port6")
        {
            CHECK(placed.depth == 165);
        }
    }

    const auto sourceTags = topLevel(source);
    REQUIRE(tags.size() == sourceTags.size() + 2);

    UNSCOPED_INFO("other placements and the frame tags are copied as they were");
    CHECK((tags[0].raw == sourceTags[0].raw));
    CHECK((tags[tags.size() - 2].raw == sourceTags[sourceTags.size() - 2].raw));
}

TEST_CASE("gfx_movie_rows_win_lose_adds_place_badges", "[ctest][gfx-movie-rows]")
{
    const Bytes source = winLoseMovie(9586, 0, false, 0, true, badgeTags());
    const auto  result = rerevved::gfx_movie_rows::PatchMovie(Movie::WinLoseScreen, source);
    REQUIRE(!result.bytes.empty());

    const auto tags = topLevel(result.bytes);
    REQUIRE(tags.size() >= 11);
    UNSCOPED_INFO("each new place gets an image, shape and sprite before the clip");
    const uint16_t ids[] = { 226, 227, 228, 229, 230, 231 };
    for (int place = 0; place < 2; ++place)
    {
        const ParsedTag&  newImage  = tags[4 + 3 * place];
        const ParsedTag&  newShape  = tags[5 + 3 * place];
        const ParsedTag&  newSprite = tags[6 + 3 * place];
        const uint16_t    imageId   = ids[3 * place];
        const uint16_t    shapeId   = ids[3 * place + 1];
        const uint16_t    spriteId  = ids[3 * place + 2];
        const std::string name      = "Ribbon" + std::to_string(6 + place);
        REQUIRE(newImage.code == kTagImage);
        CHECK((newImage.body[0] | (newImage.body[1] << 8)) == imageId);
        CHECK(std::string(newImage.body.begin() + 9, newImage.body.begin() + 9 + newImage.body[8]) == name);
        CHECK(std::string(newImage.body.end() - 11, newImage.body.end()) == name + ".dds");
        REQUIRE(newShape.code == 2);
        CHECK((newShape.body[0] | (newShape.body[1] << 8)) == shapeId);
        CHECK((newShape.body[5] | (newShape.body[6] << 8)) == imageId);
        REQUIRE(newSprite.code == kTagDefineSprite);
        CHECK((newSprite.body[0] | (newSprite.body[1] << 8)) == spriteId);
        CHECK(placedCharacter(walk(newSprite.body, 4, newSprite.body.size())[0]) == shapeId);
    }

    const ParsedTag& clip = tags[10];
    REQUIRE(clip.code == kTagDefineSprite);
    CHECK((clip.body[0] | (clip.body[1] << 8)) == 225);
    CHECK((clip.body[2] | (clip.body[3] << 8)) == 10);
    const auto            inner = walk(clip.body, 4, clip.body.size());
    std::vector<uint16_t> codes;
    for (const ParsedTag& child : inner)
    {
        codes.push_back(child.code);
    }
    const std::vector<uint16_t> added = { kTagRemove2, kTagFrameLabel, kTagPlace2, kTagShowFrame, kTagShowFrame };
    REQUIRE(codes.size() == 13 + 2 * added.size() + 1);
    for (int place = 0; place < 2; ++place)
    {
        UNSCOPED_INFO(place);
        const size_t at = 13 + added.size() * place;
        CHECK(std::vector<uint16_t>(codes.begin() + at, codes.begin() + at + added.size()) == added);
        CHECK(std::string(inner[at + 1].body.begin(), inner[at + 1].body.end() - 1) ==
              "place_" + std::to_string(6 + place));
        CHECK(placedCharacter(inner[at + 2]) == ids[3 * place + 2]);
    }
    CHECK(codes.back() == kTagEnd);
}

TEST_CASE("gfx_movie_rows_histograph_adds_legend_rows", "[ctest][gfx-movie-rows]")
{
    const Bytes source = histographMovie();
    const auto  result = rerevved::gfx_movie_rows::PatchMovie(Movie::Histograph, source);
    REQUIRE(!result.bytes.empty());

    const Bytes& patched = result.bytes;
    CHECK((patched[4] | (patched[5] << 8) | (patched[6] << 16)) ==
          static_cast<int>(patched.size()));

    const auto tags = topLevel(patched);
    REQUIRE(tags.size() == 4);
    REQUIRE(tags[0].code == kTagDefineSprite);
    const Bytes& body  = tags[0].body;
    const auto   inner = walk(body, 4, body.size());
    const auto   rows  = places(inner);
    REQUIRE(rows.size() == 8);
    for (int i = 0; i < 8; ++i)
    {
        UNSCOPED_INFO(i);
        CHECK(rows[i].name == "playerInfo" + std::to_string(i + 1));
        CHECK(rows[i].character == 194);
        CHECK(rows[i].depth == 1 + 5 * i);
        CHECK(!rows[i].scaled);
        CHECK(rows[i].x == -1423);
        CHECK(rows[i].y == 1397 * i);
    }
    UNSCOPED_INFO("the sprite still ends with its frame and End tags");
    CHECK(inner[inner.size() - 2].code == kTagShowFrame);
    CHECK(inner.back().code == kTagEnd);
    UNSCOPED_INFO("the panel placement and frame are copied as they were");
    const auto sourceTags = topLevel(source);
    CHECK((tags[1].raw == sourceTags[1].raw));
    CHECK((tags[2].raw == sourceTags[2].raw));
}

TEST_CASE("gfx_movie_rows_staging_adds_lobby_rows", "[ctest][gfx-movie-rows]")
{
    const Bytes source = stagingMovie();
    const auto  result = rerevved::gfx_movie_rows::PatchMovie(Movie::StagingScreen, source);
    REQUIRE(!result.bytes.empty());
    CHECK(result.reason.empty());

    const Bytes& patched = result.bytes;
    CHECK((patched[4] | (patched[5] << 8) | (patched[6] << 16)) ==
          static_cast<int>(patched.size()));

    const auto tags       = topLevel(patched);
    const auto sourceTags = topLevel(source);
    REQUIRE(tags.size() == 11);

    UNSCOPED_INFO("the initial row count becomes seven");
    CHECK((tags[0].raw == numOptionsScript(7)));

    UNSCOPED_INFO("the list shrinks to 0.57 about its top edge and stays centred on the rows");
    const Placed boards = decodePlace(tags[2].body);
    CHECK(boards.name == "theBoards");
    CHECK(boards.character == 216);
    CHECK(boards.depth == 29);
    CHECK(boards.scaled);
    CHECK(boards.scale == 37356);
    CHECK(boards.scaleY == 37356);
    CHECK(boards.x == 14448);
    CHECK(boards.y == 2257);

    REQUIRE(tags[1].code == kTagDefineSprite);
    const Bytes& body = tags[1].body;
    CHECK((body[0] | (body[1] << 8)) == 216);
    CHECK((body[2] | (body[3] << 8)) == 1);
    const auto inner       = walk(body, 4, body.size());
    const auto sourceInner = walk(sourceTags[1].body, 4, sourceTags[1].body.size());
    REQUIRE(inner.size() == sourceInner.size() + 13);
    CHECK(inner.back().code == kTagEnd);
    CHECK(inner[inner.size() - 2].code == kTagShowFrame);

    for (const StagingRow& row : kStagingAdded)
    {
        UNSCOPED_INFO(row.name);
        const ParsedTag* found = nullptr;
        for (const ParsedTag& child : inner)
        {
            if (child.code == kTagPlace2 && decodePlace(child.body).name == row.name)
            {
                found = &child;
            }
        }
        REQUIRE(found != nullptr);
        const Placed added = decodePlace(found->body);
        CHECK(added.character == row.character);
        CHECK(added.depth == row.depth);
        CHECK(!added.scaled);
        CHECK(added.x == row.x);
        CHECK(added.y == row.y);
        UNSCOPED_INFO("a portrait loader clip keeps its form without a colour transform");
        CHECK(((found->body[0] & 0x08) == 0) == (row.character == 194));
    }

    UNSCOPED_INFO("the retail mask is untouched and a second one is shifted three row pitches");
    std::vector<ParsedTag> masks;
    for (const ParsedTag& child : inner)
    {
        if (child.code == kTagPlace2 && (child.body[0] & 0x40) != 0)
        {
            masks.push_back(child);
        }
    }
    REQUIRE(masks.size() == 2);
    const Placed retail = decodePlace(masks[0].body);
    CHECK(retail.depth == 54);
    CHECK(retail.clipDepth == 61);
    CHECK(!retail.scaled);
    CHECK(retail.x == 0);
    CHECK(retail.y == 0);
    const Placed second = decodePlace(masks[1].body);
    CHECK(second.depth == 79);
    CHECK(second.character == 193);
    CHECK(second.clipDepth == 85);
    CHECK(!second.scaled);
    CHECK(second.x == 0);
    CHECK(second.y == 6384);

    UNSCOPED_INFO("every retail row placement is copied as it was");
    size_t kept = 0;
    for (const ParsedTag& original : sourceInner)
    {
        for (const ParsedTag& child : inner)
        {
            kept += child.raw == original.raw ? 1 : 0;
        }
    }
    CHECK(kept == sourceInner.size());
}

TEST_CASE("gfx_movie_rows_staging_refuses_non_retail_structure", "[ctest][gfx-movie-rows]")
{
    UNSCOPED_INFO("a row off its retail position");
    StagingOptions off;
    off.infoBar2Y = 4257;
    CHECK(refused(Movie::StagingScreen, stagingMovie(off)));

    UNSCOPED_INFO("a row count other than the retail four");
    StagingOptions five;
    five.numOptions = 5;
    CHECK(refused(Movie::StagingScreen, stagingMovie(five)));
    StagingOptions noScript;
    noScript.withScript = false;
    CHECK(refused(Movie::StagingScreen, stagingMovie(noScript)));

    UNSCOPED_INFO("a nested function or a replaced pool is not the root default");
    StagingOptions nested;
    nested.scriptVariant = 1;
    CHECK(refused(Movie::StagingScreen, stagingMovie(nested)));
    StagingOptions nested2;
    nested2.scriptVariant = 3;
    CHECK(refused(Movie::StagingScreen, stagingMovie(nested2)));
    StagingOptions truncated;
    truncated.scriptVariant = 4;
    CHECK(refused(Movie::StagingScreen, stagingMovie(truncated)));
    StagingOptions replacedPool;
    replacedPool.scriptVariant = 2;
    CHECK(refused(Movie::StagingScreen, stagingMovie(replacedPool)));

    UNSCOPED_INFO("a mask shape that is missing or has other bounds, or a missing row sprite");
    StagingOptions noShape;
    noShape.withShape = false;
    CHECK(refused(Movie::StagingScreen, stagingMovie(noShape)));
    StagingOptions otherBounds;
    otherBounds.shapeYMax = 8268;
    CHECK(refused(Movie::StagingScreen, stagingMovie(otherBounds)));
    StagingOptions noSprite;
    noSprite.missingSprite = 184;
    CHECK(refused(Movie::StagingScreen, stagingMovie(noSprite)));

    UNSCOPED_INFO("a mask that is not retail");
    StagingOptions shortMask;
    shortMask.maskClip = 60;
    CHECK(refused(Movie::StagingScreen, stagingMovie(shortMask)));
    StagingOptions otherMask;
    otherMask.maskChar = 194;
    CHECK(refused(Movie::StagingScreen, stagingMovie(otherMask)));

    UNSCOPED_INFO("a new row depth that is already taken");
    StagingOptions taken;
    taken.extraAtDepth44 = true;
    CHECK(refused(Movie::StagingScreen, stagingMovie(taken)));

    UNSCOPED_INFO("a placement inside the new mask's depth range");
    StagingOptions clipped;
    clipped.extraAtDepth81 = true;
    CHECK(refused(Movie::StagingScreen, stagingMovie(clipped)));

    UNSCOPED_INFO("a list that is not at its retail placement");
    StagingOptions moved;
    moved.boardsX = 13114;
    CHECK(refused(Movie::StagingScreen, stagingMovie(moved)));

    UNSCOPED_INFO("rows that are not in a first frame");
    StagingOptions noFrame;
    noFrame.endFrame = false;
    CHECK(refused(Movie::StagingScreen, stagingMovie(noFrame)));

    UNSCOPED_INFO("a patched movie is not patched twice");
    const auto once = rerevved::gfx_movie_rows::PatchMovie(Movie::StagingScreen, stagingMovie());
    REQUIRE(!once.bytes.empty());
    CHECK(refused(Movie::StagingScreen, once.bytes));

    UNSCOPED_INFO("the other movies' structure");
    CHECK(refused(Movie::StagingScreen, winLoseMovie()));
    CHECK(refused(Movie::StagingScreen, histographMovie()));
    CHECK(refused(Movie::WinLoseScreen, stagingMovie()));
    CHECK(refused(Movie::StagingScreen, Bytes{}));
}

TEST_CASE("gfx_movie_rows_whos_winning_adds_ranking_bars", "[ctest][gfx-movie-rows]")
{
    const Bytes source = whosWinningMovie();
    const auto  result = rerevved::gfx_movie_rows::PatchMovie(Movie::WhosWinning, source);
    REQUIRE(!result.bytes.empty());
    CHECK(result.reason.empty());

    const Bytes& patched = result.bytes;
    CHECK((patched[4] | (patched[5] << 8) | (patched[6] << 16)) ==
          static_cast<int>(patched.size()));

    UNSCOPED_INFO("only the bars, the three loop literals, the heights and the lengths change");
    CHECK((patched == whosWinningMovie(WhosWinningOptions::Patched())));

    const auto       tags       = topLevel(patched);
    const auto       sourceTags = topLevel(source);
    const ParsedTag* path       = findSprite(tags, 121);
    const ParsedTag* sourcePath = findSprite(sourceTags, 121);
    REQUIRE(path != nullptr);
    REQUIRE(sourcePath != nullptr);
    const auto inner       = walk(path->body, 4, path->body.size());
    const auto sourceInner = walk(sourcePath->body, 4, sourcePath->body.size());
    REQUIRE(inner.size() == sourceInner.size() + 2);

    UNSCOPED_INFO("team5 and team6 copy team4 and sit between it and the star");
    std::vector<const ParsedTag*> named;
    for (const ParsedTag& child : inner)
    {
        if (child.code == kTagPlace2 && !decodePlace(child.body).name.empty())
        {
            named.push_back(&child);
        }
    }
    REQUIRE(named.size() == 9);
    const char* const order[] = { "team0", "team1", "team2", "team3", "team4", "team5", "team6", "theStar" };
    for (size_t i = 0; i < 8; ++i)
    {
        CHECK(decodePlace(named[i + 1]->body).name == order[i]);
    }
    const uint16_t depths[] = { 43, 44 };
    for (size_t i = 0; i < 2; ++i)
    {
        const ParsedTag& added = *named[6 + i];
        const Placed     bar   = decodePlace(added.body);
        CHECK(bar.name == "team" + std::to_string(5 + i));
        CHECK(bar.character == 94);
        CHECK(bar.depth == depths[i]);
        CHECK(!bar.scaled);
        CHECK(bar.x == 3443);
        CHECK(bar.y == 1877);
        CHECK(added.raw.size() == named[5]->raw.size());
        CHECK(added.raw[0] == named[5]->raw[0]);
        CHECK(added.raw[1] == named[5]->raw[1]);
    }

    UNSCOPED_INFO("the sprite and file lengths follow the two added tags");
    CHECK(path->body.size() == sourcePath->body.size() + 2 * named[5]->raw.size());
    CHECK(patched.size() == source.size() + 2 * named[5]->raw.size());

    UNSCOPED_INFO("every tag in the path but its script is copied as it was");
    size_t kept = 0;
    for (const ParsedTag& original : sourceInner)
    {
        for (const ParsedTag& child : inner)
        {
            kept += child.raw == original.raw ? 1 : 0;
        }
    }
    CHECK(kept == sourceInner.size() - 1);

    UNSCOPED_INFO("the root guard and hide loop count seven");
    const Bytes& root = tags[tags.size() - 3].raw;
    CHECK(countBytes(root, lessGuard(2, 7)) == 1);
    CHECK(countBytes(root, lessGuard(1, 7)) == 1);
    CHECK(countBytes(root, lessGuard(2, 5)) == 0);
    CHECK(countBytes(root, lessGuard(1, 5)) == 0);

    UNSCOPED_INFO("the bar heights shrink to 9 and 15");
    const ParsedTag* barSprite = findSprite(tags, 94);
    REQUIRE(barSprite != nullptr);
    CHECK(countBytes(barSprite->raw, defineLocalInteger(0, 9)) == 1);
    CHECK(countBytes(barSprite->raw, defineLocalInteger(1, 15)) == 1);
    CHECK(countBytes(barSprite->raw, defineLocalInteger(0, 12)) == 0);
    CHECK(countBytes(barSprite->raw, defineLocalInteger(1, 20)) == 0);

    UNSCOPED_INFO("SetLengths reads the array length and the loop outside it keeps its five");
    CHECK(countBytes(path->raw, lengthGuard(1, 2)) == 1);
    CHECK(countBytes(path->raw, lessGuard(1, 5)) == 1);
    CHECK(path->raw.size() == sourcePath->raw.size() + 2 * named[5]->raw.size());
}

TEST_CASE("gfx_movie_rows_whos_winning_refuses_non_retail_structure", "[ctest][gfx-movie-rows]")
{
    const auto refusesWith = [](auto change)
    {
        WhosWinningOptions options;
        change(options);
        return refused(Movie::WhosWinning, whosWinningMovie(options));
    };

    UNSCOPED_INFO("a bar that is missing, moved or at another depth");
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.bars = 4;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.team3Y = 1878;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.team2Depth = 35;
                      }));

    UNSCOPED_INFO("a path that already holds team5 or team6");
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.bars = 6;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.bars = 7;
                      }));

    UNSCOPED_INFO("a star that is not the next tag after team4 at depth 46");
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.starDepth = 47;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.extraBeforeStar = true;
                      }));

    UNSCOPED_INFO("new depths that are used or hidden by a clip layer");
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.extraDepth = 43;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.extraDepth = 44;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.maskClip = 43;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.maskClip = 44;
                      }));

    UNSCOPED_INFO("a removal of either new depth, in either tag kind");
    for (const int kind : { 1, 2 })
    {
        for (const uint16_t depth : { uint16_t{ 43 }, uint16_t{ 44 } })
        {
            CHECK(refusesWith(
                [&](WhosWinningOptions& o)
                {
                    o.removeKind  = kind;
                    o.removeDepth = depth;
                }));
        }
    }
    UNSCOPED_INFO("a removal of a depth the patch does not use is fine");
    {
        WhosWinningOptions other;
        other.removeKind  = 1;
        other.removeDepth = 45;
        CHECK(!refused(Movie::WhosWinning, whosWinningMovie(other)));
        other.removeKind = 2;
        CHECK(!refused(Movie::WhosWinning, whosWinningMovie(other)));
    }

    UNSCOPED_INFO("bars outside the first frame");
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.endFrame = false;
                      }));

    UNSCOPED_INFO("a missing sprite or script");
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.withPath = false;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.withBarSprite = false;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.withRootScript = false;
                      }));

    UNSCOPED_INFO("a height that is not the retail value, missing or defined twice");
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.minHeight = 13;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.maxHeight = 21;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.withMaxHeight = false;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.twiceHeight = true;
                      }));

    UNSCOPED_INFO("a root guard or hide loop that is not at five");
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.guardLimit = 6;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.hideLimit = 6;
                      }));

    UNSCOPED_INFO("a SetLengths loop that is not at five, a function of another size or no length name");
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.loopLimit = 6;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.codeSize = 291;
                      }));
    CHECK(refusesWith([](WhosWinningOptions& o)
                      {
                          o.lengthName = "other";
                      }));

    UNSCOPED_INFO("a patched movie is not patched twice");
    const auto once = rerevved::gfx_movie_rows::PatchMovie(Movie::WhosWinning, whosWinningMovie());
    REQUIRE(!once.bytes.empty());
    CHECK(refused(Movie::WhosWinning, once.bytes));

    UNSCOPED_INFO("the other movies' structure");
    CHECK(refused(Movie::WhosWinning, winLoseMovie()));
    CHECK(refused(Movie::WhosWinning, stagingMovie()));
    CHECK(refused(Movie::StagingScreen, whosWinningMovie()));
    CHECK(refused(Movie::WinLoseScreen, whosWinningMovie()));
    CHECK(refused(Movie::WhosWinning, Bytes{}));
}

std::string environmentValue(const char* name)
{
    std::string value;
#if defined(_WIN32)
    char*       text   = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&text, &length, name) == 0 && text)
    {
        value = text;
    }
    std::free(text);
#else
    if (const char* text = std::getenv(name))
    {
        value = text;
    }
#endif
    return value;
}

// Manual: set REREVVED_STAGING_GFX to the player's gfx_stagingscreen.gfx and, optionally,
// REREVVED_STAGING_GFX_OUT to a path that receives the patched movie.
TEST_CASE("gfx_movie_rows_staging_patches_supplied_retail_movie", "[.][manual][gfx-movie-rows]")
{
    const std::string input = environmentValue("REREVVED_STAGING_GFX");
    if (input.empty() || !std::filesystem::is_regular_file(input))
    {
        SKIP("Set REREVVED_STAGING_GFX to a retail gfx_stagingscreen.gfx");
    }
    std::ifstream file(input, std::ios::binary);
    const Bytes   source{ std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
    const auto    result = rerevved::gfx_movie_rows::PatchMovie(Movie::StagingScreen, source);
    INFO(result.reason);
    REQUIRE(!result.bytes.empty());
    namespace lobby = rerevved::custom_civilization_lobby;
    for (auto movie : { source, result.bytes })
    {
        const auto changed = lobby::PatchStagingMovie(movie);
        lobby::SetStagingMoviePatched(false);
        REQUIRE(changed == 1);
    }
    if (const std::string output = environmentValue("REREVVED_STAGING_GFX_OUT"); !output.empty())
    {
        std::ofstream out(output, std::ios::binary);
        out.write(reinterpret_cast<const char*>(result.bytes.data()),
                  static_cast<std::streamsize>(result.bytes.size()));
    }
}

// Manual: set REREVVED_WHOSWINNING_GFX to the player's gfx_whoswinning.gfx and, optionally,
// REREVVED_WHOSWINNING_GFX_OUT to a path that receives the patched movie.
TEST_CASE("gfx_movie_rows_whos_winning_patches_supplied_retail_movie", "[.][manual][gfx-movie-rows]")
{
    const std::string input = environmentValue("REREVVED_WHOSWINNING_GFX");
    if (input.empty() || !std::filesystem::is_regular_file(input))
    {
        SKIP("Set REREVVED_WHOSWINNING_GFX to a retail gfx_whoswinning.gfx");
    }
    std::ifstream file(input, std::ios::binary);
    const Bytes   source{ std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
    const auto    result = rerevved::gfx_movie_rows::PatchMovie(Movie::WhosWinning, source);
    INFO(result.reason);
    REQUIRE(!result.bytes.empty());
    if (const std::string output = environmentValue("REREVVED_WHOSWINNING_GFX_OUT"); !output.empty())
    {
        std::ofstream out(output, std::ios::binary);
        out.write(reinterpret_cast<const char*>(result.bytes.data()),
                  static_cast<std::streamsize>(result.bytes.size()));
    }
}

TEST_CASE("gfx_movie_rows_refuses_non_retail_structure", "[ctest][gfx-movie-rows]")
{
    UNSCOPED_INFO("declared length that differs from the bytes");
    Bytes shortLength = winLoseMovie();
    shortLength[4]    = static_cast<uint8_t>(shortLength[4] - 1);
    CHECK(refused(Movie::WinLoseScreen, shortLength));

    UNSCOPED_INFO("a row that is not at its retail spacing");
    CHECK(refused(Movie::WinLoseScreen, winLoseMovie(9587)));

    UNSCOPED_INFO("a movie that already holds a fifth row");
    CHECK(refused(Movie::WinLoseScreen, winLoseMovie(9586, 1)));

    UNSCOPED_INFO("an existing row named in a form the patch does not write");
    CHECK(refused(Movie::WinLoseScreen, winLoseMovie(9586, 2)));
    CHECK(refused(Movie::Histograph, histographMovie(2794, true)));

    UNSCOPED_INFO("a patched movie is not patched twice");
    const auto once = rerevved::gfx_movie_rows::PatchMovie(Movie::WinLoseScreen, winLoseMovie());
    REQUIRE(!once.bytes.empty());
    CHECK(refused(Movie::WinLoseScreen, once.bytes));
    const auto twice = rerevved::gfx_movie_rows::PatchMovie(Movie::Histograph, histographMovie());
    REQUIRE(!twice.bytes.empty());
    CHECK(refused(Movie::Histograph, twice.bytes));

    UNSCOPED_INFO("rows that are not all in the first frame");
    CHECK(refused(Movie::WinLoseScreen, winLoseMovie(9586, 0, true)));
    CHECK(refused(Movie::Histograph, histographMovie(2794, false, true)));

    UNSCOPED_INFO("a mask whose range reaches the added depths");
    CHECK(refused(Movie::WinLoseScreen, winLoseMovie(9586, 0, false, 170)));
    CHECK(refused(Movie::Histograph, histographMovie(2794, false, false, 40)));
    UNSCOPED_INFO("a mask that ends below them still patches");
    CHECK(!refused(Movie::WinLoseScreen, winLoseMovie(9586, 0, false, 163)));
    CHECK(!refused(Movie::Histograph, histographMovie(2794, false, false, 30)));

    UNSCOPED_INFO("a timeline that never ends a frame");
    CHECK(refused(Movie::WinLoseScreen, winLoseMovie(9586, 0, false, 0, false)));
    CHECK(refused(Movie::Histograph, histographMovie(2794, false, false, 0, false)));

    UNSCOPED_INFO("legend rows off their retail spacing");
    CHECK(refused(Movie::Histograph, histographMovie(2795)));

    UNSCOPED_INFO("the other movie's structure");
    CHECK(refused(Movie::Histograph, winLoseMovie()));
    CHECK(refused(Movie::WinLoseScreen, histographMovie()));

    UNSCOPED_INFO("a placement tag the patch cannot account for");
    Bytes       withPlace3 = winLoseMovie();
    const Bytes extra      = tag(kTagPlace3, Bytes(8, 0));
    withPlace3.insert(withPlace3.end() - 2, extra.begin(), extra.end());
    withPlace3[4] = static_cast<uint8_t>(withPlace3.size());
    withPlace3[5] = static_cast<uint8_t>(withPlace3.size() >> 8);
    CHECK(refused(Movie::WinLoseScreen, withPlace3));

    UNSCOPED_INFO("a tag stream without its End tag");
    Bytes noEnd = winLoseMovie();
    noEnd.resize(noEnd.size() - 2);
    noEnd[4] = static_cast<uint8_t>(noEnd.size());
    noEnd[5] = static_cast<uint8_t>(noEnd.size() >> 8);
    CHECK(refused(Movie::WinLoseScreen, noEnd));

    UNSCOPED_INFO("place badges that already go past place 5 or name another image");
    CHECK(refused(Movie::WinLoseScreen, winLoseMovie(9586, 0, false, 0, true, badgeTags(1))));
    CHECK(refused(Movie::WinLoseScreen, winLoseMovie(9586, 0, false, 0, true, badgeTags(2))));

    UNSCOPED_INFO("not a GFX movie");
    Bytes notGfx = winLoseMovie();
    notGfx[0]    = 'C';
    CHECK(refused(Movie::WinLoseScreen, notGfx));
    CHECK(refused(Movie::Histograph, Bytes{}));
}

namespace
{

constexpr const char* kPromptButtons[]   = { "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "STARTBUTTON", "BACKBUTTON" };
constexpr size_t      kPromptButtonCount = sizeof(kPromptButtons) / sizeof(kPromptButtons[0]);

Bytes promptPlace(uint16_t depth, uint16_t character, int32_t x, int32_t y)
{
    Bytes body{ 0x16 };
    put16(body, depth);
    put16(body, character);
    Bits matrix;
    matrix.Put(1, 0);
    matrix.Put(1, 0);
    matrix.Put(5, 16);
    matrix.Put(16, static_cast<uint32_t>(x) & 0xffff);
    matrix.Put(16, static_cast<uint32_t>(y) & 0xffff);
    body.insert(body.end(), matrix.bytes.begin(), matrix.bytes.end());
    put16(body, 0);
    return tag(kTagPlace2, body);
}

Bytes removeDepth(uint16_t depth)
{
    Bytes body;
    put16(body, depth);
    return tag(kTagRemove2, body);
}

// A legend with a blank frame, one frame per button and a DUP frame that stays as it is.
Bytes promptLegend(uint16_t                     id,
                   uint16_t                     depth,
                   int32_t                      x,
                   const std::vector<uint16_t>& characters,
                   uint16_t                     dupCharacter)
{
    std::vector<Bytes> frames{ label("blank"), tag(kTagShowFrame, {}) };
    uint16_t           frameCount = 1;
    for (size_t i = 0; i < characters.size(); ++i)
    {
        frames.push_back(label(kPromptButtons[i]));
        if (i > 0)
        {
            frames.push_back(removeDepth(depth));
        }
        frames.push_back(promptPlace(depth, characters[i], x, 157 + static_cast<int32_t>(i)));
        frames.push_back(tag(kTagShowFrame, {}));
        ++frameCount;
    }
    frames.push_back(label("DUP"));
    frames.push_back(removeDepth(depth));
    frames.push_back(promptPlace(3, dupCharacter, 1, 2));
    frames.push_back(tag(kTagShowFrame, {}));
    return sprite(id, ++frameCount, frames);
}

Bytes shapeBody(uint16_t id)
{
    Bytes body;
    put16(body, id);
    body.insert(body.end(), { 0, 0, 0 });
    return body;
}

// Exporter info (tag 1000) whose first word is not a character, vector shapes 20.. (tag 22), their
// sprites 40.., a DUP sprite 50 and legend 90. importedId, when set, adds an ImportAssets2 tag.
Bytes promptTarget(uint16_t importedId = 0)
{
    constexpr uint16_t kTagImport2 = 71;
    std::vector<Bytes> tags{ tag(1000, { 0x08, 0x02, 0, 0 }) };
    if (importedId != 0)
    {
        Bytes body{ 'a', '.', 'g', 'f', 'x', 0, 1, 0, 1, 0 };
        put16(body, importedId);
        body.insert(body.end(), { 'n', 0 });
        tags.push_back(tag(kTagImport2, body));
    }
    std::vector<uint16_t> characters;
    for (uint16_t i = 0; i < kPromptButtonCount; ++i)
    {
        tags.push_back(tag(22, shapeBody(20 + i)));
        tags.push_back(sprite(40 + i, 1, { badgePlace(20 + i), tag(kTagShowFrame, {}) }));
        characters.push_back(40 + i);
    }
    tags.push_back(tag(22, shapeBody(30)));
    tags.push_back(sprite(50, 1, { badgePlace(30), tag(kTagShowFrame, {}) }));
    tags.push_back(promptLegend(90, 1, 100, characters, 50));
    tags.push_back(tag(kTagShowFrame, {}));
    return movie(tags);
}

// Images 40.., shapes 60.. (tag 2) with a blank bitmap fill before the image fill, sprites 80..
// and legend 99. The shape of button vectorIndex is a vector shape (tag 22) instead.
Bytes promptDonor(int vectorIndex = -1, size_t count = kPromptButtonCount)
{
    std::vector<Bytes>    tags;
    std::vector<uint16_t> characters;
    for (uint16_t i = 0; i < count; ++i)
    {
        Bytes shape;
        put16(shape, 60 + i);
        shape.insert(shape.end(), { 0x00, 0x02, 0x41, 0xff, 0xff, 0x00, 0x41 });
        put16(shape, 40 + i);
        shape.push_back(0x00);
        shape.insert(shape.end(), { 0, 0, 0 });
        tags.push_back(image(40 + i, kPromptButtons[i]));
        tags.push_back(static_cast<int>(i) == vectorIndex ? tag(22, shapeBody(60 + i)) : tag(2, shape));
        tags.push_back(sprite(80 + i, 1, { badgePlace(60 + i), tag(kTagShowFrame, {}) }));
        characters.push_back(80 + i);
    }
    tags.push_back(promptLegend(99, 5, 281, characters, 120));
    tags.push_back(tag(kTagShowFrame, {}));
    return movie(tags);
}

uint16_t idOf(const ParsedTag& definition)
{
    return static_cast<uint16_t>(definition.body[0] | (definition.body[1] << 8));
}

std::string imageFile(const ParsedTag& definition)
{
    const size_t at = 9 + definition.body[8];
    return std::string(definition.body.begin() + static_cast<ptrdiff_t>(at + 1), definition.body.end());
}

std::vector<ParsedTag> legendInner(const Bytes& data, uint16_t id)
{
    for (const ParsedTag& parsed : topLevel(data))
    {
        if (parsed.code == kTagDefineSprite && idOf(parsed) == id)
        {
            return walk(parsed.body, 4, parsed.body.size());
        }
    }
    return {};
}

const ParsedTag* framePlace(const std::vector<ParsedTag>& inner, std::string_view name)
{
    for (size_t i = 0; i < inner.size(); ++i)
    {
        const std::string_view text(reinterpret_cast<const char*>(inner[i].body.data()),
                                    inner[i].body.empty() ? 0 : inner[i].body.size() - 1);
        if (inner[i].code != kTagFrameLabel || text != name)
        {
            continue;
        }
        for (size_t j = i; j < inner.size() && inner[j].code != kTagShowFrame; ++j)
        {
            if (inner[j].code == kTagPlace2)
            {
                return &inner[j];
            }
        }
    }
    return nullptr;
}

bool promptRefused(const Bytes& target, const Bytes& donor)
{
    const auto result = rerevved::gfx_movie_rows::PatchPromptMovie(target, donor);
    return result.bytes.empty() && !result.reason.empty();
}

} // namespace

TEST_CASE("gfx_movie_rows_prompt_rewires_slot_frames_to_image_sprites", "[ctest][gfx-movie-rows]")
{
    const Bytes target = promptTarget();
    const Bytes donor  = promptDonor();
    const auto  result = rerevved::gfx_movie_rows::PatchPromptMovie(target, donor);
    REQUIRE(!result.bytes.empty());
    CHECK(result.reason.empty());

    const Bytes& patched = result.bytes;
    CHECK((static_cast<uint32_t>(patched[4]) | (static_cast<uint32_t>(patched[5]) << 8) |
           (static_cast<uint32_t>(patched[6]) << 16) | (static_cast<uint32_t>(patched[7]) << 24)) ==
          patched.size());

    const auto tags        = topLevel(patched);
    const auto inner       = legendInner(patched, 90);
    const auto donorInner  = legendInner(donor, 99);
    const auto sourceInner = legendInner(target, 90);
    for (size_t i = 0; i < kPromptButtonCount; ++i)
    {
        const std::string name = kPromptButtons[i];
        UNSCOPED_INFO(name);

        const ParsedTag* newImage = nullptr;
        for (const ParsedTag& parsed : tags)
        {
            if (parsed.code == kTagImage && imageFile(parsed) == name + ".dds")
            {
                newImage = &parsed;
            }
        }
        REQUIRE(newImage != nullptr);
        UNSCOPED_INFO("new ids start just above the target's highest character, ignoring exporter info");
        CHECK(idOf(*newImage) == 91 + 3 * i);

        const ParsedTag* newShape = nullptr;
        for (const ParsedTag& parsed : tags)
        {
            if (parsed.code == 2 && (parsed.body[9] | (parsed.body[10] << 8)) == idOf(*newImage))
            {
                newShape = &parsed;
            }
        }
        REQUIRE(newShape != nullptr);
        CHECK(idOf(*newShape) == idOf(*newImage) + 1);

        const ParsedTag* newSprite = nullptr;
        for (const ParsedTag& parsed : tags)
        {
            if (parsed.code == kTagDefineSprite && idOf(parsed) != 90 &&
                placedCharacter(walk(parsed.body, 4, parsed.body.size())[0]) == idOf(*newShape))
            {
                newSprite = &parsed;
            }
        }
        REQUIRE(newSprite != nullptr);

        UNSCOPED_INFO("the frame places the new sprite at the target depth with the donor matrix");
        const ParsedTag* placed      = framePlace(inner, name);
        const ParsedTag* donorPlaced = framePlace(donorInner, name);
        const ParsedTag* oldPlaced   = framePlace(sourceInner, name);
        REQUIRE(placed != nullptr);
        REQUIRE(donorPlaced != nullptr);
        REQUIRE(oldPlaced != nullptr);
        CHECK((placed->body[1] | (placed->body[2] << 8)) == 1);
        CHECK(placedCharacter(*placed) == idOf(*newSprite));
        const Bytes matrix(placed->body.begin() + 5, placed->body.end());
        CHECK((matrix == Bytes(donorPlaced->body.begin() + 5, donorPlaced->body.end())));
        CHECK((matrix != Bytes(oldPlaced->body.begin() + 5, oldPlaced->body.end())));
    }

    UNSCOPED_INFO("the legend keeps its frame count and its tags fill its length");
    const ParsedTag* legend = nullptr;
    for (const ParsedTag& parsed : tags)
    {
        if (parsed.code == kTagDefineSprite && idOf(parsed) == 90)
        {
            legend = &parsed;
        }
    }
    REQUIRE(legend != nullptr);
    CHECK((legend->body[2] | (legend->body[3] << 8)) == 12);
    size_t total = 0;
    for (const ParsedTag& child : inner)
    {
        total += child.raw.size();
    }
    CHECK(total == legend->body.size() - 4);
    CHECK(inner.back().code == kTagEnd);

    UNSCOPED_INFO("the DUP frame is copied as it was");
    const ParsedTag* dup = framePlace(inner, "DUP");
    REQUIRE(dup != nullptr);
    CHECK((dup->raw == framePlace(sourceInner, "DUP")->raw));

    UNSCOPED_INFO("a button the donor lacks keeps its retail frame");
    const auto partial = rerevved::gfx_movie_rows::PatchPromptMovie(target, promptDonor(-1, 4));
    REQUIRE(!partial.bytes.empty());
    const auto partialInner = legendInner(partial.bytes, 90);
    CHECK((framePlace(partialInner, "LB")->raw == framePlace(sourceInner, "LB")->raw));
    CHECK((framePlace(partialInner, "A")->raw != framePlace(sourceInner, "A")->raw));
}

TEST_CASE("gfx_movie_rows_prompt_ids_clear_imported_characters", "[ctest][gfx-movie-rows]")
{
    const auto result = rerevved::gfx_movie_rows::PatchPromptMovie(promptTarget(700), promptDonor());
    REQUIRE(!result.bytes.empty());
    for (const ParsedTag& parsed : topLevel(result.bytes))
    {
        if (parsed.code == kTagImage && imageFile(parsed) == "A.dds")
        {
            CHECK(idOf(parsed) == 701);
        }
    }
}

TEST_CASE("gfx_movie_rows_prompt_refuses_unexpected_structure", "[ctest][gfx-movie-rows]")
{
    const Bytes target = promptTarget();
    const Bytes donor  = promptDonor();
    REQUIRE(!promptRefused(target, donor));

    UNSCOPED_INFO("a target without a prompt legend, and a donor without one");
    CHECK(promptRefused(winLoseMovie(), donor));
    CHECK(promptRefused(target, winLoseMovie()));

    UNSCOPED_INFO("a button in both legends whose donor frame draws a vector shape");
    CHECK(promptRefused(target, promptDonor(1)));

    UNSCOPED_INFO("a target whose button frames already show images");
    const auto once = rerevved::gfx_movie_rows::PatchPromptMovie(target, donor);
    REQUIRE(!once.bytes.empty());
    CHECK(promptRefused(once.bytes, donor));

    UNSCOPED_INFO("a declared length that differs from the bytes");
    Bytes shortLength = target;
    shortLength[4]    = static_cast<uint8_t>(shortLength[4] - 1);
    CHECK(promptRefused(shortLength, donor));
    Bytes shortDonor = donor;
    shortDonor[4]    = static_cast<uint8_t>(shortDonor[4] - 1);
    CHECK(promptRefused(target, shortDonor));
    CHECK(promptRefused(Bytes{}, donor));
}

TEST_CASE("gfx_movie_rows_find_prompt_movie", "[ctest][gfx-movie-rows]")
{
    using rerevved::gfx_movie_rows::FindPromptMovie;
    using rerevved::gfx_movie_rows::PromptMovie;
    CHECK((FindPromptMovie("GFX_StatScreen.gfx") == PromptMovie::StatScreen));
    CHECK((FindPromptMovie("ui/hoa_gpdirectory.GFX") == PromptMovie::GpDirectory));
    CHECK(!FindPromptMovie("GFX_PauseOverlay.gfx"));
}
