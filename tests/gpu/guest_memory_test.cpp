// guest_memory: the guarded host copy that tiling restore and the developer probes
// read guest memory through.

#include "gpu/guest_d3d/guest_memory.h"
#include "gpu/guest_d3d/shadow_record.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#if defined(_WIN32)
#include <windows.h>
#endif

using namespace rerevved::gpu::guest_d3d;

namespace
{

void testGuardedCopy()
{
    std::array<std::uint8_t, 8> source{ 1, 2, 3, 4, 5, 6, 7, 8 };
    std::array<std::uint8_t, 8> target{};
    UNSCOPED_INFO("a readable copy lands");
    REQUIRE((CopyGuestGuarded(target.data(), source.data(), source.size()) && target == source));
#if defined(_WIN32)
    // A page decommitted after the access query: the copy fails and the process survives.
    auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS));
    UNSCOPED_INFO("the test page");
    REQUIRE(page != nullptr);
    target = {};
    UNSCOPED_INFO("a no-access page fails the copy");
    REQUIRE(!CopyGuestGuarded(target.data(), page, target.size()));
    UNSCOPED_INFO("an unmapped address fails the copy");
    REQUIRE(!CopyGuestGuarded(target.data(), reinterpret_cast<const void*>(16), target.size()));
    UNSCOPED_INFO("the test page is released");
    REQUIRE(VirtualFree(page, 0, MEM_RELEASE) != 0);
    UNSCOPED_INFO("a readable copy still lands after a fault");
    REQUIRE((CopyGuestGuarded(target.data(), source.data(), source.size()) && target == source));
#endif
}

#if defined(_WIN32)
void* raiseInPageError(void*, const void*, std::size_t)
{
    RaiseException(EXCEPTION_IN_PAGE_ERROR, 0, 0, nullptr);
    return nullptr;
}

void* raiseOther(void*, const void*, std::size_t)
{
    RaiseException(0xE0001234, 0, 0, nullptr);
    return nullptr;
}

bool otherPassesThrough()
{
    std::uint8_t target = 0;
    __try
    {
        CopyGuestGuardedWith(&raiseOther, &target, &target, 1);
        return false;
    }
    __except (GetExceptionCode() == 0xE0001234 ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        return true;
    }
}
#endif

void testGuardedCopySeam()
{
#if defined(_WIN32)
    std::uint8_t target = 0;
    // A file-backed page that fails to load raises an in-page error, not an access violation.
    UNSCOPED_INFO("an in-page error fails the copy");
    REQUIRE(!CopyGuestGuardedWith(&raiseInPageError, &target, &target, 1));
    // Only those two faults are swallowed.
    UNSCOPED_INFO("another exception is not swallowed");
    REQUIRE(otherPassesThrough());
#endif
}

#if defined(_WIN32)
void* faultAccessViolation(void*, const void*, std::size_t)
{
    RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    return nullptr;
}
#endif
void testGuardedFaultsAfterQuery()
{
#if defined(_WIN32)
    std::uint8_t byte = 0;
    UNSCOPED_INFO("access violation is unreadable");
    REQUIRE(!CopyGuestGuardedWith(faultAccessViolation, &byte, &byte, 1));
#endif
}

void sumBytes(void* context, const void* source)
{
    auto*       sum   = static_cast<std::uint32_t*>(context);
    const auto* bytes = static_cast<const std::uint8_t*>(source);
    for (std::size_t i = 0; i < 8; ++i)
        *sum += bytes[i];
}

#if defined(_WIN32)
void raiseOtherCall(void*, const void*)
{
    RaiseException(0xE0001234, 0, 0, nullptr);
}

bool otherCallPassesThrough()
{
    __try
    {
        GuestGuardedCall(&raiseOtherCall, nullptr, nullptr);
        return false;
    }
    __except (GetExceptionCode() == 0xE0001234 ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        return true;
    }
}
#endif

void testGuardedCall()
{
    const std::array<std::uint8_t, 8> source{ 1, 2, 3, 4, 5, 6, 7, 8 };
    std::uint32_t                     sum = 0;
    UNSCOPED_INFO("a readable call runs over the source");
    REQUIRE((GuestGuardedCall(&sumBytes, &sum, source.data()) && sum == 36));
#if defined(_WIN32)
    auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS));
    UNSCOPED_INFO("the test page");
    REQUIRE(page != nullptr);
    sum = 0;
    UNSCOPED_INFO("a read of a no-access page fails the call, and the process survives");
    REQUIRE((!GuestGuardedCall(&sumBytes, &sum, page) && sum == 0));
    UNSCOPED_INFO("a read of an unmapped address fails the call");
    REQUIRE(!GuestGuardedCall(&sumBytes, &sum, reinterpret_cast<const void*>(16)));
    UNSCOPED_INFO("the test page is released");
    REQUIRE(VirtualFree(page, 0, MEM_RELEASE) != 0);
    UNSCOPED_INFO("a readable call still runs after a fault");
    REQUIRE((GuestGuardedCall(&sumBytes, &sum, source.data()) && sum == 36));
    UNSCOPED_INFO("another exception is not swallowed");
    REQUIRE(otherCallPassesThrough());
#endif
}

void buildRecord(void* context, const void* source)
{
    BuildShadowRecord(ShadowView(static_cast<const std::uint8_t*>(source), kShadowBytes), false, *static_cast<ShadowRecord*>(context));
}

// A shadow record built over guest bytes in the guarded call equals the one built from a copy, and a
// page that goes away under the build fails the call.
void testGuardedRecordBuild()
{
    std::array<std::uint8_t, kShadowBytes> shadow{};
    for (std::size_t i = 0; i < shadow.size(); ++i)
        shadow[i] = static_cast<std::uint8_t>(i * 7 + 3);
    // Dirty qwords with a few bits, as the guest stores them (big-endian).
    for (std::size_t i = 0; i < 0x28; ++i)
        shadow[i] = (i % 8 == 7) ? 0x15 : 0;
    ShadowRecord direct, copied;
    BuildShadowRecord(shadow, false, copied);
    UNSCOPED_INFO("a readable shadow builds the same record in the guarded call");
    REQUIRE((GuestGuardedCall(&buildRecord, &direct, shadow.data()) && direct.used == copied.used && direct.selectedBytes == copied.selectedBytes &&
             std::equal(direct.storage.begin(), direct.storage.begin() + direct.used, copied.storage.begin())));
#if defined(_WIN32)
    // The shadow's last bytes lie on a page that is not readable.
    auto* pages = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4 * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    UNSCOPED_INFO("the test pages");
    REQUIRE(pages != nullptr);
    DWORD old = 0;
    // The shadow ends with the fourth page, which is then taken away.
    const std::uint8_t* const shadowAt = pages + 4 * 4096 - kShadowBytes;
    UNSCOPED_INFO("the last page is protected");
    REQUIRE(VirtualProtect(pages + 3 * 4096, 4096, PAGE_NOACCESS, &old) != 0);
    ShadowRecord faulted;
    UNSCOPED_INFO("a fault in the build fails the call, and the process survives");
    REQUIRE(!GuestGuardedCall(&buildRecord, &faulted, shadowAt));
    UNSCOPED_INFO("a build is possible again afterwards");
    REQUIRE((GuestGuardedCall(&buildRecord, &faulted, shadow.data()) && faulted.used == copied.used));
    UNSCOPED_INFO("the test pages are released");
    REQUIRE(VirtualFree(pages, 0, MEM_RELEASE) != 0);
#endif
}

} // namespace

TEST_CASE("guest_memory", "[ctest][guest-memory][timeout-60]")
{
    testGuardedCopy();
    testGuardedCopySeam();
    testGuardedFaultsAfterQuery();
    testGuardedCall();
    testGuardedRecordBuild();
}
