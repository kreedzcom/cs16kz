#ifndef KRP_RUN_TIME_H
#define KRP_RUN_TIME_H

#include <cstdint>
#include <optional>

inline std::optional<uint32_t> krp_run_time_ms(float seconds)
{
    const float milliseconds = seconds * 1000.0f;
    // Both comparisons must be true, so NaN and infinities are rejected too.
    if (!(milliseconds >= 0.0f && milliseconds < 0x1p32f))
    {
        return std::nullopt;
    }
    return static_cast<uint32_t>(milliseconds);
}

#endif
