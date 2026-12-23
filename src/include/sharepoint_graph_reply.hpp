#pragma once

#include <string>

namespace duckdb {
namespace sharepoint {

// ---------------------------------------------------------------------------
// What a Graph reply says. PURE: no DuckDB, no I/O.
// ---------------------------------------------------------------------------

//! Graph's error.code and error.message from a JSON error body (empty if
//! absent or not JSON).
void ParseGraphError(const std::string &body, std::string &code, std::string &message);
std::string GraphErrorCode(const std::string &body);

} // namespace sharepoint
} // namespace duckdb
