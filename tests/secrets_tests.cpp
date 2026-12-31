#include "passwords.h"
#include "secrets.h"
#include "test_assert.h"

namespace {

std::string to_hex(const std::string &s)
{
    static const char *h = "0123456789abcdef";
    std::string out;
    for (unsigned char c : s) {
        out += h[c >> 4];
        out += h[c & 15];
    }
    return out;
}

} // namespace

void run_secrets_tests()
{
    using namespace rl;

    const std::string secret = "token con ñ y símbolos $%&";
    const std::string blob = dpapi_protect(secret);
    test_require(!blob.empty() && blob.find("token") == std::string::npos, "DPAPI protects secret into non-plaintext base64");
    const auto back = dpapi_unprotect(blob);
    test_require(back.has_value() && *back == secret, "DPAPI roundtrip restores exact UTF-8 secret");
    test_require(dpapi_protect("").empty(), "empty plaintext maps to empty stored secret");
    test_require(!dpapi_unprotect("not-valid-base64@@@").has_value(), "garbage DPAPI blob returns nullopt without throwing");

    const std::string sample =
        "cmd --rc-pass=SuperSecret123 --config \"x\"\n"
        "{\"password\": \"Hunter42\", \"token\":\"Tok99\", \"client_secret\": \"CS_77\"}\n"
        "https://user:ClavePrivada@nas.local:8080/share\n"
        "RCLONE_CONFIG_PASS=abc123\n";
    const std::string clean = redact_secrets(sample);
    test_require(clean.find("SuperSecret123") == std::string::npos, "redacts --rc-pass value");
    test_require(clean.find("Hunter42") == std::string::npos, "redacts JSON password value");
    test_require(clean.find("Tok99") == std::string::npos && clean.find("CS_77") == std::string::npos,
                 "redacts token and client_secret values");
    test_require(clean.find("ClavePrivada") == std::string::npos, "redacts credentials inside URL");
    test_require(clean.find("abc123") == std::string::npos, "redacts RCLONE_CONFIG_PASS env assignment");
    test_require(clean.find("nas.local") != std::string::npos && clean.find("--rc-pass=") != std::string::npos,
                 "redaction keeps non-secret context readable");

    const std::string r1 = random_hex(16);
    const std::string r2 = random_hex(16);
    test_require(r1.size() == 32 && r2.size() == 32 && r1 != r2 &&
                     r1.find_first_not_of("0123456789abcdef") == std::string::npos,
                 "random_hex returns distinct lowercase hex strings of expected length");

    const std::string pbk1 = pbkdf2_sha256_raw("password", "salt", 1);
    test_require(to_hex(pbk1) == "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b",
                 "PBKDF2-HMAC-SHA256 matches known vector for password/salt/1");
    test_require(pbkdf2_sha256_b64("password", "salt", 1) != pbkdf2_sha256_b64("password", "salt", 2),
                 "PBKDF2 iteration count changes derived key");

    test_require(constant_time_equals("abc", "abc") && !constant_time_equals("abc", "abd") &&
                     !constant_time_equals("abc", "ab"),
                 "constant_time_equals compares values and lengths");
}
