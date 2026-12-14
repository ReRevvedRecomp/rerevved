#include "gpu/diagnostics/thread_pc_sampler.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <windows.h>

namespace
{

using rerevved::gpu::ThreadPcSampler;

std::string readAll(const std::filesystem::path& path)
{
    std::ifstream     in(path, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

std::atomic<std::uint64_t> g_sink{ 0 };

__declspec(noinline) std::uint64_t spinLeaf(const std::atomic<bool>& stop)
{
    std::uint64_t x = 1;
    while (!stop.load(std::memory_order_relaxed))
        x = x * 6364136223846793005ull + 1442695040888963407ull;
    return x;
}

// Each level does work after its call so no level becomes a tail call.
__declspec(noinline) std::uint64_t chainD(const std::atomic<bool>& stop)
{
    const auto r = spinLeaf(stop);
    g_sink.fetch_add(r + 4);
    return r;
}

__declspec(noinline) std::uint64_t chainC(const std::atomic<bool>& stop)
{
    const auto r = chainD(stop);
    g_sink.fetch_add(r + 3);
    return r;
}

__declspec(noinline) std::uint64_t chainB(const std::atomic<bool>& stop)
{
    const auto r = chainC(stop);
    g_sink.fetch_add(r + 2);
    return r;
}

__declspec(noinline) std::uint64_t chainA(const std::atomic<bool>& stop)
{
    const auto r = chainB(stop);
    g_sink.fetch_add(r + 1);
    return r;
}

// Module-relative range of a function, looking through an incremental-link thunk.
std::pair<std::uint64_t, std::uint64_t> functionRange(std::uint64_t (*fn)(const std::atomic<bool>&))
{
    auto address = reinterpret_cast<const unsigned char*>(fn);
    if (address[0] == 0xE9)
        address += 5 + *reinterpret_cast<const std::int32_t*>(address + 1);
    DWORD64    base  = 0;
    const auto entry = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(address), &base, nullptr);
    REQUIRE(entry != nullptr);
    return { entry->BeginAddress, entry->EndAddress };
}

std::vector<std::string> lines(const std::string& text)
{
    std::vector<std::string> out;
    std::istringstream       in(text);
    for (std::string line; std::getline(in, line);)
        out.push_back(line);
    return out;
}

// Samples a thread spinning in the chain for a while, then writes samples and stacks.
void sampleChain(ThreadPcSampler& sampler, std::size_t maxFrames)
{
    if (maxFrames)
        sampler.EnableStacks(maxFrames);
    std::atomic<bool>          stop{ false };
    std::atomic<std::uint32_t> id{ 0 };
    std::thread                worker([&]
                                      {
                           id.store(GetCurrentThreadId());
                           chainA(stop);
                                      });
    while (!id.load())
        Sleep(1);
    sampler.Retarget(id.load());
    Sleep(300);
    sampler.EndWindow(true);
    stop.store(true);
    worker.join();
}

} // namespace

TEST_CASE("thread_pc_sampler_stacks", "[ctest][thread-pc-sampler][timeout-60]")
{
    const auto folder = std::filesystem::temp_directory_path() / std::format("thread_pc_sampler_stacks_{}", GetCurrentProcessId());
    std::filesystem::create_directories(folder);
    char exe[MAX_PATH]{};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const auto moduleName = std::filesystem::path(exe).filename().string();

    const std::regex sampleHeader(R"(kept=\d+ discarded=\d+ dropped=\d+ period_us=2000)");
    const std::regex sampleRow(R"((build|other) \S+ [0-9a-f]+ \d+)");

    SECTION("stacks on")
    {
        ThreadPcSampler sampler;
        sampleChain(sampler, 48);
        const auto samplesPath = folder / "samples_on.txt";
        const auto stacksPath  = folder / "stacks_on.txt";
        REQUIRE(sampler.Write(samplesPath));
        REQUIRE(sampler.WriteStacks(stacksPath));

        const auto samples = lines(readAll(samplesPath));
        REQUIRE(samples.size() > 1);
        CHECK(std::regex_match(samples[0], sampleHeader));
        for (std::size_t i = 1; i < samples.size(); ++i)
            CHECK(std::regex_match(samples[i], sampleRow));

        const auto text = readAll(stacksPath);
        UNSCOPED_INFO(text);
        if (const char* keep = std::getenv("REREVVED_TEST_STACKS_OUT"))
            std::filesystem::copy_file(stacksPath, keep, std::filesystem::copy_options::overwrite_existing);
        const auto rows = lines(text);
        REQUIRE(rows.size() > 1);
        REQUIRE(rows[0].starts_with("stacks kept="));

        const auto [beginA, endA] = functionRange(chainA);
        std::uint64_t total = 0, withCaller = 0, leafInModule = 0;
        for (std::size_t i = 1; i < rows.size(); ++i)
        {
            std::istringstream in(rows[i]);
            std::uint64_t      count = 0;
            std::string        stack;
            in >> count >> stack;
            total += count;
            bool               first = true, hasCaller = false;
            std::istringstream frames(stack);
            for (std::string frame; std::getline(frames, frame, ';'); first = false)
            {
                const auto plus = frame.rfind('+');
                REQUIRE(plus != std::string::npos);
                const auto offset = std::stoull(frame.substr(plus + 1), nullptr, 16);
                if (first && frame.substr(0, plus) == moduleName)
                    leafInModule += count;
                if (frame.substr(0, plus) == moduleName && offset >= beginA && offset < endA)
                    hasCaller = true;
            }
            if (hasCaller)
                withCaller += count;
        }
        REQUIRE(total >= 20);
        CHECK(leafInModule * 2 > total);
        CHECK(withCaller * 2 > total);
    }

    SECTION("stacks off")
    {
        ThreadPcSampler sampler;
        sampleChain(sampler, 0);
        const auto samplesPath = folder / "samples_off.txt";
        const auto stacksPath  = folder / "stacks_off.txt";
        REQUIRE(sampler.Write(samplesPath));
        CHECK_FALSE(sampler.WriteStacks(stacksPath));
        CHECK_FALSE(std::filesystem::exists(stacksPath));

        const auto samples = lines(readAll(samplesPath));
        REQUIRE(samples.size() > 1);
        CHECK(std::regex_match(samples[0], sampleHeader));
        for (std::size_t i = 1; i < samples.size(); ++i)
            CHECK(std::regex_match(samples[i], sampleRow));
    }

    std::filesystem::remove_all(folder);
}

TEST_CASE("thread_pc_sampler", "[ctest][thread-pc-sampler][timeout-60]")
{
    const auto folder = std::filesystem::temp_directory_path() / std::format("thread_pc_sampler_{}", GetCurrentProcessId());
    std::filesystem::create_directories(folder);

    ThreadPcSampler            sampler;
    std::atomic<bool>          inside{ false }, done{ false };
    std::atomic<std::uint32_t> id{ 0 };
    std::thread                worker([&]
                                      {
                           id.store(GetCurrentThreadId());
                           while (!done.load())
                           {
                               ThreadPcSampler::BuildScope scope(inside.load() ? &sampler : nullptr);
                               Sleep(1);
                           }
                                      });
    while (!id.load())
        Sleep(1);
    sampler.Retarget(id.load());

    Sleep(100);
    sampler.EndWindow(false);
    inside.store(true);
    Sleep(150);
    sampler.EndWindow(true);
    done.store(true);
    worker.join();

    const auto path = folder / "samples.txt";
    REQUIRE(sampler.Write(path));
    const auto text = readAll(path);
    UNSCOPED_INFO(text);
    UNSCOPED_INFO("the first window is discarded, the second is tallied and tagged");
    REQUIRE((text.starts_with("kept=") && text.find(" discarded=0 ") == std::string::npos && text.find(" dropped=0 ") != std::string::npos));
    REQUIRE(text.find("\nbuild ") != std::string::npos);

    std::filesystem::remove_all(folder);
}

namespace
{

thread_local std::atomic<std::uint8_t> g_sampleTag{ 0 };

} // namespace

TEST_CASE("thread_pc_sampler_tag", "[ctest][thread-pc-sampler][timeout-60]")
{
    const auto folder = std::filesystem::temp_directory_path() / std::format("thread_pc_sampler_tag_{}", GetCurrentProcessId());
    std::filesystem::create_directories(folder);

    ThreadPcSampler sampler;
    sampler.EnableTag(g_sampleTag, { "none", "first", "second", "third" });
    std::atomic<bool>          stop{ false };
    std::atomic<std::uint32_t> id{ 0 };
    std::thread                worker([&]
                                      {
                           g_sampleTag.store(2);
                           id.store(GetCurrentThreadId());
                           spinLeaf(stop);
                                      });
    while (!id.load())
        Sleep(1);
    sampler.Retarget(id.load());
    Sleep(300);
    sampler.EndWindow(true);
    stop.store(true);
    worker.join();

    const auto path = folder / "samples.txt";
    REQUIRE(sampler.Write(path));
    const auto text = readAll(path);
    UNSCOPED_INFO(text);
    const auto rows = lines(text);
    REQUIRE(rows.size() > 1);
    CHECK(rows[0].ends_with(" tags=none,first,second,third"));
    // The worker holds tag 2 for the whole run, so every sampled row says so.
    const std::regex row(R"((build|other) \S+ [0-9a-f]+ \d+ 2)");
    for (std::size_t i = 1; i < rows.size(); ++i)
        CHECK(std::regex_match(rows[i], row));

    std::filesystem::remove_all(folder);
}
