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

namespace {
const char *const kPlain = R"({"error":{"code":"generalException","message":"x"}})";

bool Is(const ReplyJudgement &j, ReplyVerdict verdict, bool throttled) {
	return j.verdict == verdict && j.throttled == throttled;
}
} // namespace

TEST_CASE("a throttled request has been refused, whatever its status", "[reply]") {
	REQUIRE(Is(JudgeGraphReply(429, false, ""), ReplyVerdict::REFUSED, true));
	for (auto code : {"activityLimitReached", "quotaLimitReached", "serviceNotAvailable"}) {
		const auto body = std::string(R"({"error":{"code":")") + code + "\"}}";
		for (int status : {400, 403, 429, 503, 509}) {
			REQUIRE(Is(JudgeGraphReply(status, false, body), ReplyVerdict::REFUSED, true));
		}
	}
	REQUIRE(Is(JudgeGraphReply(503, true, ""), ReplyVerdict::REFUSED, true));
}

TEST_CASE("a bare 503 may come from a gateway after Graph has acted, and concerns no other request", "[reply]") {
	REQUIRE(Is(JudgeGraphReply(503, false, kPlain), ReplyVerdict::FAILED, false));
	REQUIRE(Is(JudgeGraphReply(503, false, "<html>"), ReplyVerdict::FAILED, false));
}

TEST_CASE("server errors are repeated, except those that do not go away", "[reply]") {
	for (int status : {500, 502, 504, 509}) {
		REQUIRE(Is(JudgeGraphReply(status, false, kPlain), ReplyVerdict::FAILED, false));
	}
	REQUIRE(Is(JudgeGraphReply(501, false, kPlain), ReplyVerdict::FINAL, false)); // an upload onto a folder
	REQUIRE(Is(JudgeGraphReply(507, false, kPlain), ReplyVerdict::FINAL, false)); // the storage is full
}

TEST_CASE("a refused token was not acted on", "[reply]") {
	REQUIRE(Is(JudgeGraphReply(401, false, kPlain), ReplyVerdict::REFUSED, false));
}

TEST_CASE("everything else is an answer", "[reply]") {
	for (int status : {200, 201, 204, 206, 302, 400, 403, 404, 409, 412, 416, 423}) {
		REQUIRE(Is(JudgeGraphReply(status, false, kPlain), ReplyVerdict::FINAL, false));
	}
}

TEST_CASE("the bytes of a file are never read as an error", "[reply]") {
	const auto file = R"({"error":{"code":"activityLimitReached"}})";
	REQUIRE(Is(JudgeGraphReply(200, false, file), ReplyVerdict::FINAL, false));
	REQUIRE(Is(JudgeGraphReply(206, false, file), ReplyVerdict::FINAL, false));
}
