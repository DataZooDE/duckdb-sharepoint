#pragma once

#include <string>

namespace duckdb {
namespace sharepoint {

// ---------------------------------------------------------------------------
// What goes into the address of a Graph request. PURE: no DuckDB, no I/O.
// ---------------------------------------------------------------------------

//! Percent-encode a root-relative path for Graph's `root:/{path}` form ('/'
//! stays the separator).
std::string EncodeGraphPath(const std::string &path);

//! Percent-encode one path segment of a workbook resource (a table or
//! worksheet name, a range address): everything but unreserved characters,
//! '/' included.
std::string EncodeWorkbookName(const std::string &name);

//! The path+query of an absolute @odata.nextLink, for the Graph connection
//! (bound to one host; Graph keeps the host across pages).
std::string GraphPathOfLink(const std::string &link);

//! `path` (with its query) as it goes on the request line: what is not allowed
//! there is percent-encoded, everything else stays as written.
std::string RequestTarget(const std::string &path);

} // namespace sharepoint
} // namespace duckdb
