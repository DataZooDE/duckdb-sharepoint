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

TEST_CASE("an address on the request line has no spaces, controls or other alphabets", "[request]") {
	REQUIRE(RequestTarget("/v1.0/a b?x=\xc3\xa9\"<>\r\n") == "/v1.0/a%20b?x=%C3%A9%22%3C%3E%0D%0A");
	const std::string fine = "/v1.0/drives/b!x/root:/a%20b%2Fc:/children?$select=a,b&$expand=c($select=d)&$filter=e%20eq%20'f'";
	REQUIRE(RequestTarget(fine) == fine);
	REQUIRE(RequestTarget("/x?$skiptoken=a%2Bb%3D%3D&b=2&a=1+1") == "/x?$skiptoken=a%2Bb%3D%3D&b=2&a=1+1");
}

TEST_CASE("ranged reply acceptance", "[request]") {
	std::string body = "hello";
	REQUIRE(AcceptRangeReply(206, "bytes 10-14/100", body, 10, 5));
	REQUIRE(body == "hello");
	// 206 of the wrong length or for the wrong start is not our range.
	body = "hell";
	REQUIRE_FALSE(AcceptRangeReply(206, "", body, 10, 5));
	body = "hello";
	REQUIRE_FALSE(AcceptRangeReply(206, "bytes 0-4/100", body, 10, 5));
	// 200 = whole file: sliced, or refused if too short.
	body = "0123456789abcdef";
	REQUIRE(AcceptRangeReply(200, "", body, 10, 5));
	REQUIRE(body == "abcde");
	body = "0123";
	REQUIRE_FALSE(AcceptRangeReply(200, "", body, 10, 5));
	body = "x";
	REQUIRE_FALSE(AcceptRangeReply(404, "", body, 0, 1));
}
