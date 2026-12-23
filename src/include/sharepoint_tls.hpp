// A TLS connection that breaks must not end the process, and closing one must
// not wait for the server. Include after "httplib.hpp" with
// CPPHTTPLIB_OPENSSL_SUPPORT defined.
#pragma once

#include <openssl/ssl.h>

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <pthread.h>
#include <sys/socket.h>
#endif

namespace duckdb {
namespace sharepoint {

//! Holds SIGPIPE back in this thread. OpenSSL writes without MSG_NOSIGNAL, so
//! a connection that broke raises it, and the DuckDB CLI does not ignore it.
//! Declare it before the client: the client's destructor writes too. One that
//! this caused is taken out of the queue again; one that was already waiting or
//! blocked stays as it was. No process-wide handler: the process is the user's.
class HoldSigpipe {
public:
#ifdef _WIN32
	HoldSigpipe() = default;
#else
	HoldSigpipe() {
		sigset_t waiting;
		sigemptyset(&waiting);
		sigpending(&waiting);
		was_waiting = sigismember(&waiting, SIGPIPE) == 1;
		sigemptyset(&sigpipe);
		sigaddset(&sigpipe, SIGPIPE);
		pthread_sigmask(SIG_BLOCK, &sigpipe, &before);
	}
	~HoldSigpipe() {
		const auto saved_errno = errno;
		sigset_t waiting;
		sigemptyset(&waiting);
		sigpending(&waiting);
		if (!was_waiting && sigismember(&waiting, SIGPIPE) == 1) {
			int which;
			sigwait(&sigpipe, &which); // ours: taken out before the mask is as it was
		}
		pthread_sigmask(SIG_SETMASK, &before, nullptr);
		errno = saved_errno;
	}

private:
	sigset_t sigpipe, before;
	bool was_waiting;
#endif
	HoldSigpipe(const HoldSigpipe &) = delete;
	HoldSigpipe &operator=(const HoldSigpipe &) = delete;
};

//! OpenSSL reports the close_notify it has just sent. httplib then waits, as
//! long as the read time-out, for the server's: with the receiving side shut
//! there is nothing to wait for.
inline void StopReceivingAfterGoodbye(const SSL *ssl, int where, int alert) {
	if (where == SSL_CB_WRITE_ALERT && (alert & 0xff) == SSL_AD_CLOSE_NOTIFY) {
#ifdef _WIN32
		::shutdown(SSL_get_fd(ssl), SD_RECEIVE);
#else
		::shutdown(SSL_get_fd(ssl), SHUT_RD);
#endif
	}
}

//! For a socket of our own, macOS: it sends SIGPIPE to the whole process, so
//! blocking it in one thread is not enough.
inline void NoSigpipeOnSocket(int fd) {
#ifdef SO_NOSIGPIPE
	int on = 1;
	::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#else
	(void)fd;
#endif
}

//! For every client, before its first request.
template <class CLIENT>
void PrepareClient(CLIENT &client) {
#ifdef SO_NOSIGPIPE
	client.set_socket_options([](socket_t sock) { NoSigpipeOnSocket(sock); });
#endif
#ifdef CPPHTTPLIB_SSL_ENABLED // DuckDB 2.0's httplib
	auto ctx = static_cast<SSL_CTX *>(client.tls_context());
#else
	auto ctx = client.ssl_context();
#endif
	if (ctx) {
		SSL_CTX_set_info_callback(ctx, StopReceivingAfterGoodbye);
	}
}

} // namespace sharepoint
} // namespace duckdb
