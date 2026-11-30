#pragma once

constexpr int kz_playback_without_use(int buttons, int use)
{
    return buttons & ~use;
}
