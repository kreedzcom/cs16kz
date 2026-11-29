BEGIN;
INSERT INTO game_server (name, access_key)
VALUES ('kz-e2e-server', decode(:'token', 'hex'));

INSERT INTO plugin_version (semver, checksum_linux, checksum_windows)
VALUES (:'version', decode(:'checksum', 'hex'), decode(:'checksum', 'hex'));

INSERT INTO map (name, type, length_tier, difficulty)
VALUES ('kz_e2e_first', 'climb', 2, 3),
       ('kz_e2e_second', 'bhop', 4, 7);
-- Keep the runner usable with companion checkouts from before the whitelist migration.
DO $body$
BEGIN
    IF to_regclass('map_revision') IS NOT NULL THEN
        INSERT INTO map_revision (map_name, bsp_sha256, bsp_crc32)
        VALUES ('kz_e2e_first', repeat('1', 64), 0), ('kz_e2e_second', repeat('2', 64), 0);
        UPDATE map SET active_bsp_sha256 = repeat('1', 64), approval_generation = '1e730711-e259-483f-b166-8402b03f8b4c'
        WHERE name = 'kz_e2e_first';
        UPDATE map SET active_bsp_sha256 = repeat('2', 64), approval_generation = '2e730711-e259-483f-b166-8402b03f8b4c'
        WHERE name = 'kz_e2e_second';
    END IF;
END
$body$;
COMMIT;
