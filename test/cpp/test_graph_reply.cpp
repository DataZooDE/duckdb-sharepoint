// What a Graph reply says.
#include "sharepoint_graph_reply.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace duckdb::sharepoint;

TEST_CASE("code and message of an error body", "[reply]") {
	std::string code, message;
	ParseGraphError(R"({"error":{"code":"itemNotFound","message":"The resource could not be found."}})", code, message);
	REQUIRE(code == "itemNotFound");
	REQUIRE(message == "The resource could not be found.");
	REQUIRE(GraphErrorCode(R"({"error":{"code":"activityLimitReached"}})") == "activityLimitReached");
}

TEST_CASE("what is no Graph error has neither code nor message", "[reply]") {
	for (auto body : {"", "<html>502</html>", "[1]", "{}", R"({"error":"invalid_grant"})", R"({"error":{"code":7}})"}) {
		std::string code = "old", message = "old";
		ParseGraphError(body, code, message);
		REQUIRE(code.empty());
		REQUIRE(message.empty());
	}
}
