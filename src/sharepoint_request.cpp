#include "sharepoint_request.hpp"

namespace duckdb {
namespace sharepoint {

std::string EncodeGraphPath(const std::string &path) {
	static const char *hex = "0123456789ABCDEF";
	std::string out;
	for (unsigned char c : path) {
		if (c == '/' || c == '-' || c == '_' || c == '.' || c == '~' || (c >= '0' && c <= '9') ||
		    (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
			out += static_cast<char>(c);
		} else {
			out += '%';
			out += hex[c >> 4];
			out += hex[c & 0xF];
		}
	}
	return out;
}

std::string EncodeWorkbookName(const std::string &name) {
	std::string out;
	for (char c : EncodeGraphPath(name)) {
		if (c == '/') {
			out += "%2F";
		} else {
			out += c;
		}
	}
	return out;
}

std::string GraphPathOfLink(const std::string &link) {
	const auto scheme = link.find("://");
	if (scheme == std::string::npos) {
		return link;
	}
	const auto slash = link.find('/', scheme + 3);
	return slash == std::string::npos ? std::string() : link.substr(slash);
}

std::string RequestTarget(const std::string &path) {
	static const char *hex = "0123456789ABCDEF";
	std::string out;
	for (unsigned char c : path) {
		if (c <= 0x20 || c >= 0x7F || c == '"' || c == '<' || c == '>') {
			out += '%';
			out += hex[c >> 4];
			out += hex[c & 0xF];
		} else {
			out += static_cast<char>(c);
		}
	}
	return out;
}

} // namespace sharepoint
} // namespace duckdb
