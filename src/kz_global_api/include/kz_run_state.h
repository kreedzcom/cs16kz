#pragma once

#include <cstdint>

struct KzCaptureIntegrity
{
    bool incomplete = false;
    bool mark_incomplete()
    {
        const bool first = !incomplete;
        incomplete = true;
        return first;
    }
};

enum class KzRunState : uint8_t
{
    Idle,
    Recording,
    Paused,
    Finalizing,
};

template<class Packet, class Enqueue>
bool kz_accept_terminal(KzRunState& state, Packet& pending, const Packet& packet, Enqueue enqueue)
{
    if (state == KzRunState::Idle || state == KzRunState::Finalizing) return false;
    if (enqueue(packet))
    {
        state = KzRunState::Idle;
    }
    else
    {
        pending = packet;
        state = KzRunState::Finalizing;
    }
    return true;
}

template<class Packet, class Enqueue>
bool kz_flush_terminal(KzRunState& state, const Packet& pending, Enqueue enqueue)
{
    if (state != KzRunState::Finalizing) return true;
    if (!enqueue(pending)) return false;
    state = KzRunState::Idle;
    return true;
}

constexpr bool kz_run_accepts_events(KzRunState state)
{
    return state == KzRunState::Recording;
}

constexpr bool kz_run_can_pause(KzRunState state, bool first_frame_queued)
{
    return state == KzRunState::Recording && first_frame_queued;
}
