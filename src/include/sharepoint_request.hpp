#pragma once

#include <cstdint>
#include <string>

namespace duckdb {
namespace sharepoint {

// ---------------------------------------------------------------------------
// What goes into the address of a Graph request, and which bytes a reply to a
// ranged one has. PURE: no DuckDB, no I/O.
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

//! Accept the reply to a ranged GET of [offset, offset+length): a 206 must be
//! exactly `length` bytes and, if `content_range` is given, start at `offset`;
//! a 200 carries the whole file and is sliced in place. Any other status, or a
//! reply that does not cover the range, returns false.
bool AcceptRangeReply(int status, const std::string &content_range, std::string &body, uint64_t offset,
                      uint64_t length);

} // namespace sharepoint
} // namespace duckdb
