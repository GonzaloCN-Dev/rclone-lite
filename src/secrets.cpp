#include "secrets.h"

#include <windows.h>

#include <wincrypt.h>

#include <cctype>

#pragma comment(lib, "crypt32.lib")

namespace rl {

namespace {

constexpr BYTE kEntropy[] = { 'R', 'c', 'l', 'o', 'n', 'e', 'L', 'i', 't', 'e', '.', 'v', '1' };

bool ci_prefix_at(const std::string &s, size_t pos, const char *prefix)
{
    const size_t n = std::char_traits<char>::length(prefix);
    if (pos + n > s.size())
        return false;
    for (size_t i = 0; i < n; ++i)
        if (std::tolower(static_cast<unsigned char>(s[pos + i])) != std::tolower(static_cast<unsigned char>(prefix[i])))
            return false;
    return true;
}

bool word_boundary_before(const std::string &s, size_t pos)
{
    if (pos == 0)
        return true;
    const unsigned char prev = static_cast<unsigned char>(s[pos - 1]);
    return !(std::isalnum(prev) || prev == '_');
}

bool is_secret_key_name(std::string key)
{
    for (auto &c : key)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static const char *needles[] = { "password", "pass", "token", "secret", "access_key", "api_key" };
    for (const char *n : needles)
        if (key.find(n) != std::string::npos)
            return true;
    return false;
}

size_t skip_value_end(const std::string &s, size_t i)
{
    while (i < s.size()) {
        const char c = s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '&' || c == '"' || c == '\'')
            break;
        ++i;
    }
    return i;
}

} // namespace

std::string base64_encode(const std::string &data)
{
    if (data.empty())
        return {};
    DWORD len = 0;
    if (!CryptBinaryToStringA(reinterpret_cast<const BYTE *>(data.data()), static_cast<DWORD>(data.size()),
                              CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &len) || len == 0)
        return {};
    std::string out(len, '\0');
    if (!CryptBinaryToStringA(reinterpret_cast<const BYTE *>(data.data()), static_cast<DWORD>(data.size()),
                              CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &len))
        return {};
    while (!out.empty() && (out.back() == '\0' || out.back() == '\r' || out.back() == '\n'))
        out.pop_back();
    return out;
}

std::optional<std::string> base64_decode(const std::string &b64)
{
    if (b64.empty() || b64.size() % 4 != 0)
        return std::nullopt;
    for (unsigned char c : b64) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '='))
            return std::nullopt;
    }
    DWORD len = 0;
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, nullptr, &len, nullptr,
                              nullptr) || len == 0)
        return std::nullopt;
    std::string out(len, '\0');
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64,
                              reinterpret_cast<BYTE *>(out.data()), &len, nullptr, nullptr))
        return std::nullopt;
    out.resize(len);
    return out;
}

std::string dpapi_protect(const std::string &plain)
{
    if (plain.empty())
        return {};
    DATA_BLOB in { static_cast<DWORD>(plain.size()), reinterpret_cast<BYTE *>(const_cast<char *>(plain.data())) };
    DATA_BLOB entropy { static_cast<DWORD>(sizeof(kEntropy)), const_cast<BYTE *>(kEntropy) };
    DATA_BLOB out {};
    if (!CryptProtectData(&in, L"RcloneLite", &entropy, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out))
        return {};
    std::string res = base64_encode(std::string(reinterpret_cast<const char *>(out.pbData), out.cbData));
    LocalFree(out.pbData);
    return res;
}

std::optional<std::string> dpapi_unprotect(const std::string &b64)
{
    if (b64.empty())
        return std::nullopt;
    auto raw = base64_decode(b64);
    if (!raw || raw->empty())
        return std::nullopt;
    DATA_BLOB in { static_cast<DWORD>(raw->size()), reinterpret_cast<BYTE *>(raw->data()) };
    DATA_BLOB entropy { static_cast<DWORD>(sizeof(kEntropy)), const_cast<BYTE *>(kEntropy) };
    DATA_BLOB out {};
    if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN, &out))
        return std::nullopt;
    std::string res(reinterpret_cast<const char *>(out.pbData), out.cbData);
    LocalFree(out.pbData);
    return res;
}

std::string redact_secrets(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    const std::string marker = "***REDACTED***";

    static const char *flag_keys[] = { "--rc-pass", "--password", "--config-pass", "--password-command",
                                       "RCLONE_CONFIG_PASS" };

    size_t i = 0;
    while (i < s.size()) {
        // 1) Credentials in URLs scheme://user:pass@host -> scheme://***REDACTED***@host
        if (word_boundary_before(s, i) &&
            (ci_prefix_at(s, i, "https://") || ci_prefix_at(s, i, "http://") || ci_prefix_at(s, i, "ftp://") ||
             ci_prefix_at(s, i, "sftp://"))) {
            const size_t sep = s.find("://", i);
            size_t scan = sep + 3;
            while (scan < s.size()) {
                const char c = s[scan];
                if (c == '@' || c == '/' || c == '?' || c == '#' || c == ' ' || c == '\t' || c == '\r' ||
                    c == '\n' || c == '"' || c == '\'' || c == '<' || c == '>')
                    break;
                ++scan;
            }
            if (scan < s.size() && s[scan] == '@') {
                out.append(s, i, sep + 3 - i);
                out += marker;
                out.push_back('@');
                i = scan + 1;
                continue;
            }
            if (scan > i) {
                out.append(s, i, scan - i);
                i = scan;
                continue;
            }
        }

        // 2) Quoted JSON-like key: "password": "value" or "password":"value"
        if (s[i] == '"') {
            size_t endq = i + 1;
            while (endq < s.size()) {
                if (s[endq] == '\\' && endq + 1 < s.size()) {
                    endq += 2;
                    continue;
                }
                if (s[endq] == '"')
                    break;
                ++endq;
            }
            if (endq < s.size()) {
                const std::string key = s.substr(i + 1, endq - i - 1);
                size_t p = endq + 1;
                while (p < s.size() && (s[p] == ' ' || s[p] == '\t'))
                    ++p;
                if (p < s.size() && s[p] == ':' && is_secret_key_name(key)) {
                    ++p;
                    while (p < s.size() && (s[p] == ' ' || s[p] == '\t'))
                        ++p;
                    out.append(s, i, p - i);
                    if (p < s.size() && s[p] == '"') {
                        out.push_back('"');
                        ++p;
                        while (p < s.size() && s[p] != '"') {
                            if (s[p] == '\\' && p + 1 < s.size())
                                p += 2;
                            else
                                ++p;
                        }
                        out += marker;
                        out.push_back('"');
                        i = (p < s.size()) ? p + 1 : p;
                    } else {
                        out += marker;
                        i = skip_value_end(s, p);
                    }
                    continue;
                }
            }
            out.push_back(s[i++]);
            continue;
        }

        // 3) CLI flags (--rc-pass=... or --password value) and env RCLONE_CONFIG_PASS=...
        if (word_boundary_before(s, i)) {
            bool matched = false;
            for (const char *fk : flag_keys) {
                const size_t flen = std::char_traits<char>::length(fk);
                if (!ci_prefix_at(s, i, fk))
                    continue;
                size_t p = i + flen;
                if (p < s.size() && s[p] == '=')
                    ++p;
                else if (p < s.size() && (s[p] == ' ' || s[p] == '\t')) {
                    while (p < s.size() && (s[p] == ' ' || s[p] == '\t'))
                        ++p;
                } else {
                    continue;
                }
                out.append(s, i, p - i);
                if (p < s.size() && (s[p] == '"' || s[p] == '\'')) {
                    const char quote = s[p];
                    out.push_back(quote);
                    ++p;
                    while (p < s.size() && s[p] != quote && s[p] != '\n') {
                        if (s[p] == '\\' && quote == '"' && p + 1 < s.size())
                            p += 2;
                        else
                            ++p;
                    }
                    out += marker;
                    if (p < s.size() && s[p] == quote) {
                        out.push_back(quote);
                        ++p;
                    }
                    i = p;
                } else {
                    out += marker;
                    i = skip_value_end(s, p);
                }
                matched = true;
                break;
            }
            if (matched)
                continue;

            // 4) Bare INI-ish key=value / key: value at word boundaries (pass: foo, token=abc)
            if (s[i] != '-' && (std::isalpha(static_cast<unsigned char>(s[i])) || s[i] == '_')) {
                size_t ke = i;
                while (ke < s.size() && (std::isalnum(static_cast<unsigned char>(s[ke])) || s[ke] == '_'))
                    ++ke;
                size_t p = ke;
                while (p < s.size() && (s[p] == ' ' || s[p] == '\t'))
                    ++p;
                if (p < s.size() && (s[p] == '=' || s[p] == ':') && is_secret_key_name(s.substr(i, ke - i))) {
                    ++p;
                    while (p < s.size() && (s[p] == ' ' || s[p] == '\t'))
                        ++p;
                    out.append(s, i, p - i);
                    out += marker;
                    i = skip_value_end(s, p);
                    continue;
                }
            }
        }
        out.push_back(s[i++]);
    }
    return out;
}

} // namespace rl
