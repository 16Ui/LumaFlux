#pragma once

namespace LFMetrics
{
    // Game thread. Start after registering r.LumaFluxGI.Diagnostics.
    void Start();
    void Stop();

    // Latest complete Lumen packet in ms, retained for at most one second.
    // Returns -1 when disabled, missing or stale. Editor redraws can be sparse,
    // so the game-thread end-frame hook also refreshes r.LumaFluxGI.Stats.GIms.
    // GPU 0 inclusive Busy times summed across Graphics0 and Compute0 can overlap.
    float ReadGI();
}
