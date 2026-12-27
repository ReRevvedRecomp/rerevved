#include "custom_civilization_probe.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/ppc.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

namespace probe      = rerevved::custom_civilization_probe;
namespace definition = rerevved::custom_civilization;

namespace rerevved::custom_civilization_probe
{

namespace
{

constexpr std::string_view kScriptsFile        = "Audio2DScripts.xml";
constexpr std::string_view kDefinesFile        = "AudioDefines.xml";
constexpr std::string_view kAudio3DScriptsFile = "Audio3DScripts.xml";
constexpr std::string_view kMusicEnd           = ".mp3";

thread_local int32_t t_greetingCivilization = 0;

std::string code(int32_t civilization)
{
    return "C" + std::to_string(civilization);
}

std::string_view baseName(std::string_view path) noexcept
{
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

bool equalsIgnoringCase(std::string_view a, std::string_view b) noexcept
{
    const auto lower = [](char c)
    {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    };
    return std::ranges::equal(a, b, [&lower](char left, char right)
                              {
                                  return lower(left) == lower(right);
                              });
}

size_t findOnly(std::string_view text, std::string_view needle) noexcept
{
    const size_t first = text.find(needle);
    return first == std::string_view::npos || text.find(needle, first + 1) != std::string_view::npos ? std::string_view::npos : first;
}

std::string tag(std::string_view element, std::string_view content)
{
    return "<" + std::string(element) + ">" + std::string(content) + "</" + std::string(element) + ">";
}

// Whole lines, from the opening tag's line through the closing tag's line break.
std::string_view recordAround(std::string_view text, size_t anchor, std::string_view element)
{
    const std::string open  = "<" + std::string(element) + ">";
    const std::string close = "</" + std::string(element) + ">";
    const size_t      first = text.rfind(open, anchor);
    const size_t      last  = text.find(close, anchor);
    if (first == std::string_view::npos || last == std::string_view::npos || text.substr(first, last - first).find(close) != std::string_view::npos)
    {
        return {};
    }
    size_t begin = first;
    while (begin > 0 && (text[begin - 1] == ' ' || text[begin - 1] == '\t'))
    {
        --begin;
    }
    if (begin > 0 && text[begin - 1] != '\n')
    {
        begin = first;
    }
    size_t end = last + close.size();
    while (end < text.size() && (text[end] == ' ' || text[end] == '\t' || text[end] == '\r'))
    {
        ++end;
    }
    if (end >= text.size() || text[end] != '\n')
    {
        return {};
    }
    return text.substr(begin, end + 1 - begin);
}

bool replaceOnly(std::string& record, std::string_view from, std::string_view to)
{
    const size_t at = findOnly(record, from);
    if (at == std::string_view::npos)
    {
        return false;
    }
    record.replace(at, from.size(), to);
    return true;
}

} // namespace

std::string GreetingEventName(int32_t civilization, bool shortForm)
{
    std::string name(kStandInGreetingEvent.substr(0, kStandInGreetingEvent.size() - kStandInGreetingCode.size()));
    name += code(civilization);
    if (shortForm)
    {
        name += kShortGreetingSuffix;
    }
    return name;
}

std::string GreetingSoundId(int32_t civilization, bool shortForm)
{
    return "SND_" + code(civilization) + "_MUSIC" + (shortForm ? std::string(kShortGreetingSuffix) : std::string());
}

std::string GreetingFileStem(int32_t civilization, bool shortForm)
{
    return "Civ" + std::to_string(civilization) + "Music" + (shortForm ? "Short" : "");
}

std::string GreetingFileName(int32_t civilization, bool shortForm)
{
    return GreetingFileStem(civilization, shortForm) + std::string(kMusicEnd);
}

std::optional<std::string> RewriteGreetingEvent(std::string_view eventName, int32_t civilization)
{
    if (!IsCustomCivilization(civilization))
    {
        return std::nullopt;
    }
    for (const bool shortForm : { false, true })
    {
        if (eventName == std::string(kStandInGreetingEvent) + (shortForm ? std::string(kShortGreetingSuffix) : std::string()))
        {
            return GreetingEventName(civilization, shortForm);
        }
    }
    return std::nullopt;
}

bool GreetingMusicInstalled(std::span<const int32_t> scriptsExtended, std::span<const int32_t> definesExtended, int32_t civilization) noexcept
{
    return IsCustomCivilization(civilization) && std::ranges::find(scriptsExtended, civilization) != scriptsExtended.end() &&
           std::ranges::find(definesExtended, civilization) != definesExtended.end();
}

std::optional<GreetingFile> GreetingFileRequest(std::string_view requestedName)
{
    const std::string_view name = baseName(requestedName);
    for (int32_t slot = 0; slot < kCustomCivilizationCount; ++slot)
    {
        for (const bool shortForm : { false, true })
        {
            if (equalsIgnoringCase(name, GreetingFileName(SlotCivilization(static_cast<size_t>(slot)), shortForm)))
            {
                return GreetingFile{ SlotCivilization(static_cast<size_t>(slot)), shortForm };
            }
        }
    }
    return std::nullopt;
}

std::optional<std::string> RedirectGreetingFile(std::string_view requestedName)
{
    if (!GreetingFileRequest(requestedName))
    {
        return std::nullopt;
    }
    return std::string(requestedName.substr(0, requestedName.size() - baseName(requestedName).size())) + std::string(kStandInMusicFile);
}

std::string VoiceScriptId(std::string_view voiceCode, uint32_t entry)
{
    return "AS3D_" + std::string(voiceCode) + "_VOX_" + std::to_string(entry);
}

std::string VoiceSoundId(std::string_view voiceCode, uint32_t entry)
{
    return "SND_" + std::string(voiceCode) + "_VOX_" + std::to_string(entry);
}

std::string VoiceFileStem(std::string_view voiceStem, uint32_t entry)
{
    return std::string(voiceStem) + std::to_string(entry);
}

std::optional<VoiceFile> VoiceFileRequest(std::string_view requestedName)
{
    const std::string_view name = baseName(requestedName);
    for (size_t slot = 0; slot < custom_civilization::kMaxCustomCivilizations; ++slot)
    {
        const int32_t civilization = SlotCivilization(slot);
        const auto*   definition   = custom_civilization::Find(civilization);
        if (!definition)
        {
            continue;
        }
        for (const auto& clip : definition->voice.clips)
        {
            const std::string expected = VoiceFileStem(definition->voice.stem, clip.code) + std::string(kMusicEnd);
            if (equalsIgnoringCase(name, expected))
            {
                return VoiceFile{ civilization, clip.code };
            }
        }
    }
    return std::nullopt;
}

std::optional<std::string> RedirectVoiceFile(std::string_view requestedName)
{
    if (!VoiceFileRequest(requestedName))
    {
        return std::nullopt;
    }
    return std::string(requestedName.substr(0, requestedName.size() - baseName(requestedName).size())) + std::string(kStandInMusicFile);
}

AudioXml AudioXmlFromName(std::string_view requestedName) noexcept
{
    const std::string_view name = baseName(requestedName);
    if (equalsIgnoringCase(name, kScriptsFile))
    {
        return AudioXml::Scripts;
    }
    if (equalsIgnoringCase(name, kDefinesFile))
    {
        return AudioXml::Defines;
    }
    if (equalsIgnoringCase(name, kAudio3DScriptsFile))
    {
        return AudioXml::VoiceScripts;
    }
    return AudioXml::None;
}

std::optional<AudioXmlExtension> ExtendAudioXml(AudioXml kind, std::string_view text, std::span<const int32_t> civilizations, std::string& reason)
{
    if (kind == AudioXml::None || civilizations.empty())
    {
        reason = "nothing to add";
        return std::nullopt;
    }
    const bool             scripts   = kind == AudioXml::Scripts;
    const std::string_view element   = scripts ? "Script2DSound" : "SoundData";
    const std::string_view container = scripts ? "Script2DSounds" : "SoundDatas";

    std::array<std::string, 2> retail;
    for (const bool shortForm : { false, true })
    {
        const std::string suffix(shortForm ? kShortGreetingSuffix : std::string_view());
        const std::string anchorTag = scripts ? tag("ScriptID", std::string(kStandInGreetingEvent) + suffix) : tag("SoundID", std::string(kStandInSoundId) + suffix);
        const size_t      anchor    = findOnly(text, anchorTag);
        if (anchor == std::string_view::npos)
        {
            reason = anchorTag + " is not found exactly once";
            return std::nullopt;
        }
        const std::string_view record = recordAround(text, anchor, element);
        if (record.empty())
        {
            reason = anchorTag + " is not inside a record that ends in a line";
            return std::nullopt;
        }
        retail[shortForm ? 1 : 0] = std::string(record);
    }

    std::string added;
    uint32_t    records = 0;
    for (const int32_t civilization : civilizations)
    {
        if (!IsCustomCivilization(civilization))
        {
            reason = "civilization " + std::to_string(civilization) + " is not a custom ID";
            return std::nullopt;
        }
        for (const bool shortForm : { false, true })
        {
            const std::string suffix(shortForm ? kShortGreetingSuffix : std::string_view());
            const std::string sound = GreetingSoundId(civilization, shortForm);
            const std::string event = GreetingEventName(civilization, shortForm);
            if (text.find(tag("SoundID", sound)) != std::string_view::npos || text.find(tag("ScriptID", event)) != std::string_view::npos)
            {
                reason = sound + " or " + event + " is already present";
                return std::nullopt;
            }
            std::string record = retail[shortForm ? 1 : 0];
            bool        done   = replaceOnly(record, tag("SoundID", std::string(kStandInSoundId) + suffix), tag("SoundID", sound));
            done               = done && (scripts ? replaceOnly(record, tag("ScriptID", std::string(kStandInGreetingEvent) + suffix), tag("ScriptID", event))
                                                  : replaceOnly(record, tag("Filename", std::string(kStandInFilenameStem) + (shortForm ? "Short" : "")), tag("Filename", GreetingFileStem(civilization, shortForm))));
            if (!done)
            {
                reason = "the retail record does not hold each substituted tag exactly once";
                return std::nullopt;
            }
            added += record;
            ++records;
        }
    }

    const std::string closing = "</" + std::string(container) + ">";
    const size_t      close   = findOnly(text, closing);
    if (close == std::string_view::npos)
    {
        reason = closing + " is not found exactly once";
        return std::nullopt;
    }
    size_t at = close;
    while (at > 0 && (text[at - 1] == ' ' || text[at - 1] == '\t'))
    {
        --at;
    }
    if (at > 0 && text[at - 1] != '\n')
    {
        added.insert(0, "\n");
        at = close;
    }
    AudioXmlExtension extension;
    extension.text.reserve(text.size() + added.size());
    extension.text.append(text.substr(0, at)).append(added).append(text.substr(at));
    extension.records = records;
    return extension;
}

std::optional<AudioXmlExtension> ExtendVoiceAudioXml(AudioXml kind, std::string_view text, std::span<const int32_t> civilizations, std::string& reason)
{
    if (kind != AudioXml::VoiceScripts && kind != AudioXml::VoiceSounds)
    {
        reason = "not a 3D voice XML kind";
        return std::nullopt;
    }
    if (civilizations.empty())
    {
        reason = "nothing to add";
        return std::nullopt;
    }
    const bool             scripts = kind == AudioXml::VoiceScripts;
    const std::string_view element = scripts ? "Script3DSounds" : "SoundDatas";
    const std::string      opening = "<" + std::string(element) + ">";
    const std::string      closing = "</" + std::string(element) + ">";
    if (findOnly(text, opening) == std::string_view::npos || findOnly(text, closing) == std::string_view::npos)
    {
        reason = opening + " and " + closing + " must each be found exactly once";
        return std::nullopt;
    }
    const std::string eol = text.find("\r\n") == std::string_view::npos ? "\n" : "\r\n";
    std::string       added;
    uint32_t          records = 0;
    for (const int32_t civilization : civilizations)
    {
        if (!IsCustomCivilization(civilization))
        {
            reason = "civilization " + std::to_string(civilization) + " is not a custom ID";
            return std::nullopt;
        }
        const auto* definition = custom_civilization::Find(civilization);
        if (!definition || definition->voice.clips.empty())
        {
            reason = "civilization " + std::to_string(civilization) + " has no leader voice clips";
            return std::nullopt;
        }
        for (const auto& clip : definition->voice.clips)
        {
            const std::string sound = VoiceSoundId(definition->voice.code, clip.code);
            const std::string id    = VoiceScriptId(definition->voice.code, clip.code);
            if (text.find(tag(scripts ? "ScriptID" : "SoundID", scripts ? id : sound)) != std::string_view::npos ||
                added.find(tag(scripts ? "ScriptID" : "SoundID", scripts ? id : sound)) != std::string::npos)
            {
                reason = sound + " or " + id + " is already present";
                return std::nullopt;
            }
            if (scripts)
            {
                added += "<Script3DSound><ScriptID>" + id + "</ScriptID><SoundID>" + sound +
                         "</SoundID><SoundType>GAME_LEADERS</SoundType><iMinVolume>80</iMinVolume><iMaxVolume>80</iMaxVolume><fMinDistance>0.5</fMinDistance>" +
                         (clip.code == 600 ? "<iDontPlayMoreThan>1</iDontPlayMoreThan><bDontTriggerDuplicates>1</bDontTriggerDuplicates>" : "") +
                         "<Channel>CENTER</Channel></Script3DSound>" + eol;
            }
            else
            {
                added += "<SoundData><SoundID>" + sound + "</SoundID><Filename>" + VoiceFileStem(definition->voice.stem, clip.code) +
                         "</Filename><LoadType>RESIDENT</LoadType><Context1>ALWAYS_LOAD</Context1></SoundData>" + eol;
            }
            ++records;
        }
    }
    const size_t close = findOnly(text, closing);
    std::string  prefix(text.substr(0, close));
    if (!prefix.ends_with('\n'))
    {
        prefix += eol;
    }
    AudioXmlExtension extension;
    extension.text.reserve(text.size() + added.size() + eol.size());
    extension.text.append(prefix).append(added).append(text.substr(close));
    extension.records = records;
    return extension;
}

std::optional<AudioXmlExtension> ExtendAudioDefinesXml(std::string_view text, std::span<const int32_t> musicCivilizations, std::span<const int32_t> voiceCivilizations, std::string& reason)
{
    if (musicCivilizations.empty() && voiceCivilizations.empty())
    {
        reason = "nothing to add";
        return std::nullopt;
    }
    AudioXmlExtension extension;
    extension.text = std::string(text);
    if (!musicCivilizations.empty())
    {
        const auto greeting = ExtendAudioXml(AudioXml::Defines, extension.text, musicCivilizations, reason);
        if (!greeting)
        {
            return std::nullopt;
        }
        extension = *greeting;
    }
    if (!voiceCivilizations.empty())
    {
        const auto voice = ExtendVoiceAudioXml(AudioXml::VoiceSounds, extension.text, voiceCivilizations, reason);
        if (!voice)
        {
            return std::nullopt;
        }
        extension.text = voice->text;
        extension.records += voice->records;
    }
    return extension;
}

void NoteGreetingCivilization(int32_t civilization) noexcept
{
    t_greetingCivilization = definition::HasMusic(civilization) ? civilization : 0;
}

int32_t TakeGreetingCivilization() noexcept
{
    return std::exchange(t_greetingCivilization, 0);
}

} // namespace rerevved::custom_civilization_probe

namespace
{

constexpr size_t kNameLimit    = 260;
constexpr size_t kXmlTextLimit = size_t{ 16 } << 20;
// sub_82D81E38 keeps its event name characters at 128(r1) and their pointer at 80(r1).
constexpr uint32_t kEventStringPointer = 80;
constexpr uint32_t kEventStringBuffer  = 128;
constexpr size_t   kEventLimit         = 64;
// Load job of sub_82D41658; the state is 1 once the data is loaded.
constexpr uint32_t kJobName   = 4;
constexpr uint32_t kJobBuffer = 8;
constexpr uint32_t kJobLength = 56;
constexpr uint32_t kJobState  = 60;
constexpr uint32_t kJobLoaded = 1;

bool firstHit(std::atomic<bool>& seen)
{
    return !seen.exchange(true, std::memory_order_relaxed);
}

rex::memory::Memory* guestMemory()
{
    return REX_KERNEL_STATE() ? REX_KERNEL_MEMORY() : nullptr;
}

uint32_t loadWord(rex::memory::Memory& memory, uint32_t address)
{
    return rex::memory::load_and_swap<uint32_t>(memory.TranslateVirtual<const uint8_t*>(address));
}

std::optional<std::string> readText(rex::memory::Memory& memory, uint32_t address, size_t limit)
{
    if (address == 0)
    {
        return std::nullopt;
    }
    const auto* bytes  = memory.TranslateVirtual<const char*>(address);
    size_t      length = 0;
    while (length < limit && bytes[length] != 0)
    {
        ++length;
    }
    if (length == limit)
    {
        return std::nullopt;
    }
    return std::string(bytes, length);
}

// One process-lifetime guest copy per text.
uint32_t guestCopy(rex::memory::Memory& memory, std::string_view text)
{
    static std::mutex                      lock;
    static std::map<std::string, uint32_t> copies;
    const std::scoped_lock                 guard(lock);
    const auto                             found = copies.find(std::string(text));
    if (found != copies.end())
    {
        return found->second;
    }
    const uint32_t address = memory.SystemHeapAlloc(static_cast<uint32_t>(text.size() + 1));
    if (address == 0)
    {
        return 0;
    }
    auto* out = memory.TranslateVirtual<char*>(address);
    std::memcpy(out, text.data(), text.size());
    out[text.size()] = 0;
    copies.emplace(std::string(text), address);
    return address;
}

void redirectFile(PPCRegister& requestedName, std::atomic<bool>& failed)
{
    if (!definition::AnyMusic() && !definition::AnyVoice())
    {
        return;
    }
    auto* memory = guestMemory();
    if (!memory)
    {
        return;
    }
    const auto name = readText(*memory, requestedName.u32, kNameLimit);
    if (!name)
    {
        return;
    }
    const auto request = probe::GreetingFileRequest(*name);
    const auto voice   = request ? std::optional<probe::VoiceFile>() : probe::VoiceFileRequest(*name);
    if ((!request || !definition::HasMusic(request->civilization)) && (!voice || !definition::HasVoice(voice->civilization)))
    {
        return;
    }
    const auto     redirect = request ? probe::RedirectGreetingFile(*name) : probe::RedirectVoiceFile(*name);
    const uint32_t target   = redirect ? guestCopy(*memory, *redirect) : 0;
    if (target == 0)
    {
        if (firstHit(failed))
        {
            const int32_t civilization = request ? request->civilization : voice->civilization;
            REXLOG_WARN("Custom civilization probe: no guest memory for the stand-in audio name, civilization {} keeps the retail audio", civilization);
        }
        return;
    }
    requestedName.u64 = target;
}

struct XmlState
{
    std::string          input;
    uint32_t             address = 0;
    uint32_t             records = 0;
    std::vector<int32_t> civilizations;
};

// Index 0/1 are the greeting XMLs and 2 is the 3D script XML; guarded by `xmlLock`.
std::mutex              xmlLock;
std::array<XmlState, 3> xmlStates;

std::optional<size_t> audioXmlIndex(probe::AudioXml kind)
{
    switch (kind)
    {
        case probe::AudioXml::Scripts:
            return 0;
        case probe::AudioXml::Defines:
            return 1;
        case probe::AudioXml::VoiceScripts:
            return 2;
        default:
            return std::nullopt;
    }
}

} // namespace

void CivProbeGreetingEvent(PPCRegister& stackPointer)
{
    const int32_t civilization = probe::TakeGreetingCivilization();
    auto*         memory       = civilization != 0 ? guestMemory() : nullptr;
    if (!memory)
    {
        return;
    }
    static std::atomic<bool> failed{ false };
    static std::atomic<bool> notInstalled{ false };
    {
        const std::scoped_lock guard(xmlLock);
        if (!probe::GreetingMusicInstalled(xmlStates[0].civilizations, xmlStates[1].civilizations, civilization))
        {
            if (firstHit(notInstalled))
            {
                REXLOG_WARN("Custom civilization probe: the audio XML records of civilization {} are not installed, so the retail music plays", civilization);
            }
            return;
        }
    }
    const uint32_t frame = stackPointer.u32;
    const uint32_t data  = loadWord(*memory, frame + kEventStringPointer);
    // Only the frame's own characters are rewritten; the word before is the length.
    const auto name  = data == frame + kEventStringBuffer ? readText(*memory, data, kEventLimit) : std::nullopt;
    const auto event = name && loadWord(*memory, data - 4) == name->size() ? probe::RewriteGreetingEvent(*name, civilization) : std::nullopt;
    if (!event || event->size() != name->size())
    {
        if (firstHit(failed))
        {
            REXLOG_WARN("Custom civilization probe: the greeting event name of civilization {} is not the stand-in's, so the retail music plays", civilization);
        }
        return;
    }
    std::memcpy(memory->TranslateVirtual<char*>(data), event->data(), event->size());
}

void CivProbeAudioXml(PPCRegister& requestedName, PPCRegister& text)
{
    if (!definition::AnyMusic() && !definition::AnyVoice())
    {
        return;
    }
    auto* memory = guestMemory();
    if (!memory)
    {
        return;
    }
    const auto name = readText(*memory, requestedName.u32, kNameLimit);
    const auto kind = name ? probe::AudioXmlFromName(*name) : probe::AudioXml::None;
    if (kind == probe::AudioXml::None)
    {
        return;
    }
    if ((kind == probe::AudioXml::Scripts && !definition::AnyMusic()) ||
        (kind == probe::AudioXml::VoiceScripts && !definition::AnyVoice()) ||
        (kind == probe::AudioXml::Defines && !definition::AnyMusic() && !definition::AnyVoice()))
    {
        return;
    }
    static std::array<std::atomic<bool>, 3> failed{};
    static std::array<bool, 3>              logged{};
    const auto                              index = audioXmlIndex(kind);
    if (!index)
    {
        return;
    }
    const auto             input = readText(*memory, text.u32, kXmlTextLimit);
    const std::scoped_lock guard(xmlLock);
    if (input && xmlStates[*index].address != 0 && xmlStates[*index].input == *input)
    {
        text.u64 = xmlStates[*index].address;
        return;
    }
    std::vector<int32_t> musicCivilizations;
    std::vector<int32_t> voiceCivilizations;
    for (size_t slot = 0; slot < definition::kMaxCustomCivilizations; ++slot)
    {
        const int32_t civilization = probe::SlotCivilization(slot);
        if (definition::HasMusic(civilization))
        {
            musicCivilizations.push_back(civilization);
        }
        if (definition::HasVoice(civilization))
        {
            voiceCivilizations.push_back(civilization);
        }
    }
    std::string    reason   = "the text is not readable";
    const auto     extended = input ? (kind == probe::AudioXml::Scripts   ? probe::ExtendAudioXml(kind, *input, musicCivilizations, reason)
                                       : kind == probe::AudioXml::Defines ? probe::ExtendAudioDefinesXml(*input, musicCivilizations, voiceCivilizations, reason)
                                                                          : probe::ExtendVoiceAudioXml(kind, *input, voiceCivilizations, reason))
                                    : std::nullopt;
    const uint32_t address  = extended ? memory->SystemHeapAlloc(static_cast<uint32_t>(extended->text.size() + 1)) : 0;
    if (address == 0)
    {
        xmlStates[*index] = {};
        if (firstHit(failed[*index]))
        {
            REXLOG_WARN("Custom civilization probe: {} is not extended, so the retail audio plays: {}", *index == 0 ? "Audio2DScripts.xml" : *index == 1 ? "AudioDefines.xml"
                                                                                                                                                         : "Audio3DScripts.xml",
                        extended ? "no guest memory" : reason);
        }
        return;
    }
    std::memcpy(memory->TranslateVirtual<char*>(address), extended->text.c_str(), extended->text.size() + 1);
    const auto& installed = kind == probe::AudioXml::VoiceScripts ? voiceCivilizations : musicCivilizations;
    xmlStates[*index]     = { *input, address, extended->records, installed };
    text.u64              = address;
    if (!logged[*index])
    {
        logged[*index] = true;
        REXLOG_INFO("Custom civilization probe: {} extended with {} records for {} civilizations", *index == 0 ? "Audio2DScripts.xml" : *index == 1 ? "AudioDefines.xml"
                                                                                                                                                    : "Audio3DScripts.xml",
                    extended->records,
                    installed.size());
    }
}

void CivProbeGreetingFileExists(PPCRegister& requestedName)
{
    static std::atomic<bool> failed{ false };
    redirectFile(requestedName, failed);
}

void CivProbeGreetingFileOpen(PPCRegister& requestedName)
{
    static std::atomic<bool> failed{ false };
    redirectFile(requestedName, failed);
}

void CivProbeGreetingBytes(PPCRegister& job)
{
    if (!definition::AnyMusic() && !definition::AnyVoice())
    {
        return;
    }
    auto* memory = guestMemory();
    if (!memory || loadWord(*memory, job.u32 + kJobState) != kJobLoaded)
    {
        return;
    }
    const auto  name    = readText(*memory, loadWord(*memory, job.u32 + kJobName), kNameLimit);
    const auto  request = name ? probe::GreetingFileRequest(*name) : std::nullopt;
    const auto  voice   = name && !request ? probe::VoiceFileRequest(*name) : std::optional<probe::VoiceFile>();
    const auto* civ     = request ? definition::Find(request->civilization) : voice ? definition::Find(voice->civilization)
                                                                                    : nullptr;
    const auto  music   = civ && request ? definition::GreetingMusic(*civ, request->shortForm) : civ && voice ? definition::VoiceMusic(*civ, voice->code)
                                                                                                              : std::span<const uint8_t>();
    if (music.empty())
    {
        return;
    }
    static std::atomic<bool> failed{ false };
    const uint32_t           buffer = loadWord(*memory, job.u32 + kJobBuffer);
    const uint32_t           length = loadWord(*memory, job.u32 + kJobLength);
    if (buffer == 0 || length < music.size())
    {
        if (firstHit(failed))
        {
            const int32_t civilization = request ? request->civilization : voice->civilization;
            REXLOG_WARN("Custom civilization probe: the retail buffer of {} bytes cannot hold the {} bytes of audio of civilization {}, so the retail stand-in bytes were kept", length, music.size(), civilization);
        }
        return;
    }
    std::memcpy(memory->TranslateVirtual<uint8_t*>(buffer), music.data(), music.size());
    rex::memory::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(job.u32 + kJobLength), static_cast<uint32_t>(music.size()));
    if (request)
    {
        REXLOG_INFO("Custom civilization probe: civilization {} {} greeting music, {} bytes", request->civilization, request->shortForm ? "later contact" : "first contact", music.size());
    }
    else
    {
        REXLOG_INFO("Custom civilization probe: civilization {} leader voice clip {}, {} bytes", voice->civilization, voice->code, music.size());
    }
}
