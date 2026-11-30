#include "krp_codec.h"

#include "zstd.h"
#include "zstd_errors.h"

namespace krp
{

const char* error_str(error e)
{
    switch (e)
    {
        case error::ok:                       return "ok";
        case error::bad_magic:                return "bad_magic";
        case error::bad_version:              return "bad_version";
        case error::truncated:                return "truncated";
        case error::corrupt_sections:         return "corrupt_sections";
        case error::first_frame_not_keyframe: return "first_frame_not_keyframe";
        case error::zstd_error:               return "zstd_error";
    }
    return "unknown";
}

error zstd_decompress(const uint8_t* src, size_t len, std::vector<uint8_t>& out)
{
    if (!src || len == 0)
    {
        return error::truncated;
    }

    const unsigned long long content_size = ZSTD_getFrameContentSize(src, len);
    if (content_size == ZSTD_CONTENTSIZE_ERROR || content_size == ZSTD_CONTENTSIZE_UNKNOWN)
    {
        return error::zstd_error;
    }
    if (content_size == 0 || content_size > KRP_MAX_DECOMPRESSED_BYTES)
    {
        return error::zstd_error;
    }

    out.resize(static_cast<size_t>(content_size));

    const size_t d_size = ZSTD_decompress(out.data(), out.size(), src, len);
    if (ZSTD_isError(d_size))
    {
        out.clear();
        return error::zstd_error;
    }
    out.resize(d_size);

    return error::ok;
}

error compress(const std::vector<uint8_t>& krpr, std::vector<uint8_t>& out, int level)
{
    const error herr = validate_header(krpr.data(), krpr.size());
    if (herr != error::ok)
    {
        return herr;
    }

    std::vector<uint8_t> columnar;
    const error rerr = build_columnar(krpr, columnar);
    if (rerr != error::ok)
    {
        return rerr;
    }

    const size_t max_dst_size = ZSTD_compressBound(columnar.size());
    out.resize(max_dst_size);

    const size_t compressed_size = ZSTD_compress(out.data(), max_dst_size, columnar.data(), columnar.size(), level);

    if (ZSTD_isError(compressed_size))
    {
        out.clear();
        return error::zstd_error;
    }
    out.resize(compressed_size);

    return error::ok;
}

error decompress(const std::vector<uint8_t>& krpz, std::vector<uint8_t>& out)
{
    std::vector<uint8_t> body;
    const error zerr = zstd_decompress(krpz.data(), krpz.size(), body);
    if (zerr != error::ok)
    {
        return zerr;
    }

    sections s;
    const error merr = map_sections(body.data(), body.size(), s);
    if (merr != error::ok)
    {
        return merr;
    }

    return build_rowmajor(s, out);
}

} /* namespace krp */
