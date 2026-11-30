#pragma once

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <string>

template<class Writer, class Closer>
bool kz_publish_replay(const std::filesystem::path& target, Writer write, Closer close)
{
    static std::atomic<unsigned long long> sequence{0};
    auto temporary = target;
    temporary += ".part." + std::to_string(++sequence);
    FILE* file = std::fopen(temporary.string().c_str(), "wbx");
    if (!file) return false;

    const bool written = write(file);
    const bool flushed = std::fflush(file) == 0;
    const bool closed = close(file) == 0;
    std::error_code ec;
    if (written && flushed && closed)
    {
        std::filesystem::rename(temporary, target, ec);
        if (!ec) return true;
    }
    std::filesystem::remove(temporary, ec);
    return false;
}
