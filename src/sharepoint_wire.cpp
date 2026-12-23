#include "sharepoint_wire.hpp"
#include "sharepoint_version.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#ifndef _WIN32
#include <pthread.h>
#endif

namespace duckdb {
namespace sharepoint {

namespace {

//! A changed trust store is noticed then.
constexpr std::chrono::minutes kTransportAge {5};

//! No limit of our own on requests at a time: DuckDB's threads are one. Only a
//! site that throttles lowers it. (The library's ceiling without a scan is 1.)
constexpr uint32_t kRequestsAtATime = 1024;

//! As OpenSSL opens it, so that a path means what it always meant. Empty if
//! there is no such file: then the system's store decides.
std::string ReadPemFile(const std::string &path) {
	std::string out;
	std::unique_ptr<BIO, decltype(&BIO_free)> file(path.empty() ? nullptr : BIO_new_file(path.c_str(), "rb"), BIO_free);
	char buffer[16384];
	for (int n; file && (n = BIO_read(file.get(), buffer, sizeof(buffer))) > 0;) {
		out.append(buffer, static_cast<std::size_t>(n));
	}
	ERR_clear_error();
	return out;
}

} // namespace

Wire &Wire::Get() {
	static std::atomic<Wire *> wire {nullptr};
	static std::once_flag once;
	std::call_once(once, [] {
		wire = new Wire();
#ifndef _WIN32
		pthread_atfork(nullptr, nullptr, [] { wire = new Wire(); });
#endif
	});
	return *wire.load();
}

http::SharedGovernor &Wire::GovernorOf(const http::Origin &origin, const std::string &login) {
	std::lock_guard<std::mutex> guard(lock);
	auto &slot = governors[origin.Base() + "|" + login];
	if (!slot) {
		slot.reset(new http::SharedGovernor());
		slot->governor.AddScan(kRequestsAtATime);
	}
	return *slot;
}

std::shared_ptr<http::Transport> Wire::TransportFor(const Patience &patience) {
	const char *env = std::getenv("SSL_CERT_FILE");
	const std::string ca_file = env ? env : "";
	const auto key =
	    std::to_string(patience.connect.count()) + "|" + std::to_string(patience.silence.count()) + "|" + ca_file;
	const auto now = std::chrono::steady_clock::now();
	std::lock_guard<std::mutex> guard(lock);
	auto &cached = transports[key];
	if (!cached.transport || now - cached.made > kTransportAge) {
		http::TransportConfig config;
		config.ca_pem = ReadPemFile(ca_file);
		config.connect_timeout = patience.connect;
		config.read_timeout = patience.silence;
		config.user_agent = "duckdb-sharepoint/" + SharepointVersion();
		cached = {std::make_shared<http::HttplibTransport>(config), now};
	}
	return cached.transport;
}

http::Redactor &LiveSecrets() {
	static auto redactor = new http::Redactor();
	return *redactor;
}

oauth2::TokenStore &Tokens() {
	static auto store = new oauth2::TokenStore();
	return *store;
}

} // namespace sharepoint
} // namespace duckdb
