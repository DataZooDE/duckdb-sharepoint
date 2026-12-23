#include "sharepoint_request.hpp"

#include <cstdint>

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

namespace {

//! All of `s` as a number, digits only.
bool ParseNumber(const std::string &s, uint64_t &out) {
	if (s.empty()) {
		return false;
	}
	out = 0;
	for (char c : s) {
		const auto digit = static_cast<uint64_t>(c - '0');
		if (c < '0' || c > '9' || out > (UINT64_MAX - digit) / 10) {
			return false;
		}
		out = out * 10 + digit;
	}
	return true;
}

} // namespace

bool AcceptRangeReply(int status, const std::string &content_range, std::string &body, uint64_t offset,
                      uint64_t length) {
	if (status == 206) {
		if (body.size() != length) {
			return false;
		}
		if (!content_range.empty()) {
			// "bytes <start>-<end>/<total>"
			static const std::string kUnit = "bytes ";
			auto dash = content_range.find('-');
			uint64_t start = 0;
			if (content_range.compare(0, kUnit.size(), kUnit) != 0 || dash == std::string::npos ||
			    !ParseNumber(content_range.substr(kUnit.size(), dash - kUnit.size()), start) || start != offset) {
				return false;
			}
		}
		return true;
	}
	if (status == 200) {
		if (offset > body.size() || length > body.size() - offset) {
			return false;
		}
		body = body.substr(offset, length);
		return true;
	}
	return false;
}

} // namespace sharepoint
} // namespace duckdb
