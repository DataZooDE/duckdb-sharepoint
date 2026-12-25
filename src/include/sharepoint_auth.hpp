#pragma once

#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"

namespace datazoo {
namespace http {
class Authenticator;
} // namespace http
} // namespace datazoo

namespace duckdb {

class ClientContext;
class FileOpener;

namespace sharepoint {

class RequestScope;

// ---------------------------------------------------------------------------
// Everything a Graph call needs to identify itself and locate its data,
// resolved from the active `sharepoint` secret. Cheap to copy: built per
// open, holds the login and the drive it addresses.
// ---------------------------------------------------------------------------
struct AuthContext {
	//! The query the requests are made for.
	shared_ptr<RequestScope> scope;
	//! Supplies `Authorization: Bearer <token>` for each request to Graph, or to
	//! the SharePoint host of GetSharepointRestAuth.
	shared_ptr<datazoo::http::Authenticator> login;
	//! The Graph drive id (`b!...`) every path hangs off. Resolved from the
	//! secret's DRIVE_ID, or derived from SITE_ID (the site's default document
	//! library) when only a site was given, or the signed-in user's own
	//! OneDrive when a user sign-in names neither.
	string drive_id;
	//! Graph's driveType ("personal", "business", "documentLibrary"); empty when
	//! unknown -- it is only looked up with the user's own OneDrive.
	string drive_type;
	//! Graph base URL (sharepoint_graph_endpoint), no trailing slash.
	string graph_endpoint;
	//! Fingerprint of the credentials and cloud alone: with another drive id,
	//! the identity of the same principal on that drive (browser URLs, #95).
	string credential_fp;

	//! Identity fingerprint: SHA-256 over the credential material, the Graph
	//! cloud and the drive -- the key any per-identity cache (block cache) must
	//! include so one principal never sees another's bytes. Never the secret's
	//! name: a recreated or per-connection secret can reuse a name with
	//! different credentials.
	string identity;
};

//! Resolve through the FileOpener, not a ClientContext: DuckDB opens an
//! ATTACHed database file with a database-level opener that has no client
//! connection, and secrets and settings are still reachable through it.
//!
//! Resolve the `sharepoint` secret in scope for `path`, obtaining (and
//! caching until it nears expiry) a bearer token. Throws a DuckDB exception
//! with a fix-teaching message when no secret matches, credentials are
//! rejected, or the drive cannot be resolved.
//!
//! Token acquisition:
//!   * PROVIDER client_credentials -> POST {login}/{tenant}/oauth2/v2.0/token
//!     with grant_type=client_credentials & scope={graph_scope}.
//!   * PROVIDER config with ACCESS_TOKEN -> used as-is (never refreshed).
//!   * PROVIDER config with REFRESH_TOKEN -> grant_type=refresh_token
//!     (client_secret only when the secret has one).
//!   * PROVIDER device_code / authorization_code -> the delegated sign-in on
//!     first use (sharepoint_delegated_flow.hpp), the refresh token stored
//!     back into the secret, then grant_type=refresh_token as a public client.
//!
//! `require_drive` true is for files: a secret of a signed-in user that names
//! no drive (no SITE_URL, DRIVE_ID or SITE_ID) means the user's own OneDrive.
//! False: such a secret is accepted with an empty drive_id and /me/drive is not
//! asked -- for what hangs off no drive (discovery #95, mail, tasks) or off a
//! site, which the caller must then be named (lists, OneNote).
AuthContext GetAuthContext(optional_ptr<FileOpener> opener, const string &path, bool require_drive = true);
//! For a function on something else than files (a list, mail, ...), which hangs
//! off the secret of the drive root. Throws if enable_external_access is off.
AuthContext GetAuthContext(ClientContext &context, bool require_drive = true);
//! For a function that names a file or a folder. With enable_external_access
//! off it has to be in allowed_directories or allowed_paths.
AuthContext GetFileAuthContext(ClientContext &context, const string &path);

//! A path as the filesystem works on it (#95): `path` is a sharepoint://
//! path on `auth.drive_id`. A sharepoint:// path is itself, on the secret's
//! drive. A browser URL is resolved -- a direct one to its library and the
//! path in it (`web_prefix` = the library's webUrl, to map results back), a
//! sharing link to "sharepoint://id:<item>" on the item's drive. Cached.
struct ResolvedPath {
	AuthContext auth;
	string path;
	string web_prefix;
};
ResolvedPath ResolveSharepointPath(optional_ptr<FileOpener> opener, const string &path);
//! For a function: see GetFileAuthContext.
ResolvedPath ResolveSharepointPath(ClientContext &context, const string &path);
//! For removing a file: also after the query was stopped (RequestScope::OutliveQuery).
ResolvedPath ResolvePathToRemove(optional_ptr<FileOpener> opener, const string &path);

//! `root_relative` (a path in target's drive) as the caller wrote paths: a
//! browser URL under the same library, or a sharepoint:// path.
string WebPathOf(const ResolvedPath &target, const string &root_relative);

//! The secret of the drive root, for SharePoint's own REST API on `host`
//! ("contoso.sharepoint.com"; #97: list attachments, which Graph has no API
//! for). Same credentials, resource https://<host>; no drive.
//! `client_secret_app` is set for PROVIDER client_credentials, whose app-only
//! tokens that API refuses -- for the error message.
AuthContext GetSharepointRestAuth(ClientContext &context, const string &host, bool &client_secret_app);

//! True if any `sharepoint` secret exists at all (whatever its scope). Lets
//! FileExists answer core's speculative probes with false when the extension
//! is simply unconfigured, while user-facing calls still get the loud
//! "no secret configured" error from GetAuthContext.
bool HasAnySharepointSecret(optional_ptr<FileOpener> opener);

} // namespace sharepoint
} // namespace duckdb
