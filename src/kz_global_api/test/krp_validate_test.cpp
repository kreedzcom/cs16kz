#include "krp_codec.h"
#include "krp_run_time.h"
#include "krp_start_events.h"
#include "kz_replay_log_field.h"

#include <cstring>
#include <limits>
#include <vector>

static int g_failures = 0;

static void expect(bool cond)
{
    if (!cond)
    {
        ++g_failures;
    }
}

static void expect_error(krp::error got, krp::error expected)
{
    if (got != expected)
    {
        ++g_failures;
    }
}

/* Row-major capture: keyframe (all-0xFF mask, byte i = i + 1), checkpoint event,
 * then a delta flipping byte 0 and the frame's last byte. */
static std::vector<uint8_t> make_krpr(uint64_t version)
{
    const size_t frame_size = krp_frame_size(version);

    krp_header header = {};
    header.magic   = KRP_MAGIC;
    header.version = version;
    header.run_time_ms = version == 2 ? 12345 : 0;

    std::vector<uint8_t> raw(sizeof(header));
    memcpy(raw.data(), &header, sizeof(header));

    raw.push_back(KRP_FRAMETYPE_KEYFRAME);
    raw.insert(raw.end(), sizeof(krp_mask), 0xFF);
    for (size_t i = 0; i < frame_size; ++i)
    {
        raw.push_back(static_cast<uint8_t>(i + 1));
    }

    raw.push_back(KRP_FRAMETYPE_EVENT);
    raw.push_back(KRP_EVENT_CHECKPOINT);

    uint8_t mask[sizeof(krp_mask)] = {0};
    mask[0] |= 1u;
    mask[(frame_size - 1) / 8] |= static_cast<uint8_t>(1u << ((frame_size - 1) & 7));
    raw.push_back(KRP_FRAMETYPE_DELTA);
    raw.insert(raw.end(), mask, mask + sizeof(mask));
    raw.push_back(0x80);  /* byte 0 */
    raw.push_back(0x40);  /* last byte */
    return raw;
}

static void check_version_roundtrip(uint64_t version)
{
    const size_t frame_size = krp_frame_size(version);
    const std::vector<uint8_t> raw = make_krpr(version);

    std::vector<uint8_t> columnar;
    expect_error(krp::build_columnar(raw, columnar), krp::error::ok);

    krp::sections s;
    expect_error(krp::map_sections(columnar.data(), columnar.size(), s), krp::error::ok);
    expect(s.frame_size == frame_size);
    expect(s.num_frames == 2);
    expect(s.header->size_data == frame_size + 2);
    expect(s.header->run_time_ms == (version == 2 ? 12345u : 0u));

    std::vector<krp_frame> frames;
    std::vector<uint8_t> events;
    krp::for_each_record(s,
        [&](size_t, uint8_t, const krp_frame& f) { frames.push_back(f); },
        [&](size_t, uint8_t e) { events.push_back(e); });

    expect(frames.size() == 2);
    expect(events == std::vector<uint8_t>{KRP_EVENT_CHECKPOINT});
    if (frames.size() == 2)
    {
        const uint8_t* key   = reinterpret_cast<const uint8_t*>(&frames[0]);
        const uint8_t* delta = reinterpret_cast<const uint8_t*>(&frames[1]);
        for (size_t i = 0; i < sizeof(krp_frame); ++i)
        {
            /* Bytes past a v1 frame (gametime/realtime) must read as zero. */
            expect(key[i] == (i < frame_size ? static_cast<uint8_t>(i + 1) : 0));
        }
        expect(delta[0] == (1 ^ 0x80));
        expect(delta[frame_size - 1] == (static_cast<uint8_t>(frame_size) ^ 0x40));
        if (version == 1)
        {
            expect(frames[0].glb.gametime == 0.0f && frames[0].glb.realtime == 0);
        }
    }

    std::vector<uint8_t> restored;
    expect_error(krp::build_rowmajor(s, restored), krp::error::ok);
    expect(restored == raw);
}

int run_krp_validate_tests(void)
{
    g_failures = 0;

    expect_error(krp::validate_header(nullptr, 0), krp::error::truncated);

    uint8_t truncated[8] = {0};
    expect_error(krp::validate_header(truncated, sizeof(truncated)), krp::error::truncated);

    krp_header bad_magic = {};
    bad_magic.magic   = 0;
    bad_magic.version = KRP_CURRENT_VERSION;
    expect_error(krp::validate_header(reinterpret_cast<const uint8_t*>(&bad_magic), sizeof(bad_magic)),
        krp::error::bad_magic);

    krp_header bad_version = {};
    bad_version.magic   = KRP_MAGIC;
    bad_version.version = 99;
    expect_error(krp::validate_header(reinterpret_cast<const uint8_t*>(&bad_version), sizeof(bad_version)),
        krp::error::bad_version);

    krp_header valid = {};
    valid.magic   = KRP_MAGIC;
    valid.version = KRP_CURRENT_VERSION;
    expect_error(krp::validate_header(reinterpret_cast<const uint8_t*>(&valid), sizeof(valid)), krp::error::ok);

    auto check_string = [&](auto& field) {
        std::memset(field, 'a', sizeof(field));
        expect_error(krp::validate_header(reinterpret_cast<const uint8_t*>(&valid), sizeof(valid)), krp::error::corrupt_sections);
        field[sizeof(field) - 1] = '\0';
        expect_error(krp::validate_header(reinterpret_cast<const uint8_t*>(&valid), sizeof(valid)), krp::error::ok);
    };
    check_string(valid.player.name);
    check_string(valid.player.steamid);
    check_string(valid.map.name);

    /* Supported versions: 1 (legacy, read-only) and 2 (current). */
    expect(KRP_CURRENT_VERSION == 2);
    for (uint64_t version = 0; version <= 3; ++version)
    {
        krp_header h = {};
        h.magic   = KRP_MAGIC;
        h.version = version;
        const bool supported = version == 1 || version == 2;
        expect_error(krp::validate_header(reinterpret_cast<const uint8_t*>(&h), sizeof(h)),
            supported ? krp::error::ok : krp::error::bad_version);
    }
    expect(krp_frame_size(1) == 112 && krp_frame_size(2) == 124 && krp_frame_size(3) == 0);

    check_version_roundtrip(1);
    check_version_roundtrip(2);

    expect(krp_run_time_ms(12.34575f) == 12345u);
    expect(krp_run_time_ms(0.0f) == 0u);
    expect(krp_run_time_ms(4294967.0f) == 4294967040u);
    expect(!krp_run_time_ms(-0.25f));
    expect(!krp_run_time_ms(std::numeric_limits<float>::quiet_NaN()));
    expect(!krp_run_time_ms(std::numeric_limits<float>::infinity()));
    expect(!krp_run_time_ms(std::numeric_limits<float>::max()));
    expect(!krp_run_time_ms(4294967.5f));

    expect(kz_replay_log_field("KZ Club") == "KZ Club");
    expect(kz_replay_log_field("KZ\0hidden") == "KZ");
    expect(kz_replay_log_field("KZ\r\n\t\x1b\x7f\\") == "KZ\\x0d\\x0a\\x09\\x1b\\x7f\\\\");
    expect(kz_replay_log_field("\xc3\xa9") == "\\xc3\\xa9");
    const char unterminated[] = {'K', 'Z'};
    expect(kz_replay_log_field(unterminated) == "KZ");

    KrpStartEvents start;
    expect(!start.has_frame);
    expect(start.defer_until_keyframe(KRP_EVENT_GOCHECK));
    start.reset();
    expect(!start.has_frame && start.deferred.empty());
    expect(start.defer_until_keyframe(KRP_EVENT_CHECKPOINT));
    expect(start.defer_until_keyframe(KRP_EVENT_GOCHECK));

    std::vector<uint8_t> written;
    start.after_keyframe([&](uint8_t event) { written.push_back(event); });
    start.after_keyframe([&](uint8_t event) { written.push_back(event); });
    expect(start.has_frame);
    expect(written == std::vector<uint8_t>{KRP_EVENT_CHECKPOINT, KRP_EVENT_GOCHECK});
    expect(!start.defer_until_keyframe(KRP_EVENT_CHECKPOINT));

    return g_failures;
}
