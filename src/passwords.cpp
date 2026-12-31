#include "passwords.h"

#include "secrets.h"

#include <windows.h>

#include <bcrypt.h>

#include <fstream>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace rl {

namespace {

std::string hex_lower(const UCHAR *digest, ULONG n)
{
    static const char *hex = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (ULONG i = 0; i < n; ++i) {
        out += hex[digest[i] >> 4];
        out += hex[digest[i] & 15];
    }
    return out;
}

bool sha256_stream(HANDLE file, std::string &in_str, std::string &out_hex)
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        return false;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = false;
    if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
        UCHAR buf[65536];
        DWORD got = 0;
        ok = true;
        if (!in_str.empty()) {
            ok = BCryptHashData(h, reinterpret_cast<PUCHAR>(in_str.data()), static_cast<ULONG>(in_str.size()), 0) == 0;
        } else {
            for (;;) {
                if (!ReadFile(file, buf, sizeof(buf), &got, nullptr)) {
                    ok = false;
                    break;
                }
                if (got == 0)
                    break;
                if (BCryptHashData(h, buf, got, 0) != 0) {
                    ok = false;
                    break;
                }
            }
        }
        UCHAR digest[32];
        if (ok && BCryptFinishHash(h, digest, sizeof(digest), 0) == 0) {
            out_hex = hex_lower(digest, 32);
            ok = true;
        } else {
            ok = false;
        }
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

} // namespace

std::string random_hex(size_t nbytes)
{
    if (nbytes == 0)
        return {};
    std::vector<UCHAR> bytes(nbytes);
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(nbytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        return {};
    return hex_lower(bytes.data(), static_cast<ULONG>(nbytes));
}

std::string sha256_hex(const std::string &data)
{
    std::string hex;
    sha256_stream(nullptr, const_cast<std::string &>(data), hex);
    return hex;
}

std::string sha256_file_hex(const std::string &path)
{
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 1)
        return {};
    std::wstring w(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), wlen);
    HANDLE f = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return {};
    std::string hex, dummy;
    sha256_stream(f, dummy, hex);
    CloseHandle(f);
    return hex;
}

std::string pbkdf2_sha256_raw(const std::string &password, const std::string &salt, int iterations)
{
    if (iterations <= 0)
        return {};
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0)
        return {};
    UCHAR out[32] {};
    NTSTATUS st = BCryptDeriveKeyPBKDF2(alg, reinterpret_cast<PUCHAR>(const_cast<char *>(password.data())),
                                        static_cast<ULONG>(password.size()),
                                        reinterpret_cast<PUCHAR>(const_cast<char *>(salt.data())),
                                        static_cast<ULONG>(salt.size()), static_cast<ULONGLONG>(iterations),
                                        out, sizeof(out), 0);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (st != 0)
        return {};
    return std::string(reinterpret_cast<const char *>(out), sizeof(out));
}

std::string pbkdf2_sha256_b64(const std::string &password, const std::string &salt, int iterations)
{
    return base64_encode(pbkdf2_sha256_raw(password, salt, iterations));
}

bool constant_time_equals(const std::string &a, const std::string &b)
{
    const size_t n = (std::max)(a.size(), b.size());
    volatile unsigned char diff = static_cast<unsigned char>(a.size() ^ b.size());
    for (size_t i = 0; i < n; ++i) {
        const unsigned char x = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
        const unsigned char y = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
        diff |= static_cast<unsigned char>(x ^ y);
    }
    return diff == 0;
}

} // namespace rl
