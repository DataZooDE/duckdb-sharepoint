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

//! What a repeat could change about a reply.
enum class ReplyVerdict {
	FINAL,  //!< nothing
	FAILED, //!< Graph may or may not have acted: repeated if doing it twice is harmless
	REFUSED //!< Graph has not acted
};
struct ReplyJudgement {
	ReplyVerdict verdict = ReplyVerdict::FINAL;
	bool throttled = false;
};

//! `names_a_pause`: the reply has a Retry-After, so the 503 is Graph's own and
//! not a gateway's. The body is read only for an error status: a 200 or 206 may
//! be a file, whatever it looks like.
ReplyJudgement JudgeGraphReply(int http_status, bool names_a_pause, const std::string &body);

} // namespace sharepoint
} // namespace duckdb
