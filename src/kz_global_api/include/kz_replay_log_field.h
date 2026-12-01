#ifndef KZ_REPLAY_LOG_FIELD_H
#define KZ_REPLAY_LOG_FIELD_H

#include <cstddef>
#include <string>

// Replay headers can come from a download. Keep fields bounded and on one log line.
template <std::size_t N>
std::string kz_replay_log_field(const char (&field)[N])
{
    static constexpr char hex[] = "0123456789abcdef";
    std::string text;
    for (unsigned char byte : field)
    {
        if (byte == 0)
        {
            break;
        }
        if (byte >= 0x20 && byte <= 0x7e)
        {
            if (byte == '\\')
            {
                text += '\\';
            }
            text += static_cast<char>(byte);
        }
        else
        {
            text += "\\x";
            text += hex[byte >> 4];
            text += hex[byte & 0x0f];
        }
    }
    return text;
}

#endif
