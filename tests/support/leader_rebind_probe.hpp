#pragma once

#include "gpu/guest_d3d/scene_draw_adapter.h"

#include <functional>
#include <utility>

namespace rerevved::tests
{

// Runs a function at the phases of a leader rebind (SetSceneCorpusLeaderRebindHook) for its lifetime.
class RebindProbe
{
public:
    explicit RebindProbe(std::function<void(int)> action)
    : act(std::move(action))
    {
        current = this;
        gpu::guest_d3d::SetSceneCorpusLeaderRebindHook(+[](int phase)
                                                       {
                                                           if (current)
                                                               current->act(phase);
                                                       });
    }

    ~RebindProbe()
    {
        gpu::guest_d3d::SetSceneCorpusLeaderRebindHook(nullptr);
        current = nullptr;
    }

    RebindProbe(const RebindProbe&)            = delete;
    RebindProbe& operator=(const RebindProbe&) = delete;

private:
    static inline RebindProbe* current = nullptr;
    std::function<void(int)>   act;
};

} // namespace rerevved::tests
