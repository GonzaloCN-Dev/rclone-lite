#include "rc.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

#include "secrets.h"

#ifndef APP_VERSION
#define APP_VERSION "0.0.0"
#endif

#pragma comment(lib, "winhttp.lib")

namespace rl {

namespace {

struct HHandle {
    HINTERNET h = nullptr;
    explicit HHandle(HINTERNET v = nullptr) : h(v) { }
    ~HHandle() { if (h) WinHttpCloseHandle(h); }
    HHandle(const HHandle &) = delete;
    HHandle &operator=(const HHandle &) = delete;
};

std::wstring widen(const std::string &s)
{
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string win_err(const char *what)
{
    return std::string(what) + " (WinHTTP " + std::to_string(GetLastError()) + ")";
}

std::string trim_copy(const std::string &s)
{
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos)
        return {};
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

HttpResponse winhttp_send(const std::string &method, const std::string &url, const std::string &body,
                          const std::string &basic_user, const std::string &basic_pass, int timeout_ms)
{
    HttpResponse res;
    std::wstring wurl = widen(url);
    URL_COMPONENTSW uc {};
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = uc.dwHostNameLength = uc.dwUrlPathLength = uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) {
        res.error = "URL RC no válida";
        return res;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS) {
        res.error = "Esquema no soportado para RC";
        return res;
    }
    std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path(uc.lpszUrlPath ? uc.lpszUrlPath : L"", uc.dwUrlPathLength);
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength)
        path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    const bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    const bool loopback = _wcsicmp(host.c_str(), L"127.0.0.1") == 0 || _wcsicmp(host.c_str(), L"localhost") == 0;

    const std::wstring agent = L"RcloneLite-RC/" + widen(APP_VERSION);
    HHandle session(WinHttpOpen(agent.c_str(),
                                loopback ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.h) {
        res.error = win_err("WinHttpOpen");
        return res;
    }
    const int t = std::max(500, timeout_ms);
    WinHttpSetTimeouts(session.h, t, t, t, t);

    HHandle conn(WinHttpConnect(session.h, host.c_str(), uc.nPort, 0));
    if (!conn.h) {
        res.error = win_err("WinHttpConnect");
        return res;
    }
    const std::wstring verb = widen(method.empty() ? "POST" : method);
    HHandle req(WinHttpOpenRequest(conn.h, verb.c_str(), path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0));
    if (!req.h) {
        res.error = win_err("WinHttpOpenRequest");
        return res;
    }
    // Never forward Basic credentials to a redirect target.
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(req.h, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    WinHttpAddRequestHeaders(req.h, L"Content-Type: application/json", static_cast<DWORD>(-1),
                             WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    if (!basic_user.empty() || !basic_pass.empty()) {
        const std::wstring auth = L"Authorization: Basic " + widen(base64_encode(basic_user + ":" + basic_pass));
        WinHttpAddRequestHeaders(req.h, auth.c_str(), static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }

    void *data_ptr = body.empty() ? nullptr : const_cast<char *>(body.data());
    const DWORD data_len = static_cast<DWORD>(body.size());
    if (!WinHttpSendRequest(req.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, data_ptr, data_len, data_len, 0) ||
        !WinHttpReceiveResponse(req.h, nullptr)) {
        res.error = win_err("Sin respuesta del motor RC");
        return res;
    }
    DWORD status = 0, sz = sizeof(status);
    WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &sz, WINHTTP_NO_HEADER_INDEX);
    res.status = static_cast<int>(status);

    std::vector<char> buf(16384);
    constexpr size_t kMaxBody = 64u * 1024u * 1024u;
    for (;;) {
        DWORD got = 0;
        if (!WinHttpReadData(req.h, buf.data(), static_cast<DWORD>(buf.size()), &got)) {
            res.error = win_err("Error leyendo respuesta del motor RC");
            return res;
        }
        if (got == 0)
            break;
        if (res.body.size() + got > kMaxBody) {
            res.error = "Respuesta RC demasiado grande";
            return res;
        }
        res.body.append(buf.data(), got);
    }
    res.ok = true;
    return res;
}

} // namespace

HttpTransport make_winhttp_transport()
{
    return winhttp_send;
}

RcClient::RcClient(std::string b, std::string u, std::string p, HttpTransport t)
    : base_url_(std::move(b)), user_(std::move(u)), pass_(std::move(p)), transport_(std::move(t))
{
    if (!transport_)
        transport_ = make_winhttp_transport();
    while (!base_url_.empty() && base_url_.back() == '/')
        base_url_.pop_back();
}

HttpResponse RcClient::post(const std::string &endpoint, const nlohmann::json &payload, int timeout_ms) const
{
    std::string base = base_url_;
    while (!base.empty() && base.back() == '/')
        base.pop_back();
    std::string ep = endpoint;
    if (ep.empty() || ep.front() != '/')
        ep = "/" + ep;
    if (!transport_)
        return {};
    return transport_("POST", base + ep, payload.dump(), user_, pass_, timeout_ms);
}

bool RcClient::call_json(const std::string &endpoint, const nlohmann::json &payload, nlohmann::json &out,
                         std::string &err, int timeout_ms) const
{
    HttpResponse r = post(endpoint, payload, timeout_ms);
    if (!r.ok || r.status < 200 || r.status >= 300) {
        auto j = nlohmann::json::parse(r.body, nullptr, false);
        std::string msg = j.is_object() ? redact_secrets(j.value("error", std::string())) : std::string();
        if (msg.empty())
            msg = !r.error.empty() ? r.error
                                   : "El motor RC respondió HTTP " + std::to_string(r.status) + ": " + r.body.substr(0, 200);
        err = msg;
        return false;
    }
    auto j = nlohmann::json::parse(r.body, nullptr, false);
    if (!j.is_object()) {
        err = "El motor RC devolvió una respuesta JSON no válida";
        return false;
    }
    // HTTP 2xx means the RC endpoint itself succeeded; domain errors (like job/status.error) are read by callers.
    out = std::move(j);
    err.clear();
    return true;
}

int64_t RcClient::start_async_job(const std::string &endpoint, nlohmann::json payload,
                                  const std::string &group, std::string &out_err) const
{
    if (!payload.is_object())
        payload = nlohmann::json::object();
    payload["_async"] = true;
    if (!group.empty())
        payload["_group"] = group;
    nlohmann::json out;
    if (!call_json(endpoint, payload, out, out_err, 15000))
        return 0;
    const int64_t id = out.value("jobid", static_cast<int64_t>(0));
    if (id <= 0)
        out_err = "El motor RC no devolvió un identificador de trabajo válido.";
    return id;
}

RcClient::JobStatus RcClient::job_status(int64_t jobid, std::string *comm_err) const
{
    JobStatus st;
    nlohmann::json j;
    std::string err;
    if (!call_json("job/status", { { "jobid", jobid } }, j, err, 5000)) {
        st.error = err;
        if (comm_err)
            *comm_err = err;
        return st;
    }
    st.ok = true;
    st.finished = j.value("finished", false);
    st.error = redact_secrets(j.value("error", std::string()));
    st.success = st.finished && st.error.empty();
    st.execute_id = j.value("executeId", std::string());
    if (j.contains("output") && j["output"].is_object())
        st.output = j["output"];
    if (comm_err)
        comm_err->clear();
    return st;
}

OpResult RcClient::stop_job(int64_t jobid) const
{
    nlohmann::json out;
    std::string err;
    const bool ok = call_json("job/stop", { { "jobid", jobid } }, out, err, 10000);
    return { ok, ok ? std::string() : err };
}

std::optional<nlohmann::json> RcClient::stats_for_group(const std::string &group, std::string *comm_err) const
{
    nlohmann::json out;
    std::string err;
    if (!call_json("core/stats", { { "group", group } }, out, err, 5000)) {
        if (comm_err)
            *comm_err = err;
        return std::nullopt;
    }
    if (comm_err)
        comm_err->clear();
    return out;
}

Stats RcClient::stats_from_rc_json(const nlohmann::json &j)
{
    Stats s;
    s.bytes = j.value("bytes", static_cast<int64_t>(0));
    s.total_bytes = j.value("totalBytes", static_cast<int64_t>(0));
    s.speed = j.value("speed", 0.0);
    s.eta = (j.contains("eta") && j["eta"].is_number()) ? j["eta"].get<double>() : -1.0;
    s.transfers = j.value("transfers", static_cast<int64_t>(0));
    s.total_transfers = j.value("totalTransfers", static_cast<int64_t>(0));
    s.checks = j.value("checks", static_cast<int64_t>(0));
    s.errors = j.value("errors", static_cast<int64_t>(0));
    s.elapsed = j.value("elapsedTime", 0.0);
    s.last_error = j.value("lastError", std::string());
    if (j.contains("transferring") && j["transferring"].is_array()) {
        for (const auto &t : j["transferring"]) {
            if (!t.is_object())
                continue;
            TransferFile tf;
            tf.name = t.value("name", std::string());
            tf.size = t.value("size", static_cast<int64_t>(0));
            tf.bytes = t.value("bytes", static_cast<int64_t>(0));
            tf.percent = t.value("percentage", 0.0);
            tf.speed = t.value("speed", 0.0);
            s.active.push_back(std::move(tf));
        }
    }
    return s;
}

OpResult RcClient::set_bwlimit_live(const std::string &spec) const
{
    if (!valid_bwlimit(spec))
        return { false, "Formato de límite de velocidad no válido." };
    nlohmann::json out;
    std::string err;
    const std::string rate = trim_copy(spec).empty() ? "off" : trim_copy(spec);
    const bool ok = call_json("core/bwlimit", { { "rate", rate } }, out, err, 10000);
    return { ok, ok ? std::string() : err };
}

std::optional<nlohmann::json> rc_options_blocks(const TransferOptions &opt, std::string &unsupported_reason)
{
    unsupported_reason.clear();
    if (opt.mode == "bisync") {
        unsupported_reason = "La sincronización bidireccional usa el modo CLI.";
        return std::nullopt;
    }
    if (!trim_copy(opt.extra_flags).empty()) {
        unsupported_reason = "Los parámetros adicionales personalizados usan el modo CLI.";
        return std::nullopt;
    }
    // Verified empirically against rclone v1.76.0 rcd: flat top-level keys use snake_case CLI flag names and are honored;
    // object form (_filter/_config) requires PascalCase Go FieldName keys and silently ignores snake_case.
    nlohmann::json result = { { "transfers", std::max(1, opt.transfers) },
                              { "checkers", std::max(1, opt.checkers) },
                              { "dry_run", opt.dry_run } };
    if (opt.checksum)
        result["checksum"] = true;
    if (opt.size_only)
        result["size_only"] = true;
    if (opt.ignore_existing)
        result["ignore_existing"] = true;
    else if (opt.update_existing)
        result["update"] = true;
    // Per-task bwlimit is NOT sent to RC: core/bwlimit TokenBucket is process-global, so per-task limits run on CLI.
    nlohmann::json filter_rules = nlohmann::json::array();
    size_t pos = 0;
    while (pos <= opt.filters.size()) {
        size_t nl = opt.filters.find('\n', pos);
        std::string line = opt.filters.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!trim_copy(line).empty())
            filter_rules.push_back(line);
        if (nl == std::string::npos)
            break;
        pos = nl + 1;
    }
    if (!filter_rules.empty())
        result["filter"] = filter_rules;
    return result;
}

BackendChoice choose_execution_backend(const TransferOptions &opt, bool rc_ready,
                                       bool drive_auto_tune_applies, bool single_file)
{
    if (!rc_ready)
        return { ExecBackend::cli_child, "Motor en segundo plano no disponible; modo directo." };
    if (opt.dry_run || opt.plan != nullptr)
        return { ExecBackend::cli_child, "Simulación en modo directo para garantizar la vista previa." };
    if (single_file)
        return { ExecBackend::cli_child, "Archivo suelto en modo directo." };
    if (opt.mode == "bisync")
        return { ExecBackend::cli_child, "Sincronización bidireccional en modo directo." };
    if (drive_auto_tune_applies)
        return { ExecBackend::cli_child, "Optimización de Google Drive en modo directo." };
    if (!trim_copy(opt.extra_flags).empty())
        return { ExecBackend::cli_child, "Parámetros adicionales personalizados en modo directo." };
    if (!opt.files_from.empty())
        return { ExecBackend::cli_child, "Selección de archivos con lista en modo directo." };
    if (!trim_copy(opt.bwlimit).empty())
        return { ExecBackend::cli_child, "Límite de velocidad específico en modo directo." };
    return { ExecBackend::rc_async, "Motor en segundo plano (RC)." };
}

bool valid_single_bwlimit(const std::string &spec)
{
    if (!valid_bwlimit(spec))
        return false;
    return spec.find_first_of(" \t\r\n,") == std::string::npos;
}

void drain_and_stop_rc_job(const RcClient &client, int64_t jobid,
                           const std::function<bool()> &rc_process_alive,
                           const std::function<void()> &on_tick, int poll_interval_ms)
{
    bool stop_accepted = false;
    for (int iter = 0;; ++iter) {
        if (rc_process_alive && !rc_process_alive())
            return; // rcd process exited: its jobs cannot continue writing.
        std::string comm;
        auto st = client.job_status(jobid, &comm);
        if (st.ok && st.finished)
            return; // job.run() has exited: partial renames and file handles are done.

        if (!stop_accepted || iter % 10 == 0) {
            OpResult r = client.stop_job(jobid);
            if (r.ok)
                stop_accepted = true;
        }
        if (on_tick)
            on_tick();
        if (poll_interval_ms > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(poll_interval_ms));
    }
}

} // namespace rl
