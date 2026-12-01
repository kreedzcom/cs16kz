#include "krp_codec.h"

#include <cstring>

namespace krp
{

error validate_header(const uint8_t* buf, size_t len)
{
    if (!buf || len < sizeof(krp_header))
    {
        return error::truncated;
    }

    krp_header header;
    memcpy(&header, buf, sizeof(header));

    if (header.magic != KRP_MAGIC)
    {
        return error::bad_magic;
    }
    if (header.version != KRP_CURRENT_VERSION)
    {
        return error::bad_version;
    }
    if (!std::memchr(header.player.name, 0, sizeof(header.player.name)) ||
        !std::memchr(header.player.steamid, 0, sizeof(header.player.steamid)) ||
        !std::memchr(header.map.name, 0, sizeof(header.map.name)))
    {
        return error::corrupt_sections;
    }
    return error::ok;
}

}
