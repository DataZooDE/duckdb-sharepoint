#include "sharepoint_graph_reply.hpp"
#include "sharepoint_errors.hpp"

#include <picojson.h>

namespace duckdb {
namespace sharepoint {

void ParseGraphError(const std::string &body, std::string &code, std::string &message) {
	code.clear();
	message.clear();
	picojson::value v;
	if (!picojson::parse(v, body).empty() || !v.is<picojson::object>()) {
		return;
	}
	auto &o = v.get<picojson::object>();
	auto it = o.find("error");
	if (it == o.end() || !it->second.is<picojson::object>()) {
		return;
	}
	auto &e = it->second.get<picojson::object>();
	auto c = e.find("code");
	if (c != e.end() && c->second.is<std::string>()) {
		code = c->second.get<std::string>();
	}
	auto m = e.find("message");
	if (m != e.end() && m->second.is<std::string>()) {
		message = m->second.get<std::string>();
	}
}

std::string GraphErrorCode(const std::string &body) {
	std::string code, message;
	ParseGraphError(body, code, message);
	return code;
}

ReplyJudgement JudgeGraphReply(int http_status, bool names_a_pause, const std::string &body) {
	if (http_status < 400) {
		return {};
	}
	const auto code = GraphErrorCode(body);
	switch (ClassifyGraphError(http_status, code)) {
	case GraphErrorKind::THROTTLED: {
		// A 503 with nothing of Graph in it may come from a gateway that gave up
		// waiting, after Graph has acted.
		const bool bare = http_status == 503 && !names_a_pause && ClassifyGraphError(400, code) != GraphErrorKind::THROTTLED;
		return {bare ? ReplyVerdict::FAILED : ReplyVerdict::REFUSED, true};
	}
	case GraphErrorKind::UNAUTHENTICATED:
		return {ReplyVerdict::REFUSED, false};
	case GraphErrorKind::SERVER:
		// Not implemented and storage full do not go away.
		return {http_status == 501 || http_status == 507 ? ReplyVerdict::FINAL : ReplyVerdict::FAILED, false};
	default:
		return {};
	}
}

} // namespace sharepoint
} // namespace duckdb
