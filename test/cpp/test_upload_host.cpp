// The one test that needs a source of the datazoo-http submodule, so it is not in
// the standalone build (test/cpp/CMakeLists.txt).
#include "sharepoint_identity.hpp"

#include "datazoo/http/request.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace duckdb::sharepoint;

TEST_CASE("the upload allow-list and the sender agree on the host", "[identity][upload]") {
	// The allow-list parses the URL itself; the request is sent to the host
	// datazoo-http's parser finds. Whenever the allow-list
	// says yes, the sender must reach exactly the host that was checked, on
	// 443. Both end the authority at the first of '/', '?' or '#'.
	struct Case {
		const char *url;
		const char *host; // expected (lowercased) host if allowed, else nullptr
	};
	const Case cases[] = {
	    {"https://contoso.sharepoint.com/_api/v2.0/x/uploadSession?tempauth=t", "contoso.sharepoint.com"},
	    {"https://contoso-my.sharepoint.com/personal/u?x=1", "contoso-my.sharepoint.com"},
	    {"https://Contoso.SharePoint.com/x", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com?tempauth=t", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com#frag", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com?x=@evil.example", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com#@evil.example", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com/@evil.example", "contoso.sharepoint.com"},
	    {"https://evil.example?@contoso.sharepoint.com", nullptr},
	    {"https://evil.example#.contoso.sharepoint.com", nullptr},
	    {"https://evil.example/.contoso.sharepoint.com", nullptr},
	    {"https://contoso.sharepoint.com@evil.example/x", nullptr},
	    {"https://contoso.sharepoint.com:443/x", nullptr},
	    {"https://contoso.sharepoint.com\\.evil.example/x", nullptr},
	};
	for (const auto &c : cases) {
		INFO(c.url);
		const bool allowed = IsAllowedUploadUrl(c.url, "https://graph.microsoft.com");
		REQUIRE(allowed == (c.host != nullptr));
		if (!allowed) {
			continue;
		}
		// Where datazoo-http will send it.
		const auto url = datazoo::http::ParseUrl(c.url);
		REQUIRE(url.origin.scheme == "https");
		REQUIRE(url.origin.host == c.host);
		REQUIRE(url.origin.port == 443);
		REQUIRE(url.target.front() == '/');
	}
}
