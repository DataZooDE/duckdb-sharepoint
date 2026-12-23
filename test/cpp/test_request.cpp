// What goes into the address of a Graph request.
#include "sharepoint_request.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace duckdb::sharepoint;

TEST_CASE("a path keeps its slashes and nothing else that is reserved", "[request]") {
	REQUIRE(EncodeGraphPath("Finance/2026/a-b_c.~x") == "Finance/2026/a-b_c.~x");
	REQUIRE(EncodeGraphPath("Q1 100%/a+b&c=d#e?f.csv") == "Q1%20100%25/a%2Bb%26c%3Dd%23e%3Ff.csv");
	REQUIRE(EncodeGraphPath("\xc3\x9c" "bersicht's.xlsx") == "%C3%9Cbersicht%27s.xlsx");
	REQUIRE(EncodeGraphPath("").empty());
}

TEST_CASE("a workbook name is one segment", "[request]") {
	REQUIRE(EncodeWorkbookName("Sales 2026/27") == "Sales%202026%2F27");
	REQUIRE(EncodeWorkbookName("fields/Status eq 'Open'") == "fields%2FStatus%20eq%20%27Open%27");
}

TEST_CASE("a next link is reduced to path and query, byte for byte", "[request]") {
	REQUIRE(GraphPathOfLink("https://graph.microsoft.com/v1.0/me/x?$skiptoken=b%3D1&a=2%2B") ==
	        "/v1.0/me/x?$skiptoken=b%3D1&a=2%2B");
	REQUIRE(GraphPathOfLink("/v1.0/me/x?$top=2") == "/v1.0/me/x?$top=2");
	REQUIRE(GraphPathOfLink("https://graph.microsoft.com").empty());
}
