#pragma once

// Completion doubles for the draw-run ledger tests: a sink that accepts every
// write and a draw completion that has flushed everything.

#include "gpu/completion/completion_ledger.h"

#include <cstdint>
#include <optional>

namespace rerevved::tests::ledger_draw_run
{

struct NullSink final : rerevved::gpu::completion::IGuestProgressSink
{
    bool WritePhysical(std::uint32_t, std::uint32_t) override
    {
        return true;
    }

    std::optional<std::uint32_t> ReadPhysical(std::uint32_t) override
    {
        return 0;
    }

    rerevved::gpu::completion::InterruptResult RaiseCallbackInterrupt(std::uint32_t) override
    {
        return rerevved::gpu::completion::InterruptResult::Raised;
    }
};

struct NullDraws final : rerevved::gpu::completion::IDrawCompletion
{
    rerevved::gpu::completion::DrawFlush FlushThrough(std::uint64_t) override
    {
        return { 1, false, {} };
    }

    std::uint64_t Completed() const override
    {
        return 0;
    }
};

} // namespace rerevved::tests::ledger_draw_run
