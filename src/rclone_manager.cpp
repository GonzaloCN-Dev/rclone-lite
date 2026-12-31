#include "rclone_manager.h"

#include <windows.h>
#include <winhttp.h>

#include <cctype>
#include <filesystem>
#include <fstream>
#include <vector>

#include "passwords.h"
#include "proc.h"
#include "store.h"

#pragma comment(lib, "winhttp.lib")

namespace fs = std::filesystem;

namespace {

std::wstring widen(const std::string &s) { return rl::utf8_to_wide(s); }

struct HHandle {
    HINTERNET h = nullptr;
    explicit HHandle(HINTERNET v = nullptr) : h(v) { }
    ~HHandle() { if (h) WinHttpCloseHandle(h); }
    HHandle(const HHandle &) = delete;
    HHandle &operator=(const HHandle &) = delete;
};

std::string download_https(const std::string &url,
                           const std::function<bool(const char *, size_t)> &sink,
                           const std::function<void(int64_t)> &on_length,
                           int depth = 0)
{
    if (depth > 3)
        return "Demasiadas redirecciones al descargar rclone.";
    std::wstring wurl = widen(url);
    URL_COMPONENTSW uc {};
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS)
        return "Solo se permiten descargas por HTTPS.";

    std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path(uc.lpszUrlPath ? uc.lpszUrlPath : L"", uc.dwUrlPathLength);
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength)
        path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);

    HHandle session(WinHttpOpen(L"RcloneLite-Setup/rclone", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.h)
        return "No se pudo iniciar WinHTTP.";
    WinHttpSetTimeouts(session.h, 15000, 15000, 30000, 30000);

    HHandle conn(WinHttpConnect(session.h, host.c_str(), uc.nPort, 0));
    if (!conn.h)
        return "No se pudo conectar con downloads.rclone.org.";
    HHandle req(WinHttpOpenRequest(conn.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!req.h)
        return "No se pudo crear la petición HTTPS.";
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(req.h, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) ||
        !WinHttpReceiveResponse(req.h, nullptr))
        return "Sin respuesta del servidor de descargas de rclone.";

    DWORD status = 0, sz = sizeof(status);
    WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &sz, WINHTTP_NO_HEADER_INDEX);
    if (status >= 300 && status < 400) {
        wchar_t loc[2048] = {};
        DWORD ls = sizeof(loc);
        if (!WinHttpQueryHeaders(req.h, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, loc, &ls,
                                 WINHTTP_NO_HEADER_INDEX))
            return "Redirección de descarga sin destino válido.";
        loc[2047] = L'\0'; // ls is byte count from WinHttpQueryHeaders; use NUL-terminated string safely
        std::string next = rl::wide_to_utf8(std::wstring(loc));
        if (next.rfind("https://downloads.rclone.org/", 0) != 0)
            return "Redirección de descarga fuera del dominio oficial de rclone.";
        return download_https(next, sink, on_length, depth + 1);
    }
    if (status != 200)
        return "El servidor de rclone respondió HTTP " + std::to_string(status) + ".";

    if (on_length) {
        wchar_t len[32] = {};
        DWORD ls = sizeof(len);
        if (WinHttpQueryHeaders(req.h, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, len, &ls,
                                WINHTTP_NO_HEADER_INDEX))
            on_length(_wtoi64(len));
    }
    std::vector<char> buf(65536);
    for (;;) {
        DWORD got = 0;
        if (!WinHttpReadData(req.h, buf.data(), static_cast<DWORD>(buf.size()), &got))
            return "Se interrumpió la descarga de rclone.";
        if (got == 0)
            break;
        if (!sink(buf.data(), got))
            return "Descarga cancelada.";
    }
    return "";
}

void write_marker(const std::string &exe_path, const std::string &zip_hash)
{
    std::ofstream f(fs::path(widen(exe_path + ".zipsha256")), std::ios::binary | std::ios::trunc);
    if (f)
        f << zip_hash;
}

bool plat_read(const fs::path &p, std::string &out)
{
    std::ifstream f(p, std::ios::binary);
    if (!f)
        return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

bool is_hex64(const std::string &s)
{
    if (s.size() != 64)
        return false;
    for (unsigned char c : s)
        if (!std::isxdigit(c))
            return false;
    return true;
}

std::string to_lower(std::string s)
{
    for (auto &c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

} // namespace

namespace rl {

std::string parse_sha256sums_entry(const std::string &sums_text, const std::string &zip_filename)
{
    size_t pos = 0;
    while (pos <= sums_text.size()) {
        size_t nl = sums_text.find('\n', pos);
        std::string line = sums_text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() >= 66) {
            std::string hash = line.substr(0, 64);
            std::string rest = line.substr(64);
            size_t s = 0;
            while (s < rest.size() && rest[s] == ' ')
                ++s;
            if (s < rest.size() && rest[s] == '*')
                ++s;
            std::string name = rest.substr(s);
            while (!name.empty() && (name.back() == ' ' || name.back() == '\t'))
                name.pop_back();
            if (name == zip_filename && is_hex64(hash))
                return to_lower(hash);
        }
        if (nl == std::string::npos)
            break;
        pos = nl + 1;
    }
    return {};
}

bool valid_rclone_version_string(const std::string &version)
{
    if (version.size() < 4 || version.size() > 20 || version[0] != 'v')
        return false;
    bool dot = false;
    for (size_t i = 1; i < version.size(); ++i) {
        if (version[i] == '.') {
            dot = true;
            continue;
        }
        if (!std::isdigit(static_cast<unsigned char>(version[i])))
            return false;
    }
    return dot;
}

std::string resolve_rclone_choice(const std::string &manual_path, bool use_managed,
                                  const std::string &managed_path, bool managed_exists,
                                  const std::string &auto_detected)
{
    if (!manual_path.empty())
        return manual_path;
    if (use_managed && managed_exists && !managed_path.empty())
        return managed_path;
    return auto_detected;
}

std::string managed_rclone_dir()
{
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH * 2);
    fs::path base;
    if (n > 0 && n < MAX_PATH * 2)
        base = fs::path(std::wstring(buf, n)) / L"RcloneLite" / L"bin";
    else
        base = fs::path(widen(Store::data_dir())) / L"bin";
    std::error_code ec;
    fs::create_directories(base, ec);
    return wide_to_utf8(base.wstring());
}

std::string managed_rclone_exe_for(const std::string &version)
{
    return managed_rclone_dir() + "\\" + wide_to_utf8(widen(version)) + "\\rclone.exe";
}

std::string rclone_path_for_settings(const Settings &s)
{
    const std::string managed = managed_rclone_exe_for(s.rclone_managed_version);
    std::error_code ec;
    const bool exists = !managed.empty() && fs::exists(fs::path(widen(managed)), ec);
    return resolve_rclone_choice(s.rclone_path, s.use_managed_rclone, managed, exists, Rclone::auto_detect());
}

OpResult install_managed_rclone(const std::string &version,
                                const std::function<void(int64_t, int64_t)> &progress,
                                std::string &installed_exe_out)
{
    if (!valid_rclone_version_string(version))
        return { false, "Versión de rclone no válida." };

    const std::string zip_name = "rclone-" + version + "-windows-amd64.zip";
    const std::string base_url = "https://downloads.rclone.org/" + version + "/";
    const std::string target_exe = managed_rclone_exe_for(version);


    std::string sums;
    {
        std::string err = download_https(base_url + "SHA256SUMS",
            [&](const char *p, size_t n) {
                if (sums.size() + n > 4 * 1024 * 1024)
                    return false;
                sums.append(p, n);
                return true;
            }, nullptr);
        if (!err.empty())
            return { false, "No se pudo descargar SHA256SUMS: " + err };
    }
    const std::string expected = parse_sha256sums_entry(sums, zip_name);
    if (expected.empty())
        return { false, "No se encontró la suma SHA-256 oficial para " + zip_name };

    // Marker stores the verified ZIP hash next to the extracted binary so repeat clicks skip re-downloading 80 MB.
    const fs::path marker_path = fs::path(widen(target_exe + ".zipsha256"));
    {
        std::error_code ec;
        if (fs::exists(marker_path, ec) && fs::exists(fs::path(widen(target_exe)), ec)) {
            std::string marker;
            if (plat_read(marker_path, marker) && to_lower(marker) == expected) {
                installed_exe_out = target_exe;
                if (progress)
                    progress(1, 1);
                return { true, {} };
            }
        }
    }

    const fs::path tmp = fs::temp_directory_path() / ("rclone-lite-dl-" + random_hex(6));
    struct Cleanup {
        fs::path p;
        ~Cleanup() { std::error_code ec; fs::remove_all(p, ec); }
    } cleanup { tmp };
    std::error_code ec;
    fs::create_directories(tmp, ec);

    const fs::path zip_path = tmp / widen(zip_name);
    int64_t done = 0, total = 0;
    {
        std::ofstream out(zip_path, std::ios::binary | std::ios::trunc);
        if (!out)
            return { false, "No se pudo crear el archivo temporal de descarga." };
        std::string err = download_https(base_url + zip_name,
            [&](const char *p, size_t n) {
                out.write(p, static_cast<std::streamsize>(n));
                if (!out)
                    return false;
                done += static_cast<int64_t>(n);
                if (progress)
                    progress(done, total);
                return true;
            },
            [&](int64_t l) { total = l; if (progress) progress(done, total); });
        out.close();
        if (!err.empty())
            return { false, err };
    }

    const std::string actual = sha256_file_hex(wide_to_utf8(zip_path.wstring()));
    if (actual.empty() || !constant_time_equals(actual, expected))
        return { false, "La verificación SHA-256 del paquete de rclone falló. No se ha instalado." };

    std::string tar = "C:\\Windows\\System32\\tar.exe";
    {
        wchar_t sysdir[MAX_PATH] = {};
        UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            fs::path candidate = fs::path(std::wstring(sysdir, n)) / L"tar.exe";
            std::error_code ec;
            if (fs::exists(candidate, ec))
                tar = wide_to_utf8(candidate.wstring());
        }
    }
    RunProcessOptions ropts;
    ropts.timeout_ms = 120000;
    ProcessResult ex = run_process(tar, { "-xf", wide_to_utf8(zip_path.wstring()), "-C", wide_to_utf8(tmp.wstring()) },
                                   {}, {}, nullptr, ropts);
    if (!ex.started || ex.exit_code != 0)
        return { false, "No se pudo extraer el paquete de rclone." };

    fs::path extracted = tmp / widen("rclone-" + version + "-windows-amd64") / L"rclone.exe";
    if (!fs::exists(extracted, ec))
        return { false, "El paquete descargado no contiene rclone.exe." };

    fs::path dest = widen(target_exe);
    fs::create_directories(dest.parent_path(), ec);
    fs::path dest_part = dest;
    dest_part += L".new";
    fs::copy_file(extracted, dest_part, fs::copy_options::overwrite_existing, ec);
    if (ec || !MoveFileExW(dest_part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(dest_part, ec);
        return { false, "No se pudo guardar rclone gestionado (puede estar en uso por otra transferencia)." };
    }

    write_marker(target_exe, expected);
    installed_exe_out = target_exe;
    if (progress)
        progress(1, 1);
    return { true, {} };
}

} // namespace rl
