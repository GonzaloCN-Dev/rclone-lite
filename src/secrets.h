#pragma once

#include <optional>
#include <string>

namespace rl {

// DPAPI per-user protection with CRYPTPROTECT_UI_FORBIDDEN. Returns base64 string ("" for empty input).
std::string dpapi_protect(const std::string &plain);
// Returns nullopt if input is not valid base64 or DPAPI cannot decrypt it.
std::optional<std::string> dpapi_unprotect(const std::string &b64);

// Removes tokens, passwords, URL credentials and secret flags from text before logging/exporting.
std::string redact_secrets(const std::string &text);

// Standard base64 helpers (no line breaks).
std::string base64_encode(const std::string &data);
std::optional<std::string> base64_decode(const std::string &b64);

} // namespace rl
