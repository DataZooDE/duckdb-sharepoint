// Delegated (user) sign-in: device code (RFC 8628) and authorization code +
// PKCE. Proven live (test/sql/sharepoint.live.template drives a real
// device-code request; sharepoint_delegated.live.template and e2e/ cover the
// delegated token end to end).
#include "sharepoint_delegated_flow.hpp"
#include "sharepoint_counters.hpp"
#include "sharepoint_delegated.hpp"
#include "sharepoint_errors.hpp"

#include "datazoo/oauth2/loopback.hpp"
#include "datazoo/oauth2/oauth2_browser.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/printer.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <thread>
#include "duckdb_compat.hpp"

namespace duckdb {
namespace sharepoint {

namespace {

constexpr std::chrono::minutes kBrowserTime {5};

//! `status` 0: no answer.
[[noreturn]] void ThrowRefused(const DelegatedFlowConfig &cfg, int status, const oauth2::OAuthError &error) {
	TokenReply reply;
	reply.kind = ClassifyTokenError(status, error.code, error.number);
	reply.error = error.code;
	reply.aadsts = error.number;
	throw IOException(DelegatedErrorMessage(reply, cfg.secret_name, cfg.provider, cfg.scope));
}

[[noreturn]] void ThrowStopped(const RequestScope &scope) {
	scope.Check(); // DuckDB's own error, with the reason
	throw InterruptException();
}

//! No sign-in to clean up after a query that the user has stopped.
void RequireUser(const RequestScope &scope) {
	if (scope.Outlives()) {
		throw InterruptException();
	}
}

} // namespace

oauth2::TokenAnswer RunDeviceCodeFlow(const shared_ptr<RequestScope> &scope, const DelegatedFlowConfig &cfg) {
	RequireUser(*scope);
	auto provider = EntraProvider(cfg.login_endpoint, cfg.tenant);
	provider.scope_in_every_request = false; // the device code has it
	http::Request ask;
	ask.method = "POST";
	ask.repeat = http::Repeat::SAFE; // a second code; the first is never used
	ask.headers = {{"Accept", "application/json"}};
	ask.content_type = "application/x-www-form-urlencoded";
	ask.body = FormUrlEncode(DeviceCodeRequest(cfg.client_id, cfg.scope));
	ask.max_body_bytes = 1 << 20;
	IncrementCounter(Counter::TOKEN_REQUEST);
	const auto res = SendSigned(*scope, EntraUrl(cfg.login_endpoint, cfg.tenant, "devicecode"), std::move(ask),
	                            kMaxGraphAttempts);
	if (!res.Answered()) {
		throw IOException("sharepoint secret '%s' (PROVIDER %s): the request for a device code failed at the "
		                  "transport layer: %s",
		                  cfg.secret_name, cfg.provider, res.error);
	}
	if (res.response.status != 200) {
		ThrowRefused(cfg, res.response.status, oauth2::ParseErrorAnswer(res.response.body, {}, provider.error_codes));
	}
	DeviceCodeGrant grant;
	string parse_error;
	if (!ParseDeviceCodeResponse(res.response.body, grant, parse_error)) {
		throw IOException("sharepoint secret '%s' (PROVIDER %s): %s", cfg.secret_name, cfg.provider, parse_error);
	}
	LiveSecrets().Add(grant.device_code);

	// The ONLY output: where to go and what to type. Never the device code.
	Printer::Print(OutputStream::STREAM_STDERR, DeviceCodePrompt(grant));
	Printer::Flush(OutputStream::STREAM_STDERR);

	using Clock = std::chrono::steady_clock;
	const int64_t budget = std::min<int64_t>(grant.expires_in, std::max<int64_t>(cfg.timeout_seconds, 1));
	const auto deadline = Clock::now() + std::chrono::seconds(budget);
	int64_t interval = InitialPollIntervalSeconds(grant.interval);
	TokenRoute route(scope, cfg.login_endpoint, cfg.client_id, 1); // the next poll is the repeat
	route.access.timeout = std::chrono::seconds(60);
	oauth2::Client client;
	client.id = cfg.client_id;

	while (true) {
		const auto wake = std::min(deadline, Clock::now() + std::chrono::seconds(interval));
		while (Clock::now() < wake) {
			scope->Check(); // Ctrl-C
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		if (Clock::now() >= deadline) {
			throw IOException("sharepoint secret '%s' (PROVIDER %s): the device-code sign-in was not completed "
			                  "within %lld seconds. Run the query again for a new code (the wait is set by "
			                  "sharepoint_device_code_timeout_seconds).",
			                  cfg.secret_name, cfg.provider, (long long)budget);
		}
		IncrementCounter(Counter::TOKEN_REQUEST);
		try {
			return oauth2::RequestToken(
			    route.access, provider, client,
			    {{"grant_type", "urn:ietf:params:oauth:grant-type:device_code"}, {"device_code", grant.device_code}},
			    http::Repeat::SAFE, scope->Canceller());
		} catch (oauth2::LoginError &e) {
			if (e.problem == oauth2::LoginProblem::CANCELLED) {
				ThrowStopped(*scope);
			}
			const auto kind = ClassifyTokenError(e.status, e.error.code, e.error.number);
			if (kind != TokenReplyKind::AUTHORIZATION_PENDING && kind != TokenReplyKind::SLOW_DOWN &&
			    kind != TokenReplyKind::TRANSIENT) {
				ThrowRefused(cfg, e.status, e.error);
			}
			interval = NextPollIntervalSeconds(interval, kind);
		}
	}
}

oauth2::TokenAnswer RunAuthorizationCodeFlow(const shared_ptr<RequestScope> &scope, const DelegatedFlowConfig &cfg) {
	RequireUser(*scope);
	// Fail fast: on a headless host the browser launcher would do nothing and
	// the loopback server would time out, which reads as "you were too slow".
	bool posix_non_apple = false;
#if !defined(_WIN32) && !defined(__APPLE__)
	posix_non_apple = true;
#endif
	if (!CanLaunchBrowser(posix_non_apple, EnvOr("DISPLAY"), EnvOr("WAYLAND_DISPLAY"))) {
		throw IOException("sharepoint secret '%s' (PROVIDER authorization_code): no browser is available on this "
		                  "machine (neither DISPLAY nor WAYLAND_DISPLAY is set). Use PROVIDER device_code instead: "
		                  "it prints a URL and a code to enter on any other device.",
		                  cfg.secret_name);
	}
	const auto provider = EntraProvider(cfg.login_endpoint, cfg.tenant);
	oauth2::Client client; // public: no secret
	client.id = cfg.client_id;
	client.scope = cfg.scope;

	// Listen BEFORE the browser opens: an existing browser session can redirect
	// back within milliseconds, and a redirect to a closed port is lost. Entra
	// matches any port on an http://localhost redirect registered under "Mobile
	// and desktop applications".
	std::unique_ptr<oauth2::LoopbackListener> listener;
	try {
		listener.reset(new oauth2::LoopbackListener("http://localhost:" + std::to_string(cfg.redirect_port)));
	} catch (const std::exception &e) {
		throw IOException("sharepoint secret '%s' (PROVIDER authorization_code): %s. Set REDIRECT_PORT to a free "
		                  "port.",
		                  cfg.secret_name, e.what());
	}
	const auto pending = oauth2::StartLogin(provider, client, listener->RedirectUri());
	Printer::Print(OutputStream::STREAM_STDERR,
	               "sharepoint: opening a browser to sign in. If it does not open, visit: " + pending.url);
	Printer::Flush(OutputStream::STREAM_STDERR);
	try {
		erpl_web::OAuth2Browser::OpenUrl(pending.url);
	} catch (const std::exception &) {
		// The URL is printed above; the user can open it by hand.
	}

	auto canceller = scope->Canceller();
	canceller.deadline = std::chrono::steady_clock::now() + kBrowserTime;
	string code;
	try {
		code = listener->Wait(pending, provider.name, canceller);
	} catch (const oauth2::LoginError &e) {
		if (e.problem == oauth2::LoginProblem::CANCELLED) {
			ThrowStopped(*scope);
		}
		throw IOException("sharepoint secret '%s' (PROVIDER authorization_code): the browser sign-in did not "
		                  "complete: %s. It needs a browser on this machine; on a headless host use PROVIDER "
		                  "device_code.",
		                  cfg.secret_name, e.what());
	}

	IncrementCounter(Counter::TOKEN_REQUEST);
	TokenRoute route(scope, cfg.login_endpoint, cfg.client_id, kMaxGraphAttempts);
	route.access.timeout = std::chrono::seconds(60);
	try {
		return oauth2::ExchangeCode(route.access, provider, client, pending, code, scope->Canceller());
	} catch (oauth2::LoginError &e) {
		if (e.problem == oauth2::LoginProblem::CANCELLED) {
			ThrowStopped(*scope);
		}
		if (e.status == 0) {
			throw IOException("sharepoint secret '%s' (PROVIDER authorization_code): %s", cfg.secret_name, e.what());
		}
		ThrowRefused(cfg, e.status, e.error);
	}
}

namespace {

string Field(const KeyValueSecret &kv, const char *key) {
	auto it = kv.secret_map.find(key);
	return (it == kv.secret_map.end() || it->second.IsNull()) ? string() : it->second.ToString();
}

//! Same secret configuration, ignoring the fields a write-back changes.
bool SameConfiguration(const KeyValueSecret &a, const KeyValueSecret &b) {
	if (a.GetType() != b.GetType() || a.GetProvider() != b.GetProvider() || a.GetName() != b.GetName() ||
	    a.GetScope() != b.GetScope()) {
		return false;
	}
	auto stripped = [](const KeyValueSecret &kv) {
		std::map<string, string> out;
		for (auto &entry : kv.secret_map) {
			if (entry.first == "refresh_token" || entry.first == "refresh_token_lineage") {
				continue;
			}
			out[duckdb_compat::Str(entry.first)] = entry.second.IsNull() ? string("\x01NULL") : entry.second.ToString();
		}
		return out;
	};
	return stripped(a) == stripped(b);
}

//! The current registered secret, if it still has the snapshot's configuration.
unique_ptr<SecretEntry> RefetchMatching(ClientContext &context, const SecretMatch &snapshot) {
	const auto &before = dynamic_cast<const KeyValueSecret &>(snapshot.GetSecret());
	auto &secret_manager = SecretManager::Get(context);
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto entry = secret_manager.GetSecretByName(transaction, duckdb_compat::Str(before.GetName()), snapshot.secret_entry->storage_mode);
	if (!entry || !entry->secret) {
		return nullptr;
	}
	auto now = dynamic_cast<const KeyValueSecret *>(entry->secret.get());
	if (!now || !SameConfiguration(before, *now)) {
		return nullptr;
	}
	return entry;
}

} // namespace

StoredDelegatedState RefetchDelegatedState(ClientContext &context, const SecretMatch &snapshot) {
	StoredDelegatedState state;
	auto entry = RefetchMatching(context, snapshot);
	if (entry) {
		const auto &kv = dynamic_cast<const KeyValueSecret &>(*entry->secret);
		state.present = true;
		state.refresh_token = Field(kv, "refresh_token");
		state.lineage = Field(kv, "refresh_token_lineage");
	}
	return state;
}

bool WriteBackRefreshToken(ClientContext &context, const SecretMatch &snapshot, const string &expected_current,
                           const string &refresh_token, const string &lineage) {
	// Re-fetched rather than written from the snapshot: a sign-in can take
	// minutes, and a CREATE OR REPLACE / DROP of this secret meanwhile must not
	// be silently reverted or resurrected. (Writing to the snapshot itself would
	// change nothing either: a lookup returns a deep copy -- gdrive's trap.)
	auto entry = RefetchMatching(context, snapshot);
	if (!entry) {
		return false;
	}
	const auto &current = dynamic_cast<const KeyValueSecret &>(*entry->secret);
	if (Field(current, "refresh_token") != expected_current) {
		return false; // someone else already updated it
	}
	auto updated = make_uniq<KeyValueSecret>(current);
	updated->secret_map["refresh_token"] = Value(refresh_token);
	updated->secret_map["refresh_token_lineage"] = Value(lineage);
	updated->redact_keys.insert("refresh_token");
	updated->redact_keys.insert("refresh_token_lineage");
	auto &secret_manager = SecretManager::Get(context);
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	secret_manager.RegisterSecret(transaction, std::move(updated), OnCreateConflict::REPLACE_ON_CONFLICT,
	                              entry->persist_type, entry->storage_mode);
	return true;
}

} // namespace sharepoint
} // namespace duckdb
