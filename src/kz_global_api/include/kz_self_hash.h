#ifndef KZ_SELF_HASH_H
#define KZ_SELF_HASH_H

#include <cstdint>

// MD5 of the module binary (.so/.dll) as loaded from disk, computed once at attach.
// The API matches this against the registered checksum_linux/checksum_windows.
extern bool kz_self_hash_init(void);

// 32 lowercase hex chars, or "" if hashing failed (the API then rejects HELLO).
extern const char* kz_module_checksum(void);

#endif
