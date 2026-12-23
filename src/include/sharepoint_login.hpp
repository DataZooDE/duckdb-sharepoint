#pragma once
// Every way to a bearer token, as a login for requests over datazoo-http. A file
// handle can outlive the token it was opened with (a long scan, an ATTACHed
// database kept open for hours), so it holds a login, not a token: each request
// asks it for a token that is valid now.

#include "sharepoint_http.hpp"

#include "datazoo/oauth2/grants.hpp"

#include <cstdint>

namespace duckdb {
namespace sharepoint {

//! One credential at Entra ID.
struct EntraCredential {
	//! Key of the token store: everything that decides which token comes back.
	string fingerprint;
	string secret_name;
	//! Already checked by IsAllowedLoginEndpoint, no trailing slash.
	string login_endpoint;
	//! Already checked by IsValidTenantId.
	string tenant;
	string provider;
	string client_id;
	string client_secret;
	//! PROVIDER client_certificate: the PEM (certificate + key) and the key's
	//! password; a fresh signed assertion goes with every token request.
	string certificate_pem;
	string certificate_password;
	//! Not empty: the refresh grant, else client credentials.
	string refresh_token;
	string scope;
	//! Test hook (sharepoint_debug_token_max_age_seconds, normalised): a token
	//! counts as ending this long after it was issued. 0: Entra's own lifetime.
	int64_t max_age_seconds = 0;
};

//! `base`: the one site that gets the token ("https://graph.microsoft.com").
shared_ptr<http::Authenticator> EntraLogin(shared_ptr<RequestScope> scope, const string &base,
                                           EntraCredential credential);

//! PROVIDER credential_chain (#72): the workload's own Azure identity.
shared_ptr<http::Authenticator> ChainLogin(shared_ptr<RequestScope> scope, const string &base,
                                           const string &fingerprint, const string &login_endpoint,
                                           const string &resource, const string &client_id);

//! PROVIDER config with a bare ACCESS_TOKEN: the caller owns its lifetime.
shared_ptr<http::Authenticator> StaticLogin(const string &base, const string &fingerprint, const string &token);

//! The newest refresh token Entra ID issued for this credential since the
//! process started, or empty: it is not what the secret holds until it is
//! written back.
string NewestRefreshToken(const string &fingerprint);

//! An environment variable, or empty.
string EnvOr(const char *name);

//! How token requests go out, and what that refers to. Not copied: `access`
//! points into it.
struct TokenRoute {
	//! `governor`: whose requests slow down together.
	TokenRoute(shared_ptr<RequestScope> scope, const string &login_endpoint, const string &governor, int tries);
	TokenRoute(const TokenRoute &) = delete;

	shared_ptr<RequestScope> scope;
	std::shared_ptr<http::Transport> transport;
	oauth2::TokenAccess access;
};

//! Entra ID's v2 endpoints of one tenant.
oauth2::Provider EntraProvider(const string &login_endpoint, const string &tenant);

} // namespace sharepoint
} // namespace duckdb
