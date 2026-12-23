#include "sharepoint_graph_reply.hpp"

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

} // namespace sharepoint
} // namespace duckdb
