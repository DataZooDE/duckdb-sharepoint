// Microsoft Graph HTTP client. Every request shape here is proven against a
// real tenant by the live SQL suite and the e2e harness; the non-obvious Graph
// behaviours it works around are recorded in docs/hld.md section 7a.
#include "sharepoint_client.hpp"
#include "sharepoint_counters.hpp"
#include "sharepoint_errors.hpp"
#include "sharepoint_graph_reply.hpp"
#include "sharepoint_http.hpp"
#include "sharepoint_identity.hpp"
#include "sharepoint_rawhttp.hpp"
#include "sharepoint_request.hpp"
#include "sharepoint_upload.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/unique_ptr.hpp"

#include <picojson.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>

namespace duckdb {
namespace sharepoint {

namespace {

// 0 without an answer.
int Status(const http::Attempt &a) {
	return a.Answered() ? a.response.status : 0;
}

bool Success(const http::Attempt &a) {
	return Status(a) >= 200 && Status(a) < 300;
}

//! "sharepoint: <op> failed at the transport layer: contoso.sharepoint.com
//! closed the connection before it answered"
[[noreturn]] void ThrowTransport(const string &op, const http::Attempt &a, const char *note = "") {
	throw IOException("sharepoint: " + op + " failed at the transport layer: " + a.error + note);
}

// Throw the DuckDB exception type the error's kind maps to, with Graph's code
// and message: "403 accessDenied" reads very differently from "HTTP 403".
// `note` follows the text.
[[noreturn]] void ThrowGraph(const string &op, int status, const string &body, const char *note = "") {
	string code, message;
	ParseGraphError(body, code, message);
	const string text = FormatGraphError(op, status, code, message) + note;
	switch (ExceptionTypeFor(ClassifyGraphError(status, code))) {
	case GraphExceptionType::PERMISSION:
		throw PermissionException(text);
	case GraphExceptionType::INVALID_INPUT:
		throw InvalidInputException(text);
	default:
		throw IOException(text);
	}
}

//! A write onto a folder's name: Graph refuses it (501 "Cannot upload content
//! to an item representing a folder" for an upload, verified 2026-11-07) --
//! say so in the reader's words, not Graph's server-error ones.
[[noreturn]] void ThrowUploadError(const string &op, const string &root_relative_path, int status,
                                   const string &body) {
	if (status == 501 && body.find("representing a folder") != string::npos) {
		throw IOException("sharepoint: cannot write to 'sharepoint://%s': it is a folder, not a file",
		                  root_relative_path.c_str());
	}
	ThrowGraph(op, status, body);
}

//! The bearer token of one secret, for one host.
class TokenSourceLogin : public http::Authenticator {
public:
	TokenSourceLogin(TokenSource &tokens, const string &base, const string &identity)
	    : tokens(tokens), origin(http::ParseUrl(base).origin), identity(identity) {
	}
	const http::Origin &For() const override {
		return origin;
	}
	string Authorization(const string &rejected, const http::Canceller &) override {
		if (rejected.empty()) {
			return "Bearer " + tokens.Token();
		}
		IncrementCounter(Counter::AUTH_REFRESH);
		return "Bearer " + tokens.Refresh(rejected.substr(7));
	}
	string Identity() const override {
		return identity;
	}

private:
	TokenSource &tokens;
	http::Origin origin;
	const string &identity;
};

//! The body of a request straight from the caller's memory, which has to stay
//! until the request is answered.
void SetBody(http::Request &request, const char *data, std::size_t size) {
	request.content_type = "application/octet-stream";
	request.body_source_bytes = size;
	request.body_source = [data, size](uint64_t offset, char *out, std::size_t room) {
		const auto n = std::min<std::size_t>(room, size - static_cast<std::size_t>(offset));
		std::memcpy(out, data + offset, n);
		return n;
	};
}

http::Repeat RepeatOf(bool idempotent) {
	return idempotent ? http::Repeat::IDEMPOTENT : http::Repeat::NOT_PROCESSED_ONLY;
}

//! For a write that must not be applied twice, when it is not known to have
//! failed.
const char *MaybeApplied(const http::Attempt &a, bool idempotent) {
	if (idempotent) {
		return "";
	}
	const bool refused = a.Answered() && JudgeGraphReply(a.response.status, !a.response.Header("retry-after").empty(),
	                                                     a.response.body)
	                                             .verdict != ReplyVerdict::FAILED;
	return refused || a.sent == http::Sent::NO ? "" : " (it may or may not have been applied)";
}

DriveItemMeta ParseMeta(const picojson::object &o) {
	DriveItemMeta m;
	m.found = true;
	auto get_str = [&](const char *k) -> string {
		auto it = o.find(k);
		return (it != o.end() && it->second.is<string>()) ? it->second.get<string>() : string();
	};
	m.id = get_str("id");
	m.name = get_str("name");
	m.ctag = get_str("cTag");
	m.etag = get_str("eTag");
	m.last_modified = get_str("lastModifiedDateTime");
	auto sz = o.find("size");
	if (sz != o.end() && sz->second.is<int64_t>()) {
		m.size = sz->second.get<int64_t>();
	}
	m.is_folder = o.find("folder") != o.end();
	return m;
}

//! How many times a single resumable-upload chunk may fail (transport error,
//! 5xx or 429) before the upload is abandoned. Each retry first asks the
//! session where to resume from.
constexpr int kMaxUploadChunkRetries = 5;

//! Body cap for upload-session replies (small JSON: a driveItem or the next
//! expected ranges).
constexpr std::size_t kUploadReplyMaxBytes = 1 << 20;

//! For the loops of an upload session, which first ask the session what it has
//! before they send something again.
bool WorthRepeating(const http::Attempt &a) {
	if (!a.Answered()) {
		return a.failure == http::Failure::RESOLVE || a.failure == http::Failure::CONNECT ||
		       a.failure == http::Failure::SEND || a.failure == http::Failure::RECEIVE;
	}
	const auto judged = JudgeGraphReply(a.response.status, false, a.response.body);
	return a.response.status != 401 && judged.verdict != ReplyVerdict::FINAL; // a new token would change nothing
}

int PauseAskedFor(const http::Attempt &a) {
	return a.Answered() ? ParseRetryAfterSeconds(a.response.Header("retry-after")) : 0;
}

//! A request of an upload session: everything but the address.
http::Request SessionRequest(const string &method) {
	http::Request request;
	request.method = method;
	request.repeat = method == "GET" ? http::Repeat::SAFE : http::Repeat::IDEMPOTENT;
	request.max_body_bytes = kUploadReplyMaxBytes;
	return request;
}

//! GET an upload session's state. Sent verbatim, without an Authorization
//! header -- the uploadUrl is pre-authenticated. On success `complete` says
//! the session holds every byte (nextExpectedRanges is empty, as after the
//! final chunk of a deferCommit session), else `next` is the first byte Graph
//! still expects. Returns false if the request fails or the body is
//! unexpected, leaving both untouched.
bool QueryUploadSession(const RequestScope &scope, const string &upload_url, uint64_t &next, bool &complete) {
	const auto res = SendSigned(scope, upload_url, SessionRequest("GET"), 1);
	if (!Success(res)) {
		return false;
	}
	picojson::value v;
	if (!picojson::parse(v, res.response.body).empty() || !v.is<picojson::object>()) {
		return false;
	}
	auto &o = v.get<picojson::object>();
	auto it = o.find("nextExpectedRanges");
	if (it == o.end() || !it->second.is<picojson::array>()) {
		return false;
	}
	auto &arr = it->second.get<picojson::array>();
	if (arr.empty()) {
		complete = true;
		return true;
	}
	uint64_t start = 0;
	if (!arr[0].is<string>() || !ParseRangeStart(arr[0].get<string>(), start)) {
		return false;
	}
	complete = false;
	next = start;
	return true;
}

//! Refuse an uploadUrl whose host is not the configured cloud's SharePoint
//! host (IsAllowedUploadUrl) -- before any byte is sent to it. The message
//! names only the URL's origin: its signed query string is a credential.
void RequireAllowedUploadUrl(const string &upload_url, const string &graph_endpoint) {
	if (!IsAllowedUploadUrl(upload_url, graph_endpoint)) {
		// Pre-formatted, passed as the sole argument: no printf-style
		// formatting is applied to the (untrusted) origin it contains.
		throw InvalidInputException(UploadUrlRefusalMessage(upload_url, graph_endpoint));
	}
}

} // namespace

void SleepBeforeRetry(int failed_attempt, int retry_after_seconds) {
	std::this_thread::sleep_for(std::chrono::milliseconds(BackoffDelayMs(failed_attempt, retry_after_seconds, 1)));
}

http::Attempt GraphClient::Send(http::Request request) {
	TokenSourceLogin login(*auth.tokens, auth.graph_endpoint, auth.credential_fp);
	return SendWithLogin(*auth.scope, std::move(request), login, urgency);
}

http::Attempt GraphClient::Get(const string &path) {
	return Send(NewRequest("GET", auth.graph_endpoint, path, http::Repeat::SAFE));
}

http::Attempt GraphClient::Write(const string &method, const string &path, const string &body, bool idempotent,
                                 const string &content_type) {
	auto request = NewRequest(method, auth.graph_endpoint, path, RepeatOf(idempotent));
	request.body = body;
	request.content_type = body.empty() ? string() : content_type;
	return Send(std::move(request));
}

void GraphClient::Pause(int failed_attempt, int retry_after_seconds) const {
	auth.scope->Pause(failed_attempt, retry_after_seconds);
}

DriveItemMeta GraphClient::StatByPath(const string &root_relative_path) {
	IncrementCounter(Counter::STAT);
	string path = root_relative_path.empty()
	                  ? "/v1.0/drives/" + auth.drive_id + "/root?$select=id,name,size,file,folder,cTag,eTag,lastModifiedDateTime"
	                  : "/v1.0/drives/" + auth.drive_id + "/root:/" + EncodeGraphPath(root_relative_path) +
	                        "?$select=id,name,size,file,folder,cTag,eTag,lastModifiedDateTime";
	const auto res = Get(path);
	if (!res.Answered()) {
		ThrowTransport("stat '" + root_relative_path + "'", res);
	}
	if (res.response.status == 404) {
		return DriveItemMeta {}; // found=false
	}
	if (!Success(res)) {
		ThrowGraph("stat '" + root_relative_path + "'", res.response.status, res.response.body);
	}
	picojson::value v;
	if (!picojson::parse(v, res.response.body).empty() || !v.is<picojson::object>()) {
		throw IOException("sharepoint: unexpected stat response for '%s'", root_relative_path.c_str());
	}
	return ParseMeta(v.get<picojson::object>());
}

DriveItemMeta GraphClient::StatById(const string &item_id) {
	IncrementCounter(Counter::STAT);
	string path = "/v1.0/drives/" + auth.drive_id + "/items/" + item_id +
	              "?$select=id,name,size,file,folder,cTag,eTag,lastModifiedDateTime";
	const auto res = Get(path);
	if (!res.Answered()) {
		ThrowTransport("stat id '" + item_id + "'", res);
	}
	if (res.response.status == 404) {
		return DriveItemMeta {};
	}
	if (!Success(res)) {
		ThrowGraph("stat id '" + item_id + "'", res.response.status, res.response.body);
	}
	picojson::value v;
	if (!picojson::parse(v, res.response.body).empty() || !v.is<picojson::object>()) {
		throw IOException("sharepoint: unexpected stat response for id '%s'", item_id.c_str());
	}
	return ParseMeta(v.get<picojson::object>());
}

DriveItemMeta GraphClient::StatVersion(const string &item_id, const string &version) {
	IncrementCounter(Counter::STAT);
	const string path = "/v1.0/drives/" + auth.drive_id + "/items/" + item_id + "/versions/" + version +
	                    "?$select=id,size,lastModifiedDateTime";
	const auto res = Get(path);
	if (!res.Answered()) {
		ThrowTransport("stat version '" + version + "' of id '" + item_id + "'", res);
	}
	if (res.response.status == 404) {
		return DriveItemMeta {};
	}
	if (!Success(res)) {
		ThrowGraph("stat version '" + version + "' of id '" + item_id + "'", res.response.status, res.response.body);
	}
	picojson::value v;
	if (!picojson::parse(v, res.response.body).empty() || !v.is<picojson::object>()) {
		throw IOException("sharepoint: unexpected version response for id '%s'", item_id.c_str());
	}
	auto meta = ParseMeta(v.get<picojson::object>());
	meta.id = item_id;
	meta.ctag = "version:" + version;
	return meta;
}

void GraphClient::ReadRange(const string &item_id, int64_t offset, int64_t length, string &out,
                            const string &version) {
	out.clear();
	if (length <= 0) {
		return; // "bytes=o-(o-1)" is not a valid range; nothing to fetch.
	}
	IncrementCounter(Counter::READ_RANGE);
	const string range = "bytes=" + std::to_string(offset) + "-" + std::to_string(offset + length - 1);
	const string path = "/v1.0/drives/" + auth.drive_id + "/items/" + item_id +
	                    (version.empty() ? string() : "/versions/" + version) + "/content";
	// Body cap for the download: a 206 must be exactly `length`. A host that
	// ignores Range answers 200 with the WHOLE file; that is only tolerated
	// (and sliced) when the range ends within the first 64 MiB -- otherwise one
	// block read could buffer gigabytes.
	constexpr uint64_t kMaxWholeFileFallback = 64ULL * 1024 * 1024;
	const uint64_t range_end = static_cast<uint64_t>(offset) + static_cast<uint64_t>(length);
	constexpr uint64_t kRoomForAnError = 64ULL * 1024;
	const auto body_cap = static_cast<std::size_t>(std::max(
	    kRoomForAnError, range_end <= kMaxWholeFileFallback ? range_end : static_cast<uint64_t>(length)));

	int status = 0;
	string content_range, body;
	// Round 2 exists for one case: the signed download URL from round 1 expired
	// (the download host says 401/403) -- e.g. a long backoff sequence on a
	// throttled host. A fresh Graph GET yields a fresh redirect.
	for (int round = 1; round <= 2; round++) {
		auto request = NewRequest("GET", auth.graph_endpoint, path, http::Repeat::SAFE);
		request.headers = {{"Range", range}};
		request.max_body_bytes = body_cap;
		auto res = Send(std::move(request));
		if (!res.Answered()) {
			ThrowTransport("ranged read of id '" + item_id + "'", res);
		}
		status = res.response.status;
		content_range = res.response.Header("content-range");
		body = std::move(res.response.body);
		if (status < 300 || status >= 400) {
			break;
		}
		// Graph answers /content with a 302 to a short-lived pre-authenticated
		// download URL on the tenant's SharePoint host. Follow it ourselves: over
		// https only, carrying the Range but NOT the bearer token (the URL's
		// tempauth query is the credential), and byte for byte, because it is
		// signed over its exact query string.
		const string location = res.response.Header("location");
		if (!IsHttpsUrl(location)) {
			throw IOException("sharepoint: read id '%s' redirected to a non-https location; refusing to follow",
			                  item_id.c_str());
		}
		// The download host throttles and fails like Graph does; the signed URL
		// stays valid for minutes, so the same request can simply be repeated.
		http::Request download; // a GET
		download.repeat = http::Repeat::SAFE;
		download.headers = {{"Range", range}};
		download.max_body_bytes = body_cap;
		res = SendSigned(*auth.scope, location, std::move(download), kMaxGraphAttempts);
		if (!res.Answered()) {
			ThrowTransport("ranged read of id '" + item_id + "'", res);
		}
		status = res.response.status;
		content_range = res.response.Header("content-range");
		body = std::move(res.response.body);
		if ((status == 401 || status == 403) && round == 1) {
			IncrementCounter(Counter::RETRY);
			continue; // the signed URL expired: ask Graph for a fresh one
		}
		break;
	}
	// 206 must be exactly our range; a 200 carries the whole file and is sliced
	// (returning it as-is would hand a Parquet footer read the file's header).
	if (status == 200 || status == 206) {
		if (!AcceptRangeReply(status, content_range, body, static_cast<uint64_t>(offset),
		                      static_cast<uint64_t>(length))) {
			throw IOException("sharepoint: read id '%s' returned HTTP %d that does not cover bytes %lld-%lld "
			                  "(got %llu bytes)",
			                  item_id.c_str(), status, (long long)offset, (long long)(offset + length - 1),
			                  (unsigned long long)body.size());
		}
		out = std::move(body);
		IncrementCounter(Counter::BYTES_READ, out.size());
		return;
	}
	ThrowGraph("read id '" + item_id + "'", status, body);
}

DriveItemMeta GraphClient::PutContent(const string &root_relative_path, const string &bytes) {
	// A file no larger than one upload chunk: a single PUT to the content
	// endpoint. Larger files never get here -- the write handle streams them
	// through an upload session chunk by chunk (sharepoint_filesystem.cpp), so
	// `bytes` is at most sharepoint_upload_chunk_bytes, itself normalised under
	// Graph's 60 MiB request cap.
	string path = "/v1.0/drives/" + auth.drive_id + "/root:/" + EncodeGraphPath(root_relative_path) + ":/content";
	IncrementCounter(Counter::UPLOAD_PUT);
	IncrementCounter(Counter::BYTES_WRITTEN, bytes.size());
	auto request = NewRequest("PUT", auth.graph_endpoint, path, http::Repeat::IDEMPOTENT);
	SetBody(request, bytes.data(), bytes.size());
	const auto res = Send(std::move(request));
	if (!res.Answered()) {
		ThrowTransport("upload of '" + root_relative_path + "'", res);
	}
	if (!Success(res)) {
		ThrowUploadError("upload '" + root_relative_path + "'", root_relative_path, res.response.status, res.response.body);
	}
	picojson::value v;
	if (!picojson::parse(v, res.response.body).empty() || !v.is<picojson::object>()) {
		throw IOException("sharepoint: upload of '%s' returned no item metadata", root_relative_path.c_str());
	}
	return ParseMeta(v.get<picojson::object>());
}

void GraphClient::OpenUploadSession(const string &root_relative_path, GraphUploadSession &session) {
	// What was there before, so a lost reply to the COMMIT can be told apart
	// from a failed upload (see CommitUploadSession).
	session.before = StatByPath(root_relative_path);
	session.root_relative_path = root_relative_path;

	// deferCommit: Graph stores the chunks but publishes NOTHING until an
	// explicit commit POST. That is what lets a streaming write (whose total
	// size is unknown until close) send its non-final chunks with a
	// "bytes a-b/*" Content-Range -- WITHOUT deferCommit Graph refuses "*"
	// ("Content-Range must include a total length"), verified 2026-10-14 --
	// and it keeps an overwritten file's OLD content visible until the commit.
	string session_path =
	    "/v1.0/drives/" + auth.drive_id + "/root:/" + EncodeGraphPath(root_relative_path) + ":/createUploadSession";
	string session_body = "{\"item\":{\"@microsoft.graph.conflictBehavior\":\"replace\"},\"deferCommit\":true}";
	IncrementCounter(Counter::UPLOAD_SESSION);
	const auto res = Write("POST", session_path, session_body, true);
	if (!res.Answered()) {
		ThrowTransport("createUploadSession '" + root_relative_path + "'", res);
	}
	if (!Success(res)) {
		ThrowUploadError("createUploadSession '" + root_relative_path + "'", root_relative_path, res.response.status,
		                 res.response.body);
	}
	picojson::value v;
	if (!picojson::parse(v, res.response.body).empty() || !v.is<picojson::object>()) {
		throw IOException("sharepoint: createUploadSession returned no uploadUrl");
	}
	auto &o = v.get<picojson::object>();
	auto url_it = o.find("uploadUrl");
	if (url_it == o.end() || !url_it->second.is<string>()) {
		throw IOException("sharepoint: createUploadSession returned no uploadUrl");
	}
	// The uploadUrl is a pre-authenticated absolute URL, typically on a
	// DIFFERENT host than graph_endpoint. It carries NO Authorization header --
	// the URL itself is the credential -- and is sent verbatim
	// (SendSigned): it is signed over its exact query string.
	// Because the URL alone authorises the upload, its host is allow-listed
	// to the cloud's SharePoint domain before it is stored: a session that
	// fails the check is never stored, so nothing -- no chunk, commit or
	// DELETE -- is ever sent to it (docs/hld.md 7a).
	const string upload_url = url_it->second.get<string>();
	RequireAllowedUploadUrl(upload_url, auth.graph_endpoint);
	session.upload_url = upload_url;
}

void GraphClient::SendUploadChunk(GraphUploadSession &session, const ChunkedUploadBuffer &buf, bool final) {
	const string &pending = buf.Pending();
	const string &path = session.root_relative_path;
	RequireAllowedUploadUrl(session.upload_url, auth.graph_endpoint); // defence in depth; checked at open
	std::size_t skip = 0;
	int failures = 0;
	for (;;) {
		if (skip == pending.size()) {
			return; // the session already holds every byte of this chunk
		}
		// Non-final chunks say "/*": the total is unknown until close
		// (allowed because the session was opened with deferCommit). The
		// body is sent straight from the pending buffer -- no copy.
		auto request = SessionRequest("PUT");
		request.headers = {{"Content-Range", buf.ContentRange(final, skip)}};
		SetBody(request, pending.data() + skip, pending.size() - skip);
		const auto res = SendSigned(*auth.scope, session.upload_url, std::move(request), 1);
		// 202 Accepted: stored. With deferCommit even the FINAL chunk answers
		// 202 (nextExpectedRanges: []); the item appears only on the commit.
		// 200/201 would mean Graph committed anyway -- also fine.
		if (Success(res)) {
			// Counted on success only: a retried chunk shows in `retries`.
			IncrementCounter(Counter::UPLOAD_CHUNK);
			IncrementCounter(Counter::BYTES_WRITTEN, pending.size() - skip);
			return;
		}

		// Transport failure, 5xx, 429 -- or 416, which is what a re-sent range
		// gets after a LOST 202: ask the session which byte it expects next
		// and resend from there, bounded. Only bytes of THIS chunk are still in
		// memory; a resume point outside it is unrecoverable.
		const bool range_conflict = Status(res) == 416;
		if ((range_conflict || WorthRepeating(res)) && ++failures <= kMaxUploadChunkRetries) {
			IncrementCounter(Counter::RETRY);
			if (!range_conflict) {
				Pause(failures, PauseAskedFor(res));
			}
			uint64_t next = 0;
			bool complete = false;
			const bool queried = QueryUploadSession(*auth.scope, session.upload_url, next, complete);
			if (!queried && range_conflict) {
				// The resync itself failed: do not resend the same range in a
				// tight loop.
				Pause(failures, 0);
			}
			if (queried) {
				if (complete) {
					next = buf.Offset() + pending.size(); // it holds everything, this chunk included
				}
				if (!buf.ResumeSkip(next, skip)) {
					throw IOException("sharepoint: upload session of '%s' expects byte %llu, outside the chunk "
					                  "still in memory (%llu-%llu); the upload cannot be resumed",
					                  path.c_str(), (unsigned long long)next, (unsigned long long)buf.Offset(),
					                  (unsigned long long)(buf.Offset() + pending.size()));
				}
			}
			continue;
		}
		if (!res.Answered()) {
			throw IOException("sharepoint: upload chunk of '%s' failed after %d attempts: %s", path.c_str(), failures,
			                  res.error.c_str());
		}
		ThrowGraph("upload chunk of '" + path + "'", res.response.status, res.response.body);
	}
}

DriveItemMeta GraphClient::CommitUploadSession(GraphUploadSession &session, uint64_t total) {
	const string &path = session.root_relative_path;
	RequireAllowedUploadUrl(session.upload_url, auth.graph_endpoint); // defence in depth; checked at open
	// The commit's reply can be lost after Graph committed the file; the
	// session is then gone, so a re-POST 404s. If the item now has our size
	// and a different cTag (the CONTENT tag -- eTag also moves on a
	// metadata-only edit) than before, it is ours. (A concurrent writer of
	// exactly the same size is the residual ambiguity.)
	auto verify_committed = [&](DriveItemMeta &out) -> bool {
		auto now = StatByPath(path);
		if (now.found && !now.is_folder && static_cast<uint64_t>(now.size) == total &&
		    (!session.before.found || now.ctag != session.before.ctag)) {
			out = now;
			return true;
		}
		return false;
	};
	int failures = 0;
	for (;;) {
		// Stopped by the user between two attempts: the caller then discards the
		// session, which publishes nothing if no attempt has.
		const auto res = SendSigned(*auth.scope, session.upload_url, SessionRequest("POST"), 1);
		if (Status(res) == 200 || Status(res) == 201) {
			// Committed: the file IS published, whatever the body says. Never
			// throw from here -- a writer told "failed" for a published file
			// would retry an overwrite. Metadata is best effort.
			IncrementCounter(Counter::UPLOAD_COMMIT);
			session.upload_url.clear(); // consumed: nothing left to abort
			picojson::value v;
			if (picojson::parse(v, res.response.body).empty() && v.is<picojson::object>()) {
				return ParseMeta(v.get<picojson::object>());
			}
			DriveItemMeta unknown;
			unknown.found = true;
			unknown.size = static_cast<int64_t>(total);
			return unknown;
		}
		if (WorthRepeating(res) && ++failures <= kMaxUploadChunkRetries) {
			IncrementCounter(Counter::RETRY);
			Pause(failures, PauseAskedFor(res));
			continue;
		}
		// A lost reply to an earlier commit attempt leaves the session gone
		// (404) while the file is in place.
		DriveItemMeta committed;
		if (failures > 0 && verify_committed(committed)) {
			IncrementCounter(Counter::UPLOAD_COMMIT);
			session.upload_url.clear();
			return committed;
		}
		if (!res.Answered()) {
			throw IOException("sharepoint: committing the upload of '%s' failed after %d attempts: %s", path.c_str(),
			                  failures, res.error.c_str());
		}
		ThrowGraph("commit upload of '" + path + "'", res.response.status, res.response.body);
	}
}

void GraphClient::AbortUploadSession(GraphUploadSession &session) noexcept {
	if (session.upload_url.empty()) {
		return;
	}
	// DELETE on the uploadUrl discards the stored chunks AND the 0-byte
	// placeholder SharePoint shows for a NEW file while its session is open;
	// an overwritten file keeps its old content (verified 2026-10-14).
	// Best effort: this runs on error paths and from a destructor, so it must
	// never throw. An abandoned session also expires on its own.
	//
	// At most one repeat and a few seconds in all, and Ctrl-C does not stop it:
	// this can run while an exception unwinds, and every failed COPY waits for
	// it. A DELETE that still fails leaves the session -- and a NEW file's
	// 0-byte placeholder -- until Graph expires it (docs/hld.md 7a).
	const string url = std::move(session.upload_url);
	session.upload_url.clear();
	if (!IsAllowedUploadUrl(url, auth.graph_endpoint)) {
		// Unreachable by construction: OpenUploadSession is the only writer
		// of upload_url and stores it only after the same check, and
		// graph_endpoint is fixed for the client's lifetime. Kept so a future
		// writer can never turn a discard into a DELETE to a foreign host. If
		// it were ever hit, the session -- and a NEW file's 0-byte placeholder
		// -- would stay until Graph expires the session, exactly as when the
		// DELETE below fails; it is not counted as an upload_abort.
		return;
	}
	try {
		const auto res = SendSigned(*auth.scope, url, SessionRequest("DELETE"), 2, Urgency::CLEAN_UP);
		if (Success(res) || Status(res) == 404) {
			IncrementCounter(Counter::UPLOAD_ABORT); // counted only when it took
		}
	} catch (...) { // NOLINT: best effort
	}
}

bool GraphClient::DeleteItem(const string &item_id, bool permanent) {
	IncrementCounter(Counter::DELETE_ITEM);
	const string item_path = "/v1.0/drives/" + auth.drive_id + "/items/" + item_id;
	// A plain DELETE moves the item to the site's recycle bin. Permanent deletion
	// is its own Graph action, POST .../permanentDelete (a `Prefer` header on
	// DELETE is not part of the contract and was silently ignored).
	const auto res = permanent ? Write("POST", item_path + "/permanentDelete", string(), true)
	                           : Write("DELETE", item_path, string(), true);
	if (!res.Answered()) {
		ThrowTransport("delete of id '" + item_id + "'", res);
	}
	if (res.response.status == 404) {
		return false;
	}
	if (!Success(res)) {
		ThrowGraph("delete id '" + item_id + "'", res.response.status, res.response.body);
	}
	return true;
}

namespace {

//! Split a root-relative path into its parent path and final name.
void SplitParent(const string &root_relative, string &parent, string &name) {
	auto slash = root_relative.find_last_of('/');
	parent = (slash == string::npos) ? string() : root_relative.substr(0, slash);
	name = (slash == string::npos) ? root_relative : root_relative.substr(slash + 1);
}

} // namespace

void GraphClient::MoveByPath(const string &source_root_relative, const string &target_root_relative) {
	// A file written moments ago may not be found by its path yet (hld §7a):
	// a few looks, with backoff, before calling it missing.
	auto src = StatByPath(source_root_relative);
	for (int attempt = 1; !src.found && attempt <= 4; attempt++) {
		Pause(attempt, 0);
		src = StatByPath(source_root_relative);
	}
	if (!src.found) {
		throw IOException("sharepoint: move source '%s' does not exist", source_root_relative.c_str());
	}
	MoveById(src.id, source_root_relative, target_root_relative);
}

void GraphClient::MoveById(const string &item_id, const string &source_root_relative,
                           const string &target_root_relative) {
	string parent, name;
	SplitParent(target_root_relative, parent, name);
	// Address the new parent by drive + item id rather than by a path string:
	// nothing user-controlled is interpreted as a path inside the body, and the
	// item can only ever move within this secret's drive.
	auto dest_parent = StatByPath(parent);
	if (!dest_parent.found || !dest_parent.is_folder) {
		throw IOException("sharepoint: move target folder '%s' does not exist", parent.c_str());
	}
	picojson::object parent_ref;
	parent_ref["driveId"] = picojson::value(auth.drive_id);
	parent_ref["id"] = picojson::value(dest_parent.id);
	picojson::object body;
	body["parentReference"] = picojson::value(parent_ref);
	body["name"] = picojson::value(name);

	// Replace an existing target, as a local rename does. DuckDB's COPY writes a
	// tmp_ file and moves it onto the final name, so without this every re-run
	// of a COPY fails with 409 nameAlreadyExists.
	string path = "/v1.0/drives/" + auth.drive_id + "/items/" + item_id + "?@microsoft.graph.conflictBehavior=replace";
	IncrementCounter(Counter::MOVE);
	const auto res = Write("PATCH", path, picojson::value(body).serialize(), true);
	if (!res.Answered()) {
		ThrowTransport("move '" + source_root_relative + "' -> '" + target_root_relative + "'", res);
	}
	if (!Success(res)) {
		// A move onto a FOLDER's name conflicts (409 nameAlreadyExists, even with
		// replace; verified 2026-11-07): name the cause.
		if (res.response.status == 409) {
			auto existing = StatByPath(target_root_relative);
			if (existing.found && existing.is_folder) {
				throw IOException("sharepoint: cannot move '%s' onto 'sharepoint://%s': it is a folder, not a file",
				                  source_root_relative.c_str(), target_root_relative.c_str());
			}
		}
		ThrowGraph("move '" + source_root_relative + "' -> '" + target_root_relative + "'", res.response.status,
		           res.response.body);
	}
}

void GraphClient::CreateFolder(const string &root_relative_path) {
	IncrementCounter(Counter::CREATE_FOLDER);
	string parent, name;
	SplitParent(root_relative_path, parent, name);

	string path = parent.empty()
	                  ? "/v1.0/drives/" + auth.drive_id + "/root/children"
	                  : "/v1.0/drives/" + auth.drive_id + "/root:/" + EncodeGraphPath(parent) + ":/children";
	// conflictBehavior=fail so a pre-existing item is a 409 we then inspect,
	// never a duplicate.
	picojson::object body;
	body["name"] = picojson::value(name);
	body["folder"] = picojson::value(picojson::object());
	body["@microsoft.graph.conflictBehavior"] = picojson::value(string("fail"));
	const auto res = Write("POST", path, picojson::value(body).serialize(), true);
	if (!res.Answered()) {
		ThrowTransport("create folder '" + root_relative_path + "'", res);
	}
	if (res.response.status == 409) {
		// Idempotent only if what exists is a FOLDER; a file of that name is a
		// real conflict.
		auto existing = StatByPath(root_relative_path);
		if (existing.found && existing.is_folder) {
			return;
		}
		throw IOException("sharepoint: cannot create folder '%s': a file with that name exists",
		                  root_relative_path.c_str());
	}
	if (!Success(res)) {
		ThrowGraph("create folder '" + root_relative_path + "'", res.response.status, res.response.body);
	}
}

vector<ChildEntry> GraphClient::ListChildren(const string &folder_root_relative_path, bool *found) {
	vector<ChildEntry> out;
	string next = folder_root_relative_path.empty()
	                  ? "/v1.0/drives/" + auth.drive_id + "/root/children?$select=name,folder,file&$top=200"
	                  : "/v1.0/drives/" + auth.drive_id + "/root:/" + EncodeGraphPath(folder_root_relative_path) +
	                        ":/children?$select=name,folder,file&$top=200";
	if (found) {
		*found = true;
	}
	// 200 entries a page: 5000 pages is a million children in one folder, far
	// beyond anything SharePoint serves well. A nextLink chain longer than that
	// is a server bug, and must not loop forever.
	constexpr int kMaxListPages = 5000;
	int pages = 0;
	while (!next.empty()) {
		if (++pages > kMaxListPages) {
			throw IOException("sharepoint: listing '%s' exceeded %d pages", folder_root_relative_path.c_str(),
			                  kMaxListPages);
		}
		IncrementCounter(Counter::LIST_PAGE);
		const auto res = Get(next);
		if (!res.Answered()) {
			ThrowTransport("list of '" + folder_root_relative_path + "'", res);
		}
		if (res.response.status == 404) {
			if (found) {
				*found = false;
			}
			return out; // an absent folder lists as empty
		}
		if (!Success(res)) {
			ThrowGraph("list '" + folder_root_relative_path + "'", res.response.status, res.response.body);
		}
		picojson::value v;
		if (!picojson::parse(v, res.response.body).empty() || !v.is<picojson::object>()) {
			throw IOException("sharepoint: unexpected children response");
		}
		auto &o = v.get<picojson::object>();
		auto vals = o.find("value");
		if (vals != o.end() && vals->second.is<picojson::array>()) {
			for (auto &e : vals->second.get<picojson::array>()) {
				if (!e.is<picojson::object>()) {
					continue;
				}
				auto &eo = e.get<picojson::object>();
				ChildEntry ce;
				auto nm = eo.find("name");
				if (nm != eo.end() && nm->second.is<string>()) {
					ce.name = nm->second.get<string>();
				}
				ce.is_folder = eo.find("folder") != eo.end();
				out.push_back(std::move(ce));
			}
		}
		// Paging: @odata.nextLink is an ABSOLUTE URL. The token goes to the
		// configured Graph host only, so take the path+query.
		next.clear();
		auto nl = o.find("@odata.nextLink");
		if (nl != o.end() && nl->second.is<string>()) {
			next = GraphPathOfLink(nl->second.get<string>());
		}
	}
	return out;
}

string GraphClient::WorkbookCall(const string &method, const string &item_id, const string &resource,
                                 const string &json_body, const string &session_id, const string &what, bool idempotent,
                                 int *status) {
	IncrementCounter(Counter::WORKBOOK);
	const string path = "/v1.0/drives/" + auth.drive_id + "/items/" + item_id + "/workbook/" + resource;
	const bool read = method == "GET";
	auto request = NewRequest(method, auth.graph_endpoint, path, read ? http::Repeat::SAFE : RepeatOf(idempotent));
	if (!session_id.empty()) {
		request.headers = {{"workbook-session-id", session_id}};
	}
	if (!read) {
		request.body = json_body;
		request.content_type = "application/json";
	}
	const auto res = Send(std::move(request));
	if (!res.Answered()) {
		ThrowTransport(method + " " + what, res, MaybeApplied(res, idempotent));
	}
	if (status) {
		*status = res.response.status;
		if (res.response.status == 404) {
			return string();
		}
	}
	if (res.response.status == 404) {
		string code, message;
		ParseGraphError(res.response.body, code, message);
		throw InvalidInputException("sharepoint: %s not found (Graph %s: %s)", what.c_str(), code.c_str(),
		                            message.c_str());
	}
	if (!Success(res)) {
		ThrowGraph((read ? "read " : "write ") + what, res.response.status, res.response.body,
		           MaybeApplied(res, read || idempotent));
	}
	return res.response.body;
}

string GraphClient::GraphGet(const string &path, const string &what, int *status, const string &prefer) {
	IncrementCounter(Counter::SHAREPOINT_LIST);
	auto request = NewRequest("GET", auth.graph_endpoint, path, http::Repeat::SAFE);
	if (!prefer.empty()) {
		request.headers = {{"Prefer", prefer}};
	}
	const auto res = Send(std::move(request));
	if (!res.Answered()) {
		ThrowTransport("reading " + what, res);
	}
	if (res.response.status == 404) {
		if (status) {
			*status = 404;
			return string();
		}
		string code, message;
		ParseGraphError(res.response.body, code, message);
		throw InvalidInputException("sharepoint: %s not found (Graph %s: %s)", what.c_str(), code.c_str(),
		                            message.c_str());
	}
	if (status) {
		*status = res.response.status;
	}
	if (!Success(res)) {
		ThrowGraph("read " + what, res.response.status, res.response.body);
	}
	return res.response.body;
}

string GraphClient::GraphSend(const string &method, const string &path, const string &json_body, const string &what,
                              bool idempotent, const string &content_type) {
	IncrementCounter(Counter::SHAREPOINT_LIST);
	const auto res = Write(method, path, json_body, idempotent, content_type);
	if (!res.Answered()) {
		ThrowTransport(method + " " + what, res, MaybeApplied(res, idempotent));
	}
	if (!Success(res)) {
		ThrowGraph("write " + what, res.response.status, res.response.body, MaybeApplied(res, idempotent));
	}
	return res.response.body;
}

string GraphClient::WorkbookGet(const string &item_id, const string &resource, const string &what) {
	return WorkbookCall("GET", item_id, resource, string(), string(), what, true, nullptr);
}

int SharepointRestGet(const AuthContext &rest, const string &host, const string &path, string &body) {
	IncrementCounter(Counter::SHAREPOINT_LIST);
	const string base = "https://" + host;
	TokenSourceLogin login(*rest.tokens, base, rest.credential_fp);
	auto request = NewRequest("GET", base, path, http::Repeat::SAFE);
	request.headers = {{"Accept", "application/json;odata=nometadata"}};
	const auto res = SendWithLogin(*rest.scope, std::move(request), login);
	if (!res.Answered()) {
		ThrowTransport("a request to " + host, res);
	}
	body = res.response.body;
	return res.response.status;
}

} // namespace sharepoint
} // namespace duckdb
