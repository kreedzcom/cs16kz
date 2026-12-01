#include "amxxmodule.h"
#include "kz_self_hash.h"

#include <cstdio>
#include <string>

#include "mbedtls/md5.h"

#if defined(_WIN32)
    #include <windows.h>
#else
    #include <dlfcn.h>
#endif

// Written once in OnAmxxAttach, before the WS thread starts; read-only afterwards.
static char g_module_checksum[33] = "";

static FILE* kz_open_own_module(std::string& path_out)
{
#if defined(_WIN32)
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&kz_self_hash_init), &module))
    {
        return nullptr;
    }
    wchar_t wpath[MAX_PATH * 4];
    const DWORD len = GetModuleFileNameW(module, wpath, static_cast<DWORD>(sizeof(wpath) / sizeof(wpath[0])));
    if (len == 0 || len >= sizeof(wpath) / sizeof(wpath[0]))
    {
        return nullptr;
    }
    char narrow[MAX_PATH * 4];
    if (WideCharToMultiByte(CP_UTF8, 0, wpath, -1, narrow, sizeof(narrow), nullptr, nullptr) > 0)
    {
        path_out = narrow;
    }
    return _wfopen(wpath, L"rb");
#else
    Dl_info info = {};
    if (!dladdr(reinterpret_cast<void*>(&kz_self_hash_init), &info) || !info.dli_fname || !info.dli_fname[0])
    {
        return nullptr;
    }
    path_out = info.dli_fname;
    return fopen(info.dli_fname, "rb");
#endif
}

bool kz_self_hash_init(void)
{
    g_module_checksum[0] = '\0';

    std::string path;
    FILE* fp = kz_open_own_module(path);
    if (!fp)
    {
        MF_Log("ERROR: Could not open the module binary to compute its checksum (%s).", path.empty() ? "path unknown" : path.c_str());
        return false;
    }

    mbedtls_md5_context ctx;
    mbedtls_md5_init(&ctx);

    bool ok = mbedtls_md5_starts(&ctx) == 0;
    unsigned char buffer[65536];
    while (ok)
    {
        const size_t n = fread(buffer, 1, sizeof(buffer), fp);
        if (n > 0 && mbedtls_md5_update(&ctx, buffer, n) != 0)
        {
            ok = false;
        }
        if (n < sizeof(buffer))
        {
            ok = ok && !ferror(fp);
            break;
        }
    }

    unsigned char digest[16];
    ok = ok && mbedtls_md5_finish(&ctx, digest) == 0;
    mbedtls_md5_free(&ctx);
    fclose(fp);

    if (!ok)
    {
        MF_Log("ERROR: Failed to compute the module checksum (%s).", path.c_str());
        return false;
    }

    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); ++i)
    {
        g_module_checksum[i * 2]     = hex[digest[i] >> 4];
        g_module_checksum[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    g_module_checksum[32] = '\0';
    return true;
}

const char* kz_module_checksum(void)
{
    return g_module_checksum;
}
