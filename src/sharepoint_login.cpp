// The logins behind AuthContext. Proven by the live SQL suite (`make
// test_live`) against a real tenant.
#include "sharepoint_login.hpp"
#include "sharepoint_assertion.hpp"
#include "sharepoint_certificate.hpp"
#include "sharepoint_counters.hpp"
#include "sharepoint_credential_chain.hpp"
#include "sharepoint_delegated.hpp"
#include "sharepoint_errors.hpp"
#include "sharepoint_identity.hpp"
#include "sharepoint_token_policy.hpp"

#include "datazoo/oauth2/token_login.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/unordered_map.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <random>
#include <sstream>

namespace duckdb {
namespace sharepoint {

namespace {

mutex g_refresh_lock;
//! Credential fingerprint -> refresh token; never displayed.
unordered_map<string, string> g_newest_refresh;

int64_t NowSeconds() {
	return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
	    .count();
}

http::Judgement JudgeTokenReply(const http::Attempt &a) {
	const int status = a.response.status;
	http::Judgement out;
	out.throttled = status == 429;
	out.verdict = status == 429   ? http::Verdict::REFUSED
	              : status >= 500 ? http::Verdict::FAILED
	                              : http::Verdict::FINAL;
	return out;
}

//! Tokens for one site from the process's token store.
class Login : public http::Authenticator {
public:
	using Explain = std::function<string(const oauth2::LoginError &)>;

	Login(shared_ptr<RequestScope> scope_p, const string &base, const string &fingerprint,
	      std::unique_ptr<oauth2::Grant> grant_p, Explain explain_p, oauth2::Reuse reuse)
	    : scope(std::move(scope_p)), grant(std::move(grant_p)), explain(std::move(explain_p)),
	      tokens(http::ParseUrl(base).origin, fingerprint, Tokens(), *grant, reuse) {
	}
	const http::Origin &For() const override {
		return tokens.For();
	}
	string Authorization(const string &rejected, const http::Canceller &canceller) override {
		if (!rejected.empty()) {
			IncrementCounter(Counter::AUTH_REFRESH);
		}
		try {
			return tokens.Authorization(rejected, canceller);
		} catch (oauth2::LoginError &e) {
			if (e.problem == oauth2::LoginProblem::CANCELLED) {
				scope->Check(); // DuckDB's own error, with the reason
				throw InterruptException();
			}
			throw IOException(explain(e));
		}
	}
	string Identity() const override {
		return tokens.Identity();
	}

private:
	const shared_ptr<RequestScope> scope;
	const std::unique_ptr<oauth2::Grant> grant;
	const Explain explain;
	oauth2::TokenLogin tokens;
};

class FixedLogin : public http::Authenticator {
public:
	FixedLogin(const string &base, string fingerprint_p, const string &token)
	    : origin(http::ParseUrl(base).origin), fingerprint(std::move(fingerprint_p)), value("Bearer " + token) {
	}
	const http::Origin &For() const override {
		return origin;
	}
	string Authorization(const string &, const http::Canceller &) override {
		return value; // nothing to refresh with; the 401 will surface
	}
	string Identity() const override {
		return fingerprint;
	}

private:
	const http::Origin origin;
	const string fingerprint, value;
};

//! A signed client assertion for a certificate credential (#71): good for ten
//! minutes, for this tenant's token endpoint only, with a fresh jti.
string ClientAssertion(const EntraCredential &who) {
	string x5t, signature, error;
	if (!CertificateThumbprint(who.certificate_pem, x5t, error)) {
		throw InvalidInputException("sharepoint: secret '%s': %s", who.secret_name, error);
	}
	std::random_device rd;
	std::ostringstream jti;
	jti << std::hex << rd() << rd() << rd() << rd();
	const auto input = ClientAssertionSigningInput(who.client_id, EntraUrl(who.login_endpoint, who.tenant, "token"),
	                                               x5t, jti.str(), NowSeconds());
	if (!SignRs256(who.certificate_pem, who.certificate_password, input, signature, error)) {
		throw InvalidInputException("sharepoint: secret '%s': %s", who.secret_name, error);
	}
	return input + "." + Base64Url(signature);
}

//! "invalid_client AADSTS7000215": enough to look the failure up. Never the
//! description, which can echo configuration detail.
string ErrorCodes(const oauth2::LoginError &e) {
	return (e.error.Known() ? e.error.code : string("error")) +
	       (e.error.number ? " AADSTS" + std::to_string(e.error.number) : string());
}

string ExplainEntra(const EntraCredential &who, const oauth2::LoginError &e) {
	if (e.status == 0) {
		return "sharepoint: token request to " + EntraUrl(who.login_endpoint, who.tenant, "token") +
		       " failed at the transport layer: " + e.what();
	}
	if (!who.refresh_token.empty() && IsDelegatedCredential(who.provider, !who.client_secret.empty())) {
		// Say what fixes a delegated failure (consent, public client flows, sign in
		// again), not the app-only checklist.
		TokenReply reply;
		reply.kind = ClassifyTokenError(e.status, e.error.code, e.error.number);
		reply.error = e.error.code;
		reply.aadsts = e.error.number;
		return DelegatedErrorMessage(reply, who.secret_name, who.provider, who.scope);
	}
	if (e.status < 300) {
		return string("sharepoint: ") + e.what(); // an answer, but no token in it
	}
	return "sharepoint: token endpoint returned HTTP " + std::to_string(e.status) + " (" + ErrorCodes(e) +
	       "). Check TENANT_ID, CLIENT_ID and CLIENT_SECRET, and that the app has admin-consented application "
	       "permissions.";
}

class EntraGrant : public oauth2::Grant {
public:
	EntraGrant(shared_ptr<RequestScope> scope_p, EntraCredential who_p) : scope(std::move(scope_p)), who(std::move(who_p)) {
	}
	Result Fetch(const std::string &live, const http::Canceller &canceller) override {
		IncrementCounter(Counter::TOKEN_REQUEST);
		TokenRoute route(scope, who.login_endpoint, who.fingerprint, kMaxGraphAttempts);
		const auto provider = EntraProvider(who.login_endpoint, who.tenant);
		oauth2::Client client;
		client.id = who.client_id;
		client.secret = who.client_secret; // a public client (delegated sign-in) has none, and sends none
		client.scope = who.scope;
		if (!who.refresh_token.empty()) {
			// The newest token Entra issued, not the one this login was built with:
			// that one may have been superseded.
			auto stored = [this] {
				const auto newest = NewestRefreshToken(who.fingerprint);
				return newest.empty() ? who.refresh_token : newest;
			};
			return oauth2::RefreshGrant(route.access, provider, client, Tokens(), who.fingerprint, stored, nullptr)
			    .Fetch(live, canceller);
		}
		if (!who.certificate_pem.empty()) {
			client.secret.clear();
			client.assertion = [this] {
				return ClientAssertion(who);
			};
		}
		return oauth2::ClientCredentialsGrant(route.access, provider, client).Fetch(live, canceller);
	}
	void Rotated(const std::string &refresh_token) override {
		lock_guard<mutex> guard(g_refresh_lock);
		g_newest_refresh[who.fingerprint] = refresh_token;
	}

private:
	const shared_ptr<RequestScope> scope;
	const EntraCredential who;
};

// ---------------------------------------------------------------------------
// PROVIDER credential_chain. The order and parsing are
// sharepoint_credential_chain.*; the requests are here.
// ---------------------------------------------------------------------------

//! The managed identity endpoints are local, mostly plain http, and quick or
//! absent.
ChainToken ManagedIdentityToken(const RequestScope &scope, ChainSource source, const ChainEnv &env,
                                const string &resource, const string &client_id) {
	string url = "http://169.254.169.254/metadata/identity/oauth2/token";
	http::Request request; // a GET
	if (source == ChainSource::APP_SERVICE) {
		url = env.identity_endpoint;
		request.headers = {{"X-IDENTITY-HEADER", env.identity_header}};
		LiveSecrets().Add(env.identity_header);
	} else {
		request.headers = {{"Metadata", "true"}};
	}
	const auto a = SendToThisMachine(scope, url + "?" + ManagedIdentityQuery(source, resource, client_id),
	                                 std::move(request));
	if (!a.Answered()) {
		ChainToken t;
		t.error = "no endpoint answered";
		return t;
	}
	return ParseManagedIdentityReply(a.response.status, a.response.body, NowSeconds());
}

ChainToken AzureCliToken(const string &resource) {
	ChainToken t;
	// `resource` is a checked Microsoft Graph host (IsAllowedGraphEndpoint):
	// no shell-active characters.
	const string command = "az account get-access-token --resource " + resource + " --output json 2>&1";
#if defined(_WIN32)
	FILE *pipe = _popen(command.c_str(), "r");
#else
	FILE *pipe = popen(command.c_str(), "r");
#endif
	if (!pipe) {
		t.error = "could not run az";
		return t;
	}
	string output;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), pipe)) > 0) {
		output.append(buf, n);
	}
#if defined(_WIN32)
	const int rc = _pclose(pipe);
#else
	const int rc = pclose(pipe);
#endif
	t = ParseAzureCliReply(output, NowSeconds());
	if (!t.ok && rc != 0 && output.empty()) {
		t.error = "az is not installed or failed";
	}
	return t;
}

ChainToken WorkloadIdentityToken(const shared_ptr<RequestScope> &scope, const ChainEnv &env,
                                 const string &login_endpoint, const string &resource, const string &governor,
                                 const http::Canceller &canceller) {
	ChainToken t;
	std::ifstream in(env.federated_token_file, std::ios::binary);
	std::stringstream buf;
	buf << in.rdbuf();
	string assertion = buf.str();
	while (!assertion.empty() && (assertion.back() == '\n' || assertion.back() == '\r')) {
		assertion.pop_back();
	}
	if (!in || assertion.empty()) {
		t.error = "cannot read AZURE_FEDERATED_TOKEN_FILE";
		return t;
	}
	if (!IsValidTenantId(env.tenant_id)) {
		t.error = "AZURE_TENANT_ID is not a tenant GUID or domain";
		return t;
	}
	TokenRoute route(scope, login_endpoint, governor, kMaxGraphAttempts);
	oauth2::Client client;
	client.id = env.client_id;
	client.scope = resource + "/.default";
	client.assertion = [&] {
		return assertion;
	};
	try {
		const auto tokens =
		    oauth2::ClientCredentialsGrant(route.access, EntraProvider(login_endpoint, env.tenant_id), client)
		        .Fetch(string(), canceller)
		        .tokens;
		t.ok = true;
		t.token = tokens.access_token;
		t.expires_on = NowSeconds() + tokens.expires_in;
	} catch (oauth2::LoginError &e) {
		if (e.problem == oauth2::LoginProblem::CANCELLED) {
			throw;
		}
		t.error = e.status >= 300 ? "the token request failed: HTTP " + std::to_string(e.status) + " (" + ErrorCodes(e) + ")"
		                          : string(e.what());
	}
	return t;
}

class ChainGrant : public oauth2::Grant {
public:
	ChainGrant(shared_ptr<RequestScope> scope_p, string fingerprint_p, string login_endpoint_p, string resource_p,
	           string client_id_p)
	    : scope(std::move(scope_p)), fingerprint(std::move(fingerprint_p)), login_endpoint(std::move(login_endpoint_p)),
	      resource(std::move(resource_p)), client_id(std::move(client_id_p)) {
	}
	//! Each source in turn; the first token wins. Every failure is named in the
	//! error when none does.
	Result Fetch(const std::string &, const http::Canceller &canceller) override {
		ChainEnv env;
		env.federated_token_file = EnvOr("AZURE_FEDERATED_TOKEN_FILE");
		env.client_id = EnvOr("AZURE_CLIENT_ID");
		env.tenant_id = EnvOr("AZURE_TENANT_ID");
		env.identity_endpoint = EnvOr("IDENTITY_ENDPOINT");
		env.identity_header = EnvOr("IDENTITY_HEADER");
		string failures;
		for (auto source : ChainOrder(env)) {
			if (canceller.Stopped()) {
				throw oauth2::LoginError(oauth2::LoginProblem::CANCELLED, "cancelled");
			}
			IncrementCounter(Counter::TOKEN_REQUEST);
			ChainToken t;
			switch (source) {
			case ChainSource::WORKLOAD_IDENTITY:
				t = WorkloadIdentityToken(scope, env, login_endpoint, resource, fingerprint, canceller);
				break;
			case ChainSource::APP_SERVICE:
			case ChainSource::IMDS:
				t = ManagedIdentityToken(*scope, source, env, resource, client_id);
				break;
			default:
				t = AzureCliToken(resource);
				break;
			}
			if (t.ok) {
				LiveSecrets().Add(t.token);
				Result out;
				out.tokens.access_token = t.token;
				out.tokens.expires_in = std::max<int64_t>(1, t.expires_on - NowSeconds());
				return out;
			}
			failures += string(failures.empty() ? "" : "; ") + ChainSourceName(source) + ": " + t.error;
		}
		throw oauth2::LoginError(
		    oauth2::LoginProblem::UNAVAILABLE,
		    "sharepoint: PROVIDER credential_chain found no Azure identity (" + failures +
		        "). Run in Azure with a managed identity, set the workload identity variables, or sign in with `az login`.");
	}

private:
	const shared_ptr<RequestScope> scope;
	const string fingerprint, login_endpoint, resource, client_id;
};

} // namespace

string EnvOr(const char *name) {
	const char *v = std::getenv(name);
	return v ? string(v) : string();
}

string NewestRefreshToken(const string &fingerprint) {
	lock_guard<mutex> guard(g_refresh_lock);
	auto it = g_newest_refresh.find(fingerprint);
	return it == g_newest_refresh.end() ? string() : it->second;
}

oauth2::Provider EntraProvider(const string &login_endpoint, const string &tenant) {
	oauth2::Provider out;
	out.name = "Microsoft Entra ID";
	out.authorization_url = EntraUrl(login_endpoint, tenant, "authorize");
	out.token_url = EntraUrl(login_endpoint, tenant, "token");
	out.scope_in_every_request = true;
	// Entra issues a new refresh token with each refresh, but does not revoke the
	// old one, so a refresh can be repeated like a read.
	out.refresh_tokens_rotate = false;
	out.error_codes = {"code_expired", "authorization_declined", "bad_verification_code"};
	out.default_lifetime = 3600;
	return out;
}

TokenRoute::TokenRoute(shared_ptr<RequestScope> scope_p, const string &login_endpoint, const string &governor, int tries)
    : scope(std::move(scope_p)), transport([] {
	      Patience patience;
	      patience.silence = std::chrono::seconds(120);
	      return Wire::Get().TransportFor(patience);
      }()),
      access {{*transport, Wire::Get().pool,
               Wire::Get().governors.Of(http::ParseUrl(login_endpoint).origin, governor), http::Clock::System()}} {
	access.redactor = &LiveSecrets();
	access.timeout = std::chrono::minutes(5); // with all its repeats; silence ends one sooner
	access.policy.max_retries = tries - 1;
	access.policy.longest_delay = std::chrono::seconds(20);
	access.policy.longest_retry_after = std::chrono::seconds(kMaxRetryAfterSeconds);
	access.policy.retry_after_only_lengthens = true;
	access.policy.jitter = 0.25;
	access.policy.judge = JudgeTokenReply;
	access.policy.observe = [this](const http::Request &request, const http::Attempt &attempt) {
		scope->Log(request, attempt);
	};
}

shared_ptr<http::Authenticator> EntraLogin(shared_ptr<RequestScope> scope, const string &base,
                                           EntraCredential credential) {
	oauth2::Reuse reuse;
	if (credential.max_age_seconds > 0) {
		// As with Entra's own lifetime, replaced a little before the end.
		reuse.age = std::chrono::seconds(credential.max_age_seconds - kTokenRefreshSlackSeconds);
	}
	auto explain = [credential](const oauth2::LoginError &e) {
		return ExplainEntra(credential, e);
	};
	const auto fingerprint = credential.fingerprint;
	std::unique_ptr<oauth2::Grant> grant(new EntraGrant(scope, std::move(credential)));
	return make_shared_ptr<Login>(std::move(scope), base, fingerprint, std::move(grant), explain, reuse);
}

shared_ptr<http::Authenticator> ChainLogin(shared_ptr<RequestScope> scope, const string &base,
                                           const string &fingerprint, const string &login_endpoint,
                                           const string &resource, const string &client_id) {
	auto explain = [](const oauth2::LoginError &e) {
		return string(e.what());
	};
	std::unique_ptr<oauth2::Grant> grant(new ChainGrant(scope, fingerprint, login_endpoint, resource, client_id));
	return make_shared_ptr<Login>(std::move(scope), base, fingerprint, std::move(grant), explain, oauth2::Reuse());
}

shared_ptr<http::Authenticator> StaticLogin(const string &base, const string &fingerprint, const string &token) {
	LiveSecrets().Add(token);
	return make_shared_ptr<FixedLogin>(base, fingerprint, token);
}

} // namespace sharepoint
} // namespace duckdb
