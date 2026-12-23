#pragma once
// Every request of this extension goes out here, over datazoo-http.

#include "sharepoint_wire.hpp"

#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"

#include <cstdint>

namespace duckdb {

class ClientContext;
class DatabaseInstance;
class FileOpener;

namespace sharepoint {

class CleanUpEnd;

//! The query that requests are made for: it can be stopped, and it has a log. A
//! file handle outlives neither by contract, so it is held weakly: without a
//! query (a database file attached from SharePoint) a request runs to its end
//! and is logged for the database.
class RequestScope {
public:
	//! For the file system: DuckDB has already asked whether the path is allowed.
	explicit RequestScope(optional_ptr<FileOpener> opener);
	//! For a function that names its `file` itself, or one that reads something
	//! else than files (`file` empty).
	RequestScope(ClientContext &context, string file);

	//! For taking away what a query wrote. If the query is to stop already -- after
	//! Ctrl-C, and after every error -- the requests of this scope are sent all the
	//! same: each has a few seconds, and they end when the site does not answer.
	void OutliveQuery();
	//! For what outlives the statement that opened it, such as an attached
	//! database file: every connection reads it, on its own threads. A context
	//! may be used by its own running query only, so from here on requests run to
	//! their end and are logged for the database.
	void LeaveQuery() {
		query.reset();
	}
	//! No user may be asked for anything.
	bool Outlives() const {
		return clean_up != nullptr;
	}

	//! Throws PermissionException if enable_external_access is off, unless the
	//! file is in allowed_directories or allowed_paths. Asked before every
	//! request, as a prepared statement or an attached catalog can be older than
	//! the setting; whoever starts a browser or a program asks too.
	void RequireAccess() const;
	//! Throws DuckDB's own error if the query is to stop (Ctrl-C, max_execution_time).
	void Check() const;
	//! For the end of a clean-up.
	void SawAttempt(const http::Attempt &attempt) const;
	//! Asked while a request or a pause is under way. Valid as long as this is.
	http::Canceller Canceller() const;
	//! Sleep before the attempt after `failed_attempt`, by the shared policy
	//! (BackoffDelayMs). Throws like Check().
	void Pause(int failed_attempt, int retry_after_seconds) const;
	//! One entry in DuckDB's HTTP log.
	void Log(const http::Request &request, const http::Attempt &attempt) const;

private:
	weak_ptr<ClientContext> query;
	weak_ptr<DatabaseInstance> database;
	bool check_access = false;
	shared_ptr<CleanUpEnd> clean_up; // if it outlives the query
	string file;
};

//! How long the caller waits for an answer.
enum class Urgency {
	//! As long as the query runs.
	QUERY,
	//! Tidying up after a query that may have been stopped: not stopped itself,
	//! but given up after a few seconds.
	CLEAN_UP
};

//! `path` with its query on `base` ("https://host"). A GET is Repeat::SAFE;
//! anything else says what doing it twice would do.
http::Request NewRequest(const string &method, const string &base, const string &path, http::Repeat repeat);

//! A request to Graph or to SharePoint's REST API: throttling, server errors
//! and lost connections are repeated, a refused token is replaced once. The
//! last attempt; without an answer its response.status is 0. Throws if the
//! query is stopped or there is no token.
http::Attempt SendWithLogin(const RequestScope &scope, http::Request request, http::Authenticator &login,
                            Urgency urgency = Urgency::QUERY);

//! A request to one of Graph's pre-authenticated URLs, sent byte for byte: it is
//! signed over its exact query (docs/hld.md 7a), and it is a credential of its
//! own. So there is no way to give this a login, and no redirect is followed.
//! `request` has everything but the address. Throws InvalidInputException for
//! anything but a well-formed https URL.
http::Attempt SendSigned(const RequestScope &scope, const string &url, http::Request request, int tries,
                         Urgency urgency = Urgency::QUERY);

//! A GET to a service next to this program, such as Azure's managed identity
//! endpoint: it is there at once or not at all, so it is asked once and not
//! waited for. Plain http is allowed.
http::Attempt SendToThisMachine(const RequestScope &scope, const string &url, http::Request request);

} // namespace sharepoint
} // namespace duckdb
