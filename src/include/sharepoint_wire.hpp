#pragma once
// What all requests of this process share, over datazoo-http: open connections,
// one governor per login and host, TLS set-ups, tokens.

#include "datazoo/http/exchange.hpp"
#include "datazoo/http/httplib_transport.hpp"
#include "datazoo/http/redactor.hpp"
#include "datazoo/oauth2/token_store.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace duckdb {
namespace sharepoint {

namespace http = datazoo::http;
namespace oauth2 = datazoo::oauth2;

//! How long a request may stand still.
struct Patience {
	std::chrono::milliseconds connect {30000};
	std::chrono::milliseconds silence {300000}; // without a byte in either direction
};

class Wire {
public:
	//! Never destroyed: OpenSSL may be gone before static destructors run. A
	//! forked child gets its own: it must neither use the parent's connections
	//! nor wait for a lock that another thread held at that moment.
	static Wire &Get();

	http::ConnectionPool pool;

	//! Kept for good: a pause that a site asked for outlives the query that ran
	//! into it. `login` is a hash, empty for requests without one.
	http::SharedGovernor &GovernorOf(const http::Origin &origin, const std::string &login);
	//! Trusts the certificates in SSL_CERT_FILE, else the system's.
	std::shared_ptr<http::Transport> TransportFor(const Patience &patience);

private:
	struct Cached {
		std::shared_ptr<http::Transport> transport;
		http::TimePoint made;
	};
	std::mutex lock;
	std::map<std::string, std::unique_ptr<http::SharedGovernor>> governors;
	std::map<std::string, Cached> transports;
};

//! Every live credential of this process, to keep it out of the log.
http::Redactor &LiveSecrets();
//! Access tokens per login. A forked child keeps them.
oauth2::TokenStore &Tokens();

} // namespace sharepoint
} // namespace duckdb
