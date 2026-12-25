// Catch2 pure-logic tests for delegated (user) auth: request construction,
// token-endpoint reply classification and the RFC 8628 polling rules. The
// reply bodies are the shapes Entra ID returned live (2026-10-14).
#include "sharepoint_delegated.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <string>

using namespace duckdb::sharepoint;

namespace {

std::string Get(const FormParams &p, const std::string &key) {
	for (const auto &kv : p) {
		if (kv.first == key) {
			return kv.second;
		}
	}
	return "<absent>";
}

bool Has(const FormParams &p, const std::string &key) {
	return Get(p, key) != "<absent>";
}

} // namespace

TEST_CASE("form encoding escapes everything but unreserved bytes", "[delegated]") {
	REQUIRE(FormUrlEncode({}) == "");
	REQUIRE(FormUrlEncode({{"a", "b"}}) == "a=b");
	REQUIRE(FormUrlEncode({{"scope", "https://graph.microsoft.com/Files.ReadWrite.All offline_access"},
	                       {"x", "a&b=c+d~_.-"}}) ==
	        "scope=https%3A%2F%2Fgraph.microsoft.com%2FFiles.ReadWrite.All%20offline_access&x=a%26b%3Dc%2Bd~_.-");
	// Order is preserved, never sorted.
	REQUIRE(FormUrlEncode({{"z", "1"}, {"a", "2"}}) == "z=1&a=2");
	// Non-ASCII is percent-encoded byte by byte.
	REQUIRE(FormUrlEncode({{"k", "\xC3\xA4"}}) == "k=%C3%A4");
}

TEST_CASE("the delegated scope follows the Graph cloud and asks for a refresh token", "[delegated]") {
	REQUIRE(DelegatedGraphScope("https://graph.microsoft.com") ==
	        "https://graph.microsoft.com/Files.ReadWrite.All https://graph.microsoft.com/Sites.ReadWrite.All "
	        "offline_access");
	REQUIRE(DelegatedGraphScope("https://graph.microsoft.us/") ==
	        "https://graph.microsoft.us/Files.ReadWrite.All https://graph.microsoft.us/Sites.ReadWrite.All "
	        "offline_access");
}

TEST_CASE("a consumers or bare sign-in asks for files only", "[delegated]") {
	// (tenant as the secret writes it, whether it names a site)
	REQUIRE(UsesFilesOnlyScope("", false));
	REQUIRE(UsesFilesOnlyScope("consumers", false));
	REQUIRE(UsesFilesOnlyScope("Consumers", true));
	// Everything else is as before, so existing secrets do not change.
	REQUIRE_FALSE(UsesFilesOnlyScope("", true));
	REQUIRE_FALSE(UsesFilesOnlyScope("common", false));
	REQUIRE_FALSE(UsesFilesOnlyScope("organizations", false));
	REQUIRE_FALSE(UsesFilesOnlyScope("contoso.onmicrosoft.com", false));

	REQUIRE(DelegatedGraphScope("https://graph.microsoft.com/", true) ==
	        "https://graph.microsoft.com/Files.ReadWrite.All offline_access");
}

TEST_CASE("an omitted TENANT_ID is common; an omitted CLIENT_ID has no default yet", "[delegated]") {
	const std::string global = "https://graph.microsoft.com";
	const auto app = ResolveDelegatedApp("", "", global, "");
	REQUIRE(app.tenant == "common");
	REQUIRE(app.client_id.empty());
	// What the extension ships today: no default app is registered.
	REQUIRE(std::string(kDefaultPublicClientId).empty());
}

TEST_CASE("the default client id applies to the global cloud only", "[delegated]") {
	const std::string def = "default-app";
	REQUIRE(ResolveDelegatedApp("", "", "https://graph.microsoft.com", def).client_id == def);
	REQUIRE(ResolveDelegatedApp("", "", "https://Graph.Microsoft.com/", def).client_id == def);
	for (const char *sovereign : {"https://graph.microsoft.us", "https://dod-graph.microsoft.us",
	                              "https://microsoftgraph.chinacloudapi.cn", "https://graph.microsoft.com.evil.example"}) {
		INFO(sovereign);
		const auto app = ResolveDelegatedApp("", "", sovereign, def);
		REQUIRE(app.client_id.empty());
		REQUIRE(app.tenant == "common");
		REQUIRE(ResolveDelegatedApp("", "mine", sovereign, def).client_id == "mine");
	}
}

TEST_CASE("what the secret writes wins over the defaults", "[delegated]") {
	const auto app = ResolveDelegatedApp("contoso.onmicrosoft.com", "mine", "https://graph.microsoft.com", "default-app");
	REQUIRE(app.tenant == "contoso.onmicrosoft.com");
	REQUIRE(app.client_id == "mine");
}

TEST_CASE("entra v2 endpoint URLs", "[delegated]") {
	REQUIRE(EntraUrl("https://login.microsoftonline.com", "contoso.onmicrosoft.com", "devicecode") ==
	        "https://login.microsoftonline.com/contoso.onmicrosoft.com/oauth2/v2.0/devicecode");
	REQUIRE(EntraUrl("https://login.microsoftonline.us/", "t", "token") ==
	        "https://login.microsoftonline.us/t/oauth2/v2.0/token");
	REQUIRE(EntraUrl("https://login.chinacloudapi.cn//", "t", "authorize") ==
	        "https://login.chinacloudapi.cn/t/oauth2/v2.0/authorize");
}

TEST_CASE("device code requests are public-client requests", "[delegated]") {
	auto dc = DeviceCodeRequest("cid", "s1 s2");
	REQUIRE(Get(dc, "client_id") == "cid");
	REQUIRE(Get(dc, "scope") == "s1 s2");
	REQUIRE_FALSE(Has(dc, "client_secret"));

}

TEST_CASE("device code responses parse and are validated", "[delegated]") {
	DeviceCodeGrant g;
	std::string err;
	REQUIRE(ParseDeviceCodeResponse(
	    R"({"user_code":"ABCD1234","device_code":"DAQABAAEAAAD","verification_uri":"https://login.microsoft.com/device",
	        "expires_in":900,"interval":5,"message":"To sign in, use a web browser..."})",
	    g, err));
	REQUIRE(g.user_code == "ABCD1234");
	REQUIRE(g.device_code == "DAQABAAEAAAD");
	REQUIRE(g.verification_uri == "https://login.microsoft.com/device");
	REQUIRE(g.expires_in == 900);
	REQUIRE(g.interval == 5);

	// Some Entra builds send the numbers as strings.
	REQUIRE(ParseDeviceCodeResponse(
	    R"({"user_code":"U","device_code":"D","verification_uri":"https://microsoft.com/devicelogin","expires_in":"900","interval":"5"})",
	    g, err));
	REQUIRE(g.expires_in == 900);
	REQUIRE(g.interval == 5);

	// No interval -> 0 here; the polling rule turns it into 5 s.
	REQUIRE(ParseDeviceCodeResponse(
	    R"({"user_code":"U","device_code":"D","verification_uri":"https://microsoft.com/devicelogin","expires_in":900})", g,
	    err));
	REQUIRE(g.interval == 0);

	REQUIRE_FALSE(ParseDeviceCodeResponse("not json", g, err));
	REQUIRE_FALSE(err.empty());
	REQUIRE_FALSE(ParseDeviceCodeResponse(R"({"user_code":"U","verification_uri":"https://x","expires_in":900})", g,
	                                      err)); // no device_code
	REQUIRE_FALSE(ParseDeviceCodeResponse(
	    R"({"user_code":"U","device_code":"D","verification_uri":"http://phish.example","expires_in":900})", g, err));
	REQUIRE_FALSE(ParseDeviceCodeResponse(
	    R"({"user_code":"U","device_code":"D","verification_uri":"https://x","expires_in":0})", g, err));
	// The error never echoes the device code.
	REQUIRE(err.find("\"D\"") == std::string::npos);
}

TEST_CASE("token replies classify per RFC 6749 / 8628 and Entra's AADSTS codes", "[delegated]") {
	REQUIRE(ClassifyTokenError(400, "authorization_pending", 70016) == TokenReplyKind::AUTHORIZATION_PENDING);
	REQUIRE(ClassifyTokenError(400, "slow_down", 0) == TokenReplyKind::SLOW_DOWN);
	REQUIRE(ClassifyTokenError(400, "expired_token", 70020) == TokenReplyKind::EXPIRED_TOKEN);
	REQUIRE(ClassifyTokenError(400, "authorization_declined", 0) == TokenReplyKind::DECLINED);
	REQUIRE(ClassifyTokenError(400, "access_denied", 0) == TokenReplyKind::DECLINED);

	// Consent: Entra reports it as invalid_grant or consent_required, with 65001.
	REQUIRE(ClassifyTokenError(400, "invalid_grant", 65001) == TokenReplyKind::CONSENT_REQUIRED);
	REQUIRE(ClassifyTokenError(400, "consent_required", 0) == TokenReplyKind::CONSENT_REQUIRED);
	REQUIRE(ClassifyTokenError(400, "interaction_required", 50076) == TokenReplyKind::INTERACTION_REQUIRED);

	// "Allow public client flows" is off.
	REQUIRE(ClassifyTokenError(401, "invalid_client", 7000218) == TokenReplyKind::PUBLIC_CLIENT_DISABLED);

	REQUIRE(ClassifyTokenError(400, "invalid_grant", 9002313) == TokenReplyKind::INVALID_GRANT);
	REQUIRE(ClassifyTokenError(400, "invalid_grant", 70008) == TokenReplyKind::INVALID_GRANT);

	REQUIRE(ClassifyTokenError(400, "invalid_client", 700016) == TokenReplyKind::INVALID_CLIENT);
	REQUIRE(ClassifyTokenError(400, "invalid_scope", 0) == TokenReplyKind::INVALID_CLIENT);
	REQUIRE(ClassifyTokenError(400, "unauthorized_client", 0) == TokenReplyKind::INVALID_CLIENT);
	REQUIRE(ClassifyTokenError(400, "invalid_request", 50011) == TokenReplyKind::INVALID_CLIENT);

	REQUIRE(ClassifyTokenError(429, "", 0) == TokenReplyKind::TRANSIENT);
	REQUIRE(ClassifyTokenError(503, "", 0) == TokenReplyKind::TRANSIENT);
	REQUIRE(ClassifyTokenError(400, "", 0) == TokenReplyKind::OTHER);
	// No answer at all: nothing was refused.
	REQUIRE(ClassifyTokenError(0, "", 0) == TokenReplyKind::TRANSIENT);
	// A 2xx is never an error, whatever the body claims.
	REQUIRE(ClassifyTokenError(200, "authorization_pending", 0) == TokenReplyKind::OTHER);
}

TEST_CASE("RFC 8628 polling interval", "[delegated]") {
	REQUIRE(InitialPollIntervalSeconds(0) == 5);
	REQUIRE(InitialPollIntervalSeconds(-3) == 5);
	REQUIRE(InitialPollIntervalSeconds(5) == 5);
	REQUIRE(InitialPollIntervalSeconds(1) == 1);
	REQUIRE(InitialPollIntervalSeconds(100000) == 60);

	REQUIRE(NextPollIntervalSeconds(5, TokenReplyKind::AUTHORIZATION_PENDING) == 5);
	REQUIRE(NextPollIntervalSeconds(5, TokenReplyKind::SLOW_DOWN) == 10);
	REQUIRE(NextPollIntervalSeconds(10, TokenReplyKind::SLOW_DOWN) == 15);
	REQUIRE(NextPollIntervalSeconds(58, TokenReplyKind::SLOW_DOWN) == 60);
	REQUIRE(NextPollIntervalSeconds(5, TokenReplyKind::TRANSIENT) == 5);
}

TEST_CASE("the device-code prompt shows the URL and user code only", "[delegated]") {
	DeviceCodeGrant g;
	g.device_code = "SECRET-DEVICE-CODE";
	g.user_code = "ABCD-1234";
	g.verification_uri = "https://login.microsoft.com/device";
	g.expires_in = 900;
	const auto p = DeviceCodePrompt(g);
	REQUIRE(p.find("https://login.microsoft.com/device") != std::string::npos);
	REQUIRE(p.find("ABCD-1234") != std::string::npos);
	REQUIRE(p.find("SECRET-DEVICE-CODE") == std::string::npos);
	REQUIRE(p.find('\n') == std::string::npos);
}

TEST_CASE("delegated error messages teach the fix", "[delegated]") {
	auto msg = [](TokenReplyKind kind, const char *error, int64_t code) {
		TokenReply r;
		r.kind = kind;
		r.error = error;
		r.aadsts = code;
		return DelegatedErrorMessage(r, "sp_user", "device_code");
	};
	auto has = [](const std::string &s, const char *needle) { return s.find(needle) != std::string::npos; };

	const auto consent = msg(TokenReplyKind::CONSENT_REQUIRED, "invalid_grant", 65001);
	REQUIRE(has(consent, "sp_user"));
	REQUIRE(has(consent, "device_code"));
	REQUIRE(has(consent, "consent"));
	REQUIRE(has(consent, "AADSTS65001"));

	REQUIRE(has(consent, "Files.ReadWrite.All")); // the default scope

	// GRAPH_SCOPE asked for more: the message names what was asked for, not
	// the default list (it sent people to the wrong permissions, 2026-11-10).
	TokenReply r;
	r.kind = TokenReplyKind::CONSENT_REQUIRED;
	r.error = "invalid_grant";
	r.aadsts = 65001;
	const auto notes = DelegatedErrorMessage(
	    r, "me", "device_code",
	    "https://graph.microsoft.com/Notes.ReadWrite https://graph.microsoft.com/Files.ReadWrite.All offline_access");
	REQUIRE(has(notes, "Notes.ReadWrite, Files.ReadWrite.All, offline_access"));
	REQUIRE_FALSE(has(notes, "https://"));
	REQUIRE_FALSE(has(notes, "Sites.ReadWrite.All"));

	REQUIRE(has(msg(TokenReplyKind::EXPIRED_TOKEN, "expired_token", 0), "expired"));
	REQUIRE(has(msg(TokenReplyKind::DECLINED, "authorization_declined", 0), "declined"));
	REQUIRE(has(msg(TokenReplyKind::PUBLIC_CLIENT_DISABLED, "invalid_client", 7000218), "public client flows"));
	REQUIRE(has(msg(TokenReplyKind::INVALID_GRANT, "invalid_grant", 70008), "sign in again"));
	REQUIRE(has(msg(TokenReplyKind::INTERACTION_REQUIRED, "interaction_required", 50076), "sign in again"));
	REQUIRE(has(msg(TokenReplyKind::INVALID_CLIENT, "invalid_client", 700016), "CLIENT_ID"));
	// One line, so it reads cleanly in a DuckDB error.
	REQUIRE_FALSE(has(consent, "\n"));
}

TEST_CASE("redirect port", "[delegated]") {
	int port = 0;
	REQUIRE(ParseRedirectPort("", port));
	REQUIRE(port == 8020);
	REQUIRE(ParseRedirectPort("53682", port));
	REQUIRE(port == 53682);
	REQUIRE_FALSE(ParseRedirectPort("80", port));
	REQUIRE_FALSE(ParseRedirectPort("65536", port));
	REQUIRE_FALSE(ParseRedirectPort("8020x", port));
	REQUIRE_FALSE(ParseRedirectPort("-1", port));
	REQUIRE_FALSE(ParseRedirectPort("99999999999999999999", port));
}

TEST_CASE("browser launch needs a display on non-Apple POSIX", "[delegated]") {
	REQUIRE(CanLaunchBrowser(false, "", ""));
	REQUIRE_FALSE(CanLaunchBrowser(true, "", ""));
	REQUIRE(CanLaunchBrowser(true, ":0", ""));
	REQUIRE(CanLaunchBrowser(true, "", "wayland-0"));
}

TEST_CASE("which credentials are delegated (user) ones", "[delegated]") {
	REQUIRE(IsDelegatedCredential("device_code", false));
	REQUIRE(IsDelegatedCredential("authorization_code", false));
	// A config refresh token without a client secret came from a public client.
	REQUIRE(IsDelegatedCredential("config", false));
	REQUIRE_FALSE(IsDelegatedCredential("config", true));
	REQUIRE_FALSE(IsDelegatedCredential("client_credentials", true));
	REQUIRE_FALSE(IsDelegatedCredential("client_credentials", false));
}

TEST_CASE("user codes are short and printable", "[delegated]") {
	REQUIRE(IsValidUserCode("GW68JTTUN"));
	REQUIRE(IsValidUserCode("ABCD-1234"));
	REQUIRE(IsValidUserCode("abc123"));
	REQUIRE_FALSE(IsValidUserCode(""));
	REQUIRE_FALSE(IsValidUserCode("ABCDEFGHIJKLMNOPQ")); // 17
	REQUIRE_FALSE(IsValidUserCode("ABC\nDEF"));
	REQUIRE_FALSE(IsValidUserCode("ABC\x1b[2JDEF"));
	REQUIRE_FALSE(IsValidUserCode("ABC DEF"));
	REQUIRE_FALSE(IsValidUserCode("ABC\xC3\xA4"));
}

TEST_CASE("verification URIs must be a Microsoft https sign-in page", "[delegated]") {
	REQUIRE(IsAllowedVerificationUri("https://login.microsoft.com/device"));
	REQUIRE(IsAllowedVerificationUri("https://microsoft.com/devicelogin"));
	REQUIRE(IsAllowedVerificationUri("https://www.microsoft.com/link"));
	REQUIRE(IsAllowedVerificationUri("https://login.microsoftonline.us/common/oauth2/deviceauth"));
	REQUIRE(IsAllowedVerificationUri("https://microsoft.com/deviceloginchina"));
	REQUIRE(IsAllowedVerificationUri("https://login.chinacloudapi.cn/common/oauth2/deviceauth"));
	REQUIRE_FALSE(IsAllowedVerificationUri("http://login.microsoft.com/device"));
	REQUIRE_FALSE(IsAllowedVerificationUri("https://login.microsoft.com.evil.example/device"));
	REQUIRE_FALSE(IsAllowedVerificationUri("https://evilmicrosoft.com/device"));
	REQUIRE_FALSE(IsAllowedVerificationUri("https://user@login.microsoft.com/device"));
	REQUIRE_FALSE(IsAllowedVerificationUri("https://login.microsoft.com:8443/device"));
	REQUIRE_FALSE(IsAllowedVerificationUri("https://login.microsoft.com/dev\nice"));
	REQUIRE_FALSE(IsAllowedVerificationUri("https://login.microsoft.com/\x1b[31mdevice"));
	REQUIRE_FALSE(IsAllowedVerificationUri("https://login.microsoft.com/de vice"));
	REQUIRE_FALSE(IsAllowedVerificationUri("https:///device"));
}

TEST_CASE("device code responses with a hostile prompt are refused", "[delegated]") {
	DeviceCodeGrant g;
	std::string err;
	REQUIRE_FALSE(ParseDeviceCodeResponse(
	    R"({"user_code":"AB\nCD","device_code":"D","verification_uri":"https://login.microsoft.com/device","expires_in":900})",
	    g, err));
	REQUIRE_FALSE(ParseDeviceCodeResponse(
	    R"({"user_code":"ABCD","device_code":"D","verification_uri":"https://phish.example/device","expires_in":900})", g,
	    err));
	REQUIRE_FALSE(ParseDeviceCodeResponse(
	    R"({"user_code":"ABCD\u001b[2J","device_code":"D","verification_uri":"https://login.microsoft.com/device","expires_in":900})",
	    g, err));
}

TEST_CASE("the prompt never claims zero minutes", "[delegated]") {
	DeviceCodeGrant g;
	g.user_code = "ABCD";
	g.verification_uri = "https://login.microsoft.com/device";
	g.expires_in = 45;
	REQUIRE(DeviceCodePrompt(g).find("valid for 1 minutes") != std::string::npos);
	g.expires_in = 900;
	REQUIRE(DeviceCodePrompt(g).find("valid for 15 minutes") != std::string::npos);
}

TEST_CASE("a single-tenant app without TENANT_ID is told to give one", "[delegated]") {
	for (int code : {50194, 50059}) {
		TokenReply reply;
		reply.kind = TokenReplyKind::INVALID_CLIENT;
		reply.error = "invalid_request";
		reply.aadsts = code;
		const auto message = DelegatedErrorMessage(reply, "sp_user", "device_code");
		CHECK(message.find("one tenant only: add TENANT_ID") != std::string::npos);
		CHECK(message.find("AADSTS" + std::to_string(code)) != std::string::npos);
	}
}
