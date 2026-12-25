// Token acquisition + caching for the `sharepoint` secret.
//
// Proven by the live SQL suite (`make test_live`) against a real tenant.
//
// Every cache here is keyed by a SHA-256 fingerprint of the credential
// material -- never by the secret's name: a temporary secret is per
// connection, so one name can mean different credentials, and a name-keyed
// cache would serve one principal's token to another (the bug the sibling
// gdrive documents and fixed the same way).
#include "sharepoint_auth.hpp"
#include "sharepoint_certificate.hpp"
#include "sharepoint_token_policy.hpp"
#include "sharepoint_delegated.hpp"
#include "sharepoint_delegated_flow.hpp"
#include "sharepoint_graph_reply.hpp"
#include "sharepoint_identity.hpp"
#include "sharepoint_login.hpp"
#include "sharepoint_secret.hpp"
#include "sharepoint_weburl.hpp"
#include "sharepoint_uri.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/file_opener.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

#include <picojson.h>

#include <openssl/evp.h>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>
#include "duckdb_compat.hpp"

namespace duckdb {
namespace sharepoint {

namespace {

mutex g_cache_lock;
unordered_map<string, string> g_site_drives; // fingerprint of (credentials, site) -> drive id
//! A signed-in user's own OneDrive: (drive id, driveType), per credentials.
unordered_map<string, pair<string, string>> g_own_drives;
//! Browser URLs (#95): a site's document libraries (drive id, webUrl), and
//! what a sharing link points at ("drive id|item id"), per credentials.
unordered_map<string, vector<pair<string, string>>> g_site_libraries;
unordered_map<string, string> g_shared_items;

//! SHA-256 (hex) of length-prefixed credential material. Hashed so no
//! credential sits in a map key, and a cryptographic hash so distinct
//! credentials cannot collide into a shared token.
string Fingerprint(const vector<string> &parts) {
	const string framed = FrameCredentialMaterial(parts);
	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int digest_len = 0;
	if (EVP_Digest(framed.data(), framed.size(), digest, &digest_len, EVP_sha256(), nullptr) != 1) {
		// Never fail open onto a weaker key -- that is the cross-tenant bug.
		throw IOException("sharepoint: could not fingerprint the credentials (SHA-256 unavailable)");
	}
	static const char *kHex = "0123456789abcdef";
	string hex;
	hex.reserve(digest_len * 2);
	for (unsigned int i = 0; i < digest_len; i++) {
		hex.push_back(kHex[(digest[i] >> 4) & 0xF]);
		hex.push_back(kHex[digest[i] & 0xF]);
	}
	return hex;
}

//! A delegated secret's cache identity: SHA-256 over the refresh token it was
//! FIRST given (REFRESH_TOKEN at creation, or the sign-in's). Stored beside the
//! token as refresh_token_lineage when a token is written back, so the
//! credential fingerprint survives rotation -- keying on the CURRENT token
//! would orphan the token cache and the drive-identity keys on
//! every refresh. Still per user: no two sign-ins share a first token.
string LineageOf(const string &refresh_token) {
	return refresh_token.empty() ? string() : Fingerprint({"refresh-token-lineage", refresh_token});
}

// Read a field from a KeyValueSecret, empty string if absent.
string SecretField(const KeyValueSecret &secret, const char *key) {
	Value v;
	if (secret.TryGetValue(key, v) && !v.IsNull()) {
		return v.ToString();
	}
	return string();
}

//! One lock per key, for as long as the process runs.
shared_ptr<mutex> LockFor(const string &key) {
	static mutex locks_guard;
	static unordered_map<string, shared_ptr<mutex>> locks;
	lock_guard<mutex> guard(locks_guard);
	auto &lock = locks[key];
	if (!lock) {
		lock = make_shared_ptr<mutex>();
	}
	return lock;
}

// The `sharepoint` secret in scope for `path`, or throw a teaching error.
//
// Returns the SecretMatch BY VALUE and the caller must keep it alive while it
// reads the secret: the match owns a deep clone of the SecretEntry (a
// unique_ptr), so a reference into it dangles the moment the match is
// destroyed. Returning `const KeyValueSecret &` here was a use-after-free that
// surfaced on the first live run as "the secret gives neither DRIVE_ID nor
// SITE_ID" for a secret that plainly had one.
SecretMatch LookupSecret(optional_ptr<FileOpener> opener, const string &path) {
	auto secret_manager = FileOpener::TryGetSecretManager(opener);
	auto transaction = FileOpener::TryGetCatalogTransaction(opener);
	if (!secret_manager || !transaction) {
		throw InvalidInputException("sharepoint: '%s' was opened without a database context, so no secret can be "
		                            "looked up",
		                            path);
	}
	auto match = secret_manager->LookupSecret(*transaction, path, kSecretTypeName);
	if (!match.HasMatch()) {
		// A secret may EXIST and still not apply: DuckDB's SCOPE clause limits
		// which paths a secret covers, and SCOPE is easy to reach for when the
		// OAuth scope (GRAPH_SCOPE) was meant. "No secret configured" would send
		// that user off to create a second one that does not match either.
		if (HasAnySharepointSecret(opener)) {
			throw InvalidInputException(
			    "sharepoint: a `sharepoint` secret exists, but none applies to '%s'. A secret's SCOPE clause "
			    "limits which paths it covers (the OAuth scope option is GRAPH_SCOPE, not SCOPE). Check: "
			    "SELECT name, scope FROM duckdb_secrets();",
			    path);
		}
		throw InvalidInputException(
		    "sharepoint: no `sharepoint` secret configured for '%s'. Create one, e.g.\n"
		    "  CREATE SECRET sp (TYPE sharepoint, PROVIDER client_credentials,\n"
		    "                    TENANT_ID '...', CLIENT_ID '...', CLIENT_SECRET '...', SITE_URL 'https://contoso.sharepoint.com/sites/Sales');",
		    path);
	}
	return match;
}

// GET `path` on Graph with the usual retries; the reply's JSON object, or
// throw naming `what`. A 404 says `not_found` instead; `hint` follows any
// other HTTP error.
picojson::object GraphGetObject(const AuthContext &auth, const string &path, const string &what,
                                const string &not_found, const string &hint = string()) {
	const auto res =
	    SendWithLogin(*auth.scope, NewRequest("GET", auth.graph_endpoint, path, http::Repeat::SAFE), *auth.login);
	if (!res.Answered()) {
		throw IOException("sharepoint: could not resolve %s: %s", what, res.error);
	}
	const int status = res.response.status;
	if (status == 404 && !not_found.empty()) {
		throw InvalidInputException("sharepoint: %s", not_found);
	}
	if (status < 200 || status >= 300) {
		throw IOException("sharepoint: could not resolve %s (HTTP %d)%s", what, status, hint);
	}
	picojson::value v;
	if (!picojson::parse(v, res.response.body).empty() || !v.is<picojson::object>()) {
		throw IOException("sharepoint: unexpected response resolving %s", what);
	}
	return v.get<picojson::object>();
}

string JsonString(const picojson::object &o, const char *key) {
	auto it = o.find(key);
	return it != o.end() && it->second.is<string>() ? it->second.get<string>() : string();
}

// The Graph site id of a SITE_URL ("https://contoso.sharepoint.com/sites/Sales").
string SiteIdOfUrl(const AuthContext &auth, const SharepointWebUrl &url, const string &site_url) {
	string address = url.host;
	if (!url.site_path.empty()) {
		address += ":";
		for (auto &segment : StringUtil::Split(url.site_path, '/')) {
			address += "/" + PercentEncodeSegment(segment);
		}
	}
	const string what = "site '" + site_url + "'";
	auto site = GraphGetObject(auth, "/v1.0/sites/" + address + "?$select=id", what,
	                           what + " not found -- check the address, or, for an app with Sites.Selected, grant "
	                                  "it this site (README: Least privilege)");
	auto id = JsonString(site, "id");
	if (id.empty()) {
		throw IOException("sharepoint: %s has no id", what);
	}
	return id;
}

// The signed-in user's own OneDrive, for a user sign-in that names no site or
// drive (as duckdb-gdrive's "no DRIVE_ID means My Drive"). The cache key holds
// the credential fingerprint, so another user's secret asks again.
pair<string, string> OwnDrive(const AuthContext &auth) {
	const string cache_key = Fingerprint({auth.credential_fp, auth.graph_endpoint, "me/drive"});
	{
		lock_guard<mutex> guard(g_cache_lock);
		auto it = g_own_drives.find(cache_key);
		if (it != g_own_drives.end()) {
			return it->second;
		}
	}
	const string what = "your own OneDrive (the secret names no SITE_URL, DRIVE_ID or SITE_ID)";
	auto drive = GraphGetObject(
	    auth, "/v1.0/me/drive?$select=id,driveType", what, string(),
	    ". This needs a signed-in user who has a OneDrive: an app-only ACCESS_TOKEN has no user. Otherwise add "
	    "SITE_URL, DRIVE_ID or SITE_ID to the secret.");
	const pair<string, string> own(JsonString(drive, "id"), JsonString(drive, "driveType"));
	if (own.first.empty()) {
		throw IOException("sharepoint: %s has no id", what);
	}
	lock_guard<mutex> guard(g_cache_lock);
	g_own_drives[cache_key] = own;
	return own;
}

// Resolve the drive the paths hang off. Prefer an explicit DRIVE_ID; else the
// site's (SITE_ID, or SITE_URL from the browser) default document library, or
// the one named DRIVE, or -- for a SITE_URL that goes on into a library --
// that library. Cached per credentials + site + library. Without any of them,
// "" when `require_drive` is false (sharepoint_sites() needs no drive), else
// the user's own OneDrive, which also sets auth.drive_type.
string ResolveDriveId(const KeyValueSecret &secret, AuthContext &auth, bool require_drive) {
	string drive_id = SecretField(secret, "drive_id");
	if (!drive_id.empty()) {
		return drive_id;
	}
	string site_id = SecretField(secret, "site_id");
	const string site_url = SecretField(secret, "site_url");
	const string drive_name = SecretField(secret, "drive");
	if (site_id.empty() && site_url.empty()) {
		if (!require_drive) {
			return string();
		}
		const string provider = duckdb_compat::Str(secret.GetProvider());
		if (MayUseOwnDrive(provider)) {
			const auto own = OwnDrive(auth);
			auth.drive_type = own.second;
			return own.first;
		}
		throw InvalidInputException(
		    "sharepoint: the secret gives no SITE_URL, DRIVE_ID or SITE_ID, so there is no drive to address "
		    "(PROVIDER %s has no signed-in user, so no OneDrive of its own). "
		    "Add the site's address from the browser, e.g. SITE_URL 'https://contoso.sharepoint.com/sites/Sales' "
		    "(SELECT * FROM sharepoint_sites() lists the sites you can reach).",
		    provider);
	}
	// A site's libraries do not move; resolve once per (credentials, cloud,
	// site, library) instead of extra Graph calls per file operation.
	const string cache_key = Fingerprint({auth.credential_fp, auth.graph_endpoint, site_id, site_url, drive_name});
	{
		lock_guard<mutex> guard(g_cache_lock);
		auto it = g_site_drives.find(cache_key);
		if (it != g_site_drives.end()) {
			return it->second;
		}
	}
	SharepointWebUrl url;
	if (site_id.empty()) {
		url = ParseSharepointWebUrl(site_url).url; // validated by CREATE SECRET
		site_id = SiteIdOfUrl(auth, url, site_url);
	}
	const string site_what = site_url.empty() ? "SITE_ID '" + site_id + "'" : "SITE_URL '" + site_url + "'";
	if (!drive_name.empty() || !url.rest.empty()) {
		auto drives = GraphGetObject(auth, "/v1.0/sites/" + site_id + "/drives?$select=id,name,webUrl",
		                             "the document libraries of " + site_what, string());
		string names;
		int best = -1;
		auto values = drives.find("value");
		if (values != drives.end() && values->second.is<picojson::array>()) {
			for (auto &d : values->second.get<picojson::array>()) {
				if (!d.is<picojson::object>()) {
					continue;
				}
				const auto &o = d.get<picojson::object>();
				const auto name = JsonString(o, "name");
				names += (names.empty() ? "" : ", ") + string("'") + name + "'";
				if (!drive_name.empty()) {
					if (StringUtil::CIEquals(name, drive_name)) {
						drive_id = JsonString(o, "id");
					}
				} else {
					const int covered = MatchDriveWebUrl(url, JsonString(o, "webUrl"));
					if (covered > best) {
						best = covered;
						drive_id = JsonString(o, "id");
					}
				}
			}
		}
		if (drive_id.empty()) {
			throw InvalidInputException("sharepoint: %s has no document library %s; it has %s", site_what,
			                            drive_name.empty() ? string("at that address") : "named '" + drive_name + "'",
			                            names.empty() ? string("none") : names);
		}
	} else {
		auto drive = GraphGetObject(auth, "/v1.0/sites/" + site_id + "/drive?$select=id",
		                            "the default document library of " + site_what, string());
		drive_id = JsonString(drive, "id");
		if (drive_id.empty()) {
			throw IOException("sharepoint: the default document library of %s has no id", site_what);
		}
	}
	lock_guard<mutex> guard(g_cache_lock);
	g_site_drives[cache_key] = drive_id;
	return drive_id;
}

struct SignInResult {
	string refresh_token;
	string lineage;
};

//! Run the delegated sign-in for a secret that has no refresh token yet, store
//! the refresh token back into the secret (guarded: see WriteBackRefreshToken),
//! and seed the token cache with the access token it came with.
//!
//! Serialised per secret: a multi-file scan opens files on several threads at
//! once, and each must not print its own device code. Under the lock the
//! secret is RE-READ from the secret manager -- no side cache -- so the threads
//! that waited find the refresh token the first one stored, while a secret
//! recreated without REFRESH_TOKEN (the documented recovery) or for another
//! user really does sign in again.
SignInResult SignIn(optional_ptr<FileOpener> opener, const shared_ptr<RequestScope> &query, const SecretMatch &match, const string &path,
                    const string &provider, const string &login_endpoint, const string &tenant,
                    const string &client_id, const string &scope,
                    const std::function<string(const string &)> &fingerprint_for) {
	const string secret_name = duckdb_compat::Str(match.GetSecret().GetName());
	auto client_context = FileOpener::TryGetClientContext(opener);
	if (!client_context) {
		throw IOException("sharepoint secret '%s' (PROVIDER %s) has no refresh token yet, and '%s' was opened "
		                  "without a client connection (e.g. by ATTACH), so it cannot sign in or store the result. "
		                  "Sign in first with any query on a sharepoint:// path from a regular connection, or pass "
		                  "REFRESH_TOKEN.",
		                  secret_name, provider, path);
	}
	// One sign-in at a time per secret (it can wait minutes for a human);
	// other secrets are not held up.
	auto signin_lock = LockFor(Fingerprint({"signin", secret_name, match.secret_entry->storage_mode, provider,
	                                            tenant, client_id, scope, login_endpoint}));
	unique_lock<mutex> signin_guard(*signin_lock, std::try_to_lock);
	while (!signin_guard.owns_lock() && !signin_guard.try_lock()) {
		query->Check(); // Ctrl-C
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}

	const auto stored = RefetchDelegatedState(*client_context, match);
	if (!stored.present) {
		throw IOException("sharepoint secret '%s' was replaced or dropped while '%s' was being opened; run the "
		                  "statement again.",
		                  secret_name, path);
	}
	if (!stored.refresh_token.empty()) {
		// Another thread signed in while this one waited for the lock.
		return SignInResult {stored.refresh_token,
		                     stored.lineage.empty() ? LineageOf(stored.refresh_token) : stored.lineage};
	}

	DelegatedFlowConfig cfg;
	cfg.secret_name = secret_name;
	cfg.provider = provider;
	cfg.login_endpoint = login_endpoint;
	cfg.tenant = tenant;
	cfg.client_id = client_id;
	cfg.scope = scope;
	oauth2::TokenAnswer tokens;
	if (provider == "device_code") {
		Value timeout;
		if (FileOpener::TryGetCurrentSetting(opener, "sharepoint_device_code_timeout_seconds", timeout) &&
		    !timeout.IsNull()) {
			cfg.timeout_seconds = timeout.GetValue<int64_t>();
		}
		tokens = RunDeviceCodeFlow(query, cfg);
	} else {
		const auto &kv = dynamic_cast<const KeyValueSecret &>(match.GetSecret());
		int port = 8020;
		ParseRedirectPort(SecretField(kv, "redirect_port"), port); // validated at CREATE SECRET
		cfg.redirect_port = port;
		tokens = RunAuthorizationCodeFlow(query, cfg);
	}
	if (tokens.refresh_token.empty()) {
		throw IOException("sharepoint secret '%s' (PROVIDER %s): the sign-in succeeded but Entra ID issued no "
		                  "refresh token. GRAPH_SCOPE must include offline_access, and the app must have it "
		                  "consented.",
		                  secret_name, provider);
	}

	// Store the refresh token in the secret -- on disk for a PERSISTENT one --
	// so this is the last prompt. Skipped if the secret was replaced or dropped
	// during the sign-in (this statement still uses the tokens). Then cache the
	// access token it came with, so this statement does not mint a second one.
	const string lineage = LineageOf(tokens.refresh_token);
	WriteBackRefreshToken(*client_context, match, string(), tokens.refresh_token, lineage);
	Tokens().Seed(fingerprint_for(lineage), tokens);
	return SignInResult {tokens.refresh_token, lineage};
}

//! After a mint: if Entra rotated this credential's refresh token, write the
//! newest one back into the secret (guarded), so a restart -- or the stored
//! token's own expiry -- never falls back to a superseded token. Best effort:
//! a statement never fails because the write-back could not happen.
void PersistRotatedRefreshToken(optional_ptr<FileOpener> opener, const SecretMatch &match,
                                const string &credential_fp, const string &stored_refresh_token,
                                const string &lineage) {
	const string latest = NewestRefreshToken(credential_fp);
	if (latest.empty() || latest == stored_refresh_token) {
		return;
	}
	auto client_context = FileOpener::TryGetClientContext(opener);
	if (!client_context) {
		return; // e.g. an ATTACH opener; the next regular statement writes it
	}
	auto lock = LockFor(Fingerprint({"writeback", credential_fp}));
	lock_guard<mutex> guard(*lock);
	try {
		WriteBackRefreshToken(*client_context, match, stored_refresh_token, latest, lineage);
	} catch (std::exception &) {
		// The rotated token stays in use in-process; a later statement retries.
	}
}

//! GetAuthContext, or with `rest_host` set (#97) the same credentials for
//! SharePoint's own REST API on that host: only `login` and `credential_fp`
//! are filled, no drive is resolved.
AuthContext BuildAuthContext(const shared_ptr<RequestScope> &scope_of_query, optional_ptr<FileOpener> opener,
                             const string &path, bool require_drive, const string &rest_host,
                             bool *client_secret_app) {
	scope_of_query->RequireAccess();
	const bool rest = !rest_host.empty();
	const auto match = LookupSecret(opener, path);
	const auto &secret = dynamic_cast<const KeyValueSecret &>(match.GetSecret());

	string login_endpoint = "https://login.microsoftonline.com";
	string graph_endpoint = "https://graph.microsoft.com";
	{
		Value v;
		if (FileOpener::TryGetCurrentSetting(opener, "sharepoint_login_endpoint", v) && !v.IsNull()) {
			login_endpoint = v.ToString();
		}
		if (FileOpener::TryGetCurrentSetting(opener, "sharepoint_graph_endpoint", v) && !v.IsNull()) {
			graph_endpoint = v.ToString();
		}
	}
	// The endpoints are SESSION settings, so they are checked here, at the point
	// credentials would be sent: only Microsoft cloud hosts over https may
	// receive the client secret or a bearer token.
	if (!IsAllowedLoginEndpoint(login_endpoint)) {
		throw InvalidInputException("sharepoint: sharepoint_login_endpoint '%s' is not a Microsoft Entra ID login "
		                            "host (https://login.microsoftonline.com, .us, or the China cloud)",
		                            login_endpoint);
	}
	if (!IsAllowedGraphEndpoint(graph_endpoint)) {
		throw InvalidInputException("sharepoint: sharepoint_graph_endpoint '%s' is not a Microsoft Graph host "
		                            "(https://graph.microsoft.com, the US Gov / DoD hosts, or the China cloud)",
		                            graph_endpoint);
	}
	while (!graph_endpoint.empty() && graph_endpoint.back() == '/') {
		graph_endpoint.pop_back();
	}
	while (!login_endpoint.empty() && login_endpoint.back() == '/') {
		login_endpoint.pop_back();
	}

	//! The one site that gets the token.
	const string base = rest ? "https://" + rest_host : graph_endpoint;
	const string provider = duckdb_compat::Str(secret.GetProvider());
	if (provider == "credential_chain") {
		// No credential in the secret: the identity is the workload's. The
		// cache key covers what picks the identity (env and user-assigned id).
		const string mi_client_id = SecretField(secret, "client_id");
		const string resource = base;
		const string credential_fp =
		    Fingerprint({provider, mi_client_id, resource, login_endpoint, EnvOr("AZURE_CLIENT_ID"),
		                 EnvOr("AZURE_TENANT_ID"), EnvOr("AZURE_FEDERATED_TOKEN_FILE"), EnvOr("IDENTITY_ENDPOINT"),
		                 EnvOr("AZURE_CONFIG_DIR")});
		AuthContext auth;
		auth.scope = scope_of_query;
		auth.login = ChainLogin(scope_of_query, base, credential_fp, login_endpoint, resource, mi_client_id);
		auth.graph_endpoint = graph_endpoint;
		auth.credential_fp = credential_fp;
		if (rest) {
			return auth;
		}
		auth.login->Authorization(string(), scope_of_query->Canceller()); // credentials that do not work show first
		auth.drive_id = ResolveDriveId(secret, auth, require_drive);
		auth.identity = Fingerprint({credential_fp, graph_endpoint, auth.drive_id});
		return auth;
	}
	// The providers that sign a user in interactively (and own their secret's
	// refresh token, writing it back).
	const bool interactive = provider == "device_code" || provider == "authorization_code";
	const string tenant = SecretField(secret, "tenant_id");
	const string client_id = SecretField(secret, "client_id");
	// Never read for an interactive provider: a public client has no secret.
	const string client_secret = interactive ? string() : SecretField(secret, "client_secret");
	// PROVIDER client_certificate: the PEM file, read on every use, so a
	// renewed certificate at the same path is picked up (its content is part
	// of the fingerprint below, so it also gets a token of its own).
	string certificate_pem;
	const string certificate_password =
	    provider == "client_certificate" ? SecretField(secret, "certificate_password") : string();
	if (provider == "client_certificate") {
		const string cert_path = SecretField(secret, "certificate_path");
		std::ifstream in(cert_path, std::ios::binary);
		std::stringstream buf;
		buf << in.rdbuf();
		certificate_pem = buf.str();
		string x5t, error;
		if (!in || certificate_pem.empty()) {
			throw InvalidInputException("sharepoint: secret '%s': cannot read CERTIFICATE_PATH '%s'",
			                            duckdb_compat::Str(secret.GetName()), cert_path);
		}
		if (!CertificateThumbprint(certificate_pem, x5t, error)) {
			throw InvalidInputException("sharepoint: secret '%s': CERTIFICATE_PATH '%s': %s",
			                            duckdb_compat::Str(secret.GetName()), cert_path, error);
		}
	}
	string refresh_token = SecretField(secret, "refresh_token");
	string lineage = SecretField(secret, "refresh_token_lineage");
	if (lineage.empty()) {
		lineage = LineageOf(refresh_token);
	}
	const string configured_scope = SecretField(secret, "graph_scope");
	// App-only tokens use "<graph>/.default"; a delegated token names its
	// permissions plus offline_access (or Entra issues no refresh token). A
	// config refresh token without CLIENT_SECRET is a public-client (delegated)
	// one too.
	// SharePoint's REST API: whatever the app is consented for there, app-only
	// or delegated alike (a refresh token redeems for another resource).
	const string scope = rest                                                      ? "https://" + rest_host + "/.default"
	                     : !configured_scope.empty()                                ? configured_scope
	                     : IsDelegatedCredential(provider, !client_secret.empty()) ? DelegatedGraphScope(graph_endpoint)
	                                                                               : DefaultGraphScope(graph_endpoint);
	if (client_secret_app) {
		*client_secret_app = provider == "client_credentials";
	}

	// A config secret with ONLY an ACCESS_TOKEN is used as-is -- the caller owns
	// its lifetime. With a REFRESH_TOKEN as well, the refresh grant is used, so
	// the secret keeps working past the pasted token's expiry.
	const bool can_refresh = !refresh_token.empty() && !tenant.empty() && !client_id.empty();
	const string static_token = (provider == "config" && !can_refresh) ? SecretField(secret, "access_token") : string();

	// Everything that changes which token comes back -- and where it may be
	// sent. Two secrets (or one name recreated) share a token only if all of
	// this is identical. For a refresh-token secret the token's LINEAGE (see
	// LineageOf) is the user's identity: two users' secrets of the same name
	// never share a token, and rotation does not change the key.
	auto fingerprint_for = [&](const string &lin) {
		return Fingerprint({provider, tenant, client_id, client_secret, lin, scope, login_endpoint, static_token,
		                    certificate_pem, certificate_password});
	};
	string credential_fp = fingerprint_for(lineage);

	shared_ptr<http::Authenticator> login;
	if (rest && !static_token.empty()) {
		throw InvalidInputException("sharepoint: secret '%s' holds only an ACCESS_TOKEN, which is for Microsoft Graph; "
		                            "SharePoint's own API (list attachments) needs a token of its own -- give the "
		                            "secret a REFRESH_TOKEN, or use another provider",
		                            duckdb_compat::Str(secret.GetName()));
	}
	if (!static_token.empty()) {
		login = StaticLogin(base, credential_fp, static_token);
	} else {
		if (!IsValidTenantId(tenant)) {
			throw InvalidInputException("sharepoint: TENANT_ID must be a tenant GUID or domain (letters, digits, "
			                            "'-', '.')");
		}
		if (rest && interactive && refresh_token.empty()) {
			// GetAuthContext signs in first (the caller resolves the list through Graph).
			throw IOException("sharepoint secret '%s' has no refresh token yet: run any query on a sharepoint:// path "
			                  "first, to sign in",
			                  duckdb_compat::Str(secret.GetName()));
		}
		if (interactive && refresh_token.empty()) {
			// No refresh token yet: the interactive sign-in, once. Afterwards the
			// refresh token lives in the secret and this branch is not taken.
			const auto signed_in = SignIn(opener, scope_of_query, match, path, provider, login_endpoint, tenant, client_id, scope,
			                              fingerprint_for);
			refresh_token = signed_in.refresh_token;
			lineage = signed_in.lineage;
			credential_fp = fingerprint_for(lineage);
		}
		EntraCredential req;
		req.fingerprint = credential_fp;
		req.secret_name = duckdb_compat::Str(secret.GetName());
		req.login_endpoint = login_endpoint;
		req.tenant = tenant;
		req.provider = provider;
		req.client_id = client_id;
		req.client_secret = client_secret;
		req.certificate_pem = certificate_pem;
		req.certificate_password = certificate_password;
		req.refresh_token = refresh_token;
		req.scope = scope;
		Value max_age;
		if (FileOpener::TryGetCurrentSetting(opener, "sharepoint_debug_token_max_age_seconds", max_age) &&
		    !max_age.IsNull()) {
			if (!NormalizeMaxAgeSeconds(max_age.GetValue<int64_t>(), req.max_age_seconds)) {
				throw InvalidInputException("sharepoint_debug_token_max_age_seconds must be 0 (no cap) or positive");
			}
		}
		login = EntraLogin(scope_of_query, base, std::move(req));
	}
	AuthContext auth;
	auth.scope = scope_of_query;
	auth.login = login;
	auth.graph_endpoint = graph_endpoint;
	auth.credential_fp = credential_fp;
	if (rest) {
		return auth;
	}
	login->Authorization(string(), scope_of_query->Canceller()); // credentials that do not work show first
	if (interactive) {
		PersistRotatedRefreshToken(opener, match, credential_fp, refresh_token, lineage);
	}

	auth.drive_id = ResolveDriveId(secret, auth, require_drive);
	// Keys every per-identity cache downstream (block cache) and the
	// same-drive check on moves: credentials + cloud + drive.
	auth.identity = Fingerprint({credential_fp, graph_endpoint, auth.drive_id});
	return auth;
}

optional_ptr<FileOpener> OpenerOf(ClientContext &context) {
	return ClientData::Get(context).file_opener.get();
}

ResolvedPath ResolvePath(const shared_ptr<RequestScope> &scope, optional_ptr<FileOpener> opener, const string &path) {
	ResolvedPath out;
	if (!IsSharepointWebUrl(path)) {
		out.auth = BuildAuthContext(scope, opener, path, true, string(), nullptr);
		out.path = path;
		return out;
	}
	const auto parsed = ParseSharepointWebUrl(path);
	if (!parsed.ok) {
		throw InvalidInputException("sharepoint: '%s': %s", path, parsed.error);
	}
	const auto &url = parsed.url;
	// The secret applies as for any path (its SCOPE may name the site's URL);
	// its own drive is not needed -- the URL names one.
	out.auth = BuildAuthContext(scope, opener, path, false, string(), nullptr);
	const auto &auth = out.auth;
	string drive_id;
	if (url.kind == WebUrlKind::SHARING) {
		const string key = Fingerprint({auth.credential_fp, auth.graph_endpoint, url.share_url});
		string found;
		{
			lock_guard<mutex> guard(g_cache_lock);
			auto it = g_shared_items.find(key);
			if (it != g_shared_items.end()) {
				found = it->second;
			}
		}
		if (found.empty()) {
			const string what = "the sharing link '" + path + "'";
			const string shares_id = SharesId(url.share_url);
			LiveSecrets().Add(shares_id); // whoever has it can open the file
			auto item = GraphGetObject(auth, "/v1.0/shares/" + shares_id + "/driveItem?$select=id,parentReference",
			                           what, what + " leads to nothing these credentials can open");
			string parent_drive;
			auto parent = item.find("parentReference");
			if (parent != item.end() && parent->second.is<picojson::object>()) {
				parent_drive = JsonString(parent->second.get<picojson::object>(), "driveId");
			}
			const auto item_id = JsonString(item, "id");
			if (parent_drive.empty() || item_id.empty()) {
				throw IOException("sharepoint: %s did not say which file it is", what);
			}
			found = parent_drive + "|" + item_id;
			lock_guard<mutex> guard(g_cache_lock);
			g_shared_items[key] = found;
		}
		const auto bar = found.find('|');
		drive_id = found.substr(0, bar);
		out.path = string(SHAREPOINT_SCHEME) + "id:" + found.substr(bar + 1);
	} else {
		const string key = Fingerprint({auth.credential_fp, auth.graph_endpoint, url.host, StringUtil::Lower(url.site_path)});
		vector<pair<string, string>> libraries;
		bool cached = false;
		{
			lock_guard<mutex> guard(g_cache_lock);
			auto it = g_site_libraries.find(key);
			if (it != g_site_libraries.end()) {
				libraries = it->second;
				cached = true;
			}
		}
		const string site_url = "https://" + url.host + (url.site_path.empty() ? "" : "/" + url.site_path);
		if (!cached) {
			const auto site_id = SiteIdOfUrl(auth, url, site_url);
			auto drives = GraphGetObject(auth, "/v1.0/sites/" + site_id + "/drives?$select=id,webUrl",
			                             "the document libraries of '" + site_url + "'", string());
			auto values = drives.find("value");
			if (values != drives.end() && values->second.is<picojson::array>()) {
				for (auto &d : values->second.get<picojson::array>()) {
					if (d.is<picojson::object>()) {
						const auto &o = d.get<picojson::object>();
						libraries.emplace_back(JsonString(o, "id"), JsonString(o, "webUrl"));
					}
				}
			}
			lock_guard<mutex> guard(g_cache_lock);
			g_site_libraries[key] = libraries;
		}
		int covered = -1;
		for (auto &library : libraries) {
			const int n = MatchDriveWebUrl(url, library.second);
			if (n > covered) {
				covered = n;
				drive_id = library.first;
				out.web_prefix = library.second;
			}
		}
		if (covered < 0) {
			throw InvalidInputException("sharepoint: '%s' is in no document library of '%s' -- copy the address of a "
			                            "file or folder in a library (SELECT * FROM sharepoint_drives('%s') lists them)",
			                            path, site_url, site_url);
		}
		while (!out.web_prefix.empty() && out.web_prefix.back() == '/') {
			out.web_prefix.pop_back();
		}
		out.path = SHAREPOINT_SCHEME;
		for (std::size_t i = static_cast<std::size_t>(covered); i < url.rest.size(); i++) {
			out.path += (i > static_cast<std::size_t>(covered) ? "/" : "") + url.rest[i];
		}
		if (!url.version.empty()) {
			out.path += "?version=" + url.version;
		}
	}
	out.auth.drive_id = drive_id;
	out.auth.drive_type.clear();
	// The same formula as GetAuthContext's: the file has one identity whether
	// it is reached by sharepoint:// or by its browser address.
	out.auth.identity = Fingerprint({auth.credential_fp, auth.graph_endpoint, drive_id});
	return out;
}

} // namespace

AuthContext GetAuthContext(optional_ptr<FileOpener> opener, const string &path, bool require_drive) {
	return BuildAuthContext(make_shared_ptr<RequestScope>(opener), opener, path, require_drive, string(), nullptr);
}

AuthContext GetAuthContext(ClientContext &context, bool require_drive) {
	return BuildAuthContext(make_shared_ptr<RequestScope>(context, string()), OpenerOf(context), SHAREPOINT_SCHEME,
	                        require_drive, string(), nullptr);
}

AuthContext GetFileAuthContext(ClientContext &context, const string &path) {
	return BuildAuthContext(make_shared_ptr<RequestScope>(context, path), OpenerOf(context), path, true, string(),
	                        nullptr);
}

AuthContext GetSharepointRestAuth(ClientContext &context, const string &host, bool &client_secret_app) {
	// A token goes only to a SharePoint host, never to one a caller made up.
	if (host.empty() || !IsSharepointWebUrl("https://" + host + "/")) {
		throw InvalidInputException("sharepoint: '%s' is not a SharePoint host", host);
	}
	return BuildAuthContext(make_shared_ptr<RequestScope>(context, string()), OpenerOf(context), SHAREPOINT_SCHEME,
	                        false, StringUtil::Lower(host), &client_secret_app);
}

ResolvedPath ResolveSharepointPath(optional_ptr<FileOpener> opener, const string &path) {
	return ResolvePath(make_shared_ptr<RequestScope>(opener), opener, path);
}

ResolvedPath ResolveSharepointPath(ClientContext &context, const string &path) {
	return ResolvePath(make_shared_ptr<RequestScope>(context, path), OpenerOf(context), path);
}

ResolvedPath ResolvePathToRemove(optional_ptr<FileOpener> opener, const string &path) {
	auto scope = make_shared_ptr<RequestScope>(opener);
	scope->OutliveQuery();
	return ResolvePath(scope, opener, path);
}

string WebPathOf(const ResolvedPath &target, const string &root_relative) {
	if (target.web_prefix.empty()) {
		return string(SHAREPOINT_SCHEME) + root_relative;
	}
	string out = target.web_prefix;
	for (auto &segment : StringUtil::Split(root_relative, '/')) {
		out += "/" + PercentEncodeSegment(segment);
	}
	return out;
}

bool HasAnySharepointSecret(optional_ptr<FileOpener> opener) {
	auto secret_manager = FileOpener::TryGetSecretManager(opener);
	auto transaction = FileOpener::TryGetCatalogTransaction(opener);
	if (!secret_manager || !transaction) {
		return false;
	}
	for (const auto &entry : secret_manager->AllSecrets(*transaction)) {
		if (entry.secret && entry.secret->GetType() == kSecretTypeName) {
			return true;
		}
	}
	return false;
}

} // namespace sharepoint
} // namespace duckdb
