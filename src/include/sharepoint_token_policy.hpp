#pragma once

// The rule for the test hook that makes tokens end early. Pure.

#include <cstdint>

namespace duckdb {
namespace sharepoint {

//! A token is replaced this long before Entra ID's expiry (as datazoo-http does).
constexpr int64_t kTokenRefreshSlackSeconds = 60;

//! Validate the sharepoint_debug_token_max_age_seconds test hook. False for a
//! negative value. A cap inside the refresh slack would make every token stale
//! the moment it is minted (a token request per Graph call), so it is clamped
//! to just past the slack; 0 means "no cap".
bool NormalizeMaxAgeSeconds(int64_t requested, int64_t &effective);

} // namespace sharepoint
} // namespace duckdb
