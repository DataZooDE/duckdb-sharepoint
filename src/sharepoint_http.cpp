#include "sharepoint_http.hpp"
#include "sharepoint_counters.hpp"
#include "sharepoint_errors.hpp"
#include "sharepoint_graph_reply.hpp"
#include "sharepoint_request.hpp"

#include "datazoo/http_duckdb/query.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_opener.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/database.hpp"

#include <algorithm>
#include <cstdint>
#include <random>
#include <thread>

namespace duckdb {
namespace sharepoint {

namespace {

//! Beyond the largest answer there is, an attachment of 250 MB. An answer without
//! an end must not take all the memory.
constexpr std::size_t kMaxReplyBytes = std::size_t(512) << 20;

constexpr std::chrono::seconds kCleanUpTime {10}; // for one request

} // namespace

//! When the clean-up after a query that stopped has to give up: half a minute
//! after the site's last answer, not counting that it is throttling. A COPY can
//! have written hundreds of files, so the clean-up as a whole has no limit;
//! without a connection it must end.
class CleanUpEnd : public ClientContextState {
public:
	http::TimePoint Get() {
		lock_guard<mutex> guard(lock);
		if (!begun) {
			SetEnd();
		}
		return end;
	}
	void Answered() {
		lock_guard<mutex> guard(lock);
		SetEnd();
	}
	void QueryBegin(ClientContext &) override {
		lock_guard<mutex> guard(lock);
		begun = false;
	}

private:
	void SetEnd() {
		begun = true;
		end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	}

	mutex lock;
	bool begun = false;
	http::TimePoint end;
};

namespace {

http::Judgement Judge(const http::Attempt &a) {
	const auto judged =
	    JudgeGraphReply(a.response.status, !a.response.Header("retry-after").empty(), a.response.body);
	http::Judgement out;
	out.throttled = judged.throttled;
	out.verdict = judged.verdict == ReplyVerdict::REFUSED  ? http::Verdict::REFUSED
	              : judged.verdict == ReplyVerdict::FAILED ? http::Verdict::FAILED
	                                                       : http::Verdict::FINAL;
	return out;
}

http::Attempt Send(const RequestScope &scope, http::Request request, http::Authenticator *login, int tries,
                   Urgency urgency, const Patience &patience = Patience()) {
	scope.RequireAccess();
	auto &wire = Wire::Get();
	http::Policy policy;
	policy.max_retries = tries - 1;
	policy.longest_delay = std::chrono::seconds(20);
	policy.longest_retry_after = std::chrono::seconds(kMaxRetryAfterSeconds);
	policy.retry_after_only_lengthens = true;
	policy.jitter = 0.25;
	policy.judge = Judge;
	policy.observe = [&](const http::Request &sent, const http::Attempt &a) {
		scope.Log(sent, a);
		scope.SawAttempt(a);
		if (login && a.Answered()) {
			if (Judge(a).throttled) {
				IncrementCounter(Counter::THROTTLED);
			} else if (a.response.status == 403) {
				// A permission is written into the token: the next statement must see
				// what an administrator has granted since.
				Tokens().Forget(login->Identity());
			}
		}
	};
	http::Canceller canceller;
	if (urgency == Urgency::CLEAN_UP) {
		canceller.deadline = std::chrono::steady_clock::now() + kCleanUpTime;
	} else {
		scope.Check(); // DuckDB's own error, before anything is sent
		canceller = scope.Canceller();
	}
	http::Outcome done;
	try {
		// Cleaning up has seconds, and is the last chance to do it: it does not
		// join a pause that other requests of this login were asked for.
		http::SharedGovernor alone;
		auto &governor = urgency == Urgency::CLEAN_UP || scope.Outlives()
		                     ? alone
		                     : wire.governors.Of(request.origin, login ? login->Identity() : string());
		const auto transport = wire.TransportFor(patience);
		done = http::Exchange({*transport, wire.pool, governor, http::Clock::System()}, std::move(request),
		                      std::move(canceller), std::move(policy), login)
		           .Run();
	} catch (std::invalid_argument &e) { // a request that must not go out, or an unusable SSL_CERT_FILE
		throw InvalidInputException("sharepoint: " + string(e.what()));
	}
	if (done.attempts > 1) {
		IncrementCounter(Counter::RETRY, static_cast<uint64_t>(done.attempts - 1));
	}
	if (done.attempt.failure == http::Failure::CANCELLED) {
		scope.Check();
		throw InterruptException();
	}
	return std::move(done.attempt);
}

} // namespace

RequestScope::RequestScope(optional_ptr<FileOpener> opener) {
	if (auto context = FileOpener::TryGetClientContext(opener)) {
		query = context->shared_from_this();
	}
	if (auto db = FileOpener::TryGetDatabase(opener)) {
		database = db->shared_from_this();
	}
}

RequestScope::RequestScope(ClientContext &context, string file_p)
    : query(context.shared_from_this()), database(DatabaseInstance::GetDatabase(context).shared_from_this()),
      check_access(true), file(std::move(file_p)) {
}

void RequestScope::RequireAccess() const {
	auto context = check_access ? query.lock() : nullptr;
	if (!context) {
		return;
	}
	if (file.empty()) {
		http::RequireExternalAccess(*context, "Microsoft 365 cannot be reached");
	} else {
		http::RequireFileAccess(*context, file);
	}
}

void RequestScope::OutliveQuery() {
	auto context = query.lock();
	if (context && http::QueryCanceller(*context).Stopped()) {
		clean_up = context->registered_state->GetOrCreate<CleanUpEnd>("sharepoint_clean_up");
	}
}

void RequestScope::SawAttempt(const http::Attempt &attempt) const {
	if (clean_up && attempt.Answered() && !Judge(attempt).throttled) {
		clean_up->Answered();
	}
}

void RequestScope::Check() const {
	if (clean_up) {
		if (std::chrono::steady_clock::now() >= clean_up->Get()) {
			throw InterruptException();
		}
		return;
	}
	if (auto context = query.lock()) {
		http::QueryCanceller(*context).Check();
	}
}

http::Canceller RequestScope::Canceller() const {
	http::Canceller out;
	if (clean_up) {
		out.deadline = std::min(clean_up->Get(), std::chrono::steady_clock::now() + kCleanUpTime);
		return out;
	}
	out.stopped = [this] {
		auto context = query.lock();
		return context && http::QueryCanceller(*context).Stopped();
	};
	return out;
}

void RequestScope::Pause(int failed_attempt, int retry_after_seconds) const {
	// Per thread, so concurrent scan threads spread out.
	static thread_local std::mt19937 rng(std::random_device {}());
	std::uniform_real_distribution<double> jitter(0.75, 1.25);
	const auto end = std::chrono::steady_clock::now() +
	                 std::chrono::milliseconds(BackoffDelayMs(failed_attempt, retry_after_seconds, jitter(rng)));
	for (auto now = std::chrono::steady_clock::now(); now < end; now = std::chrono::steady_clock::now()) {
		Check();
		std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(end - now, std::chrono::milliseconds(10)));
	}
}

void RequestScope::Log(const http::Request &request, const http::Attempt &attempt) const {
	if (auto context = query.lock()) {
		http::LogAttempt(Logger::Get(*context), &LiveSecrets(), request, attempt);
	} else if (auto db = database.lock()) {
		http::LogAttempt(Logger::Get(*db), &LiveSecrets(), request, attempt);
	}
}

http::Request NewRequest(const string &method, const string &base, const string &path, http::Repeat repeat) {
	try {
		auto request = http::Request::Make(method, http::ParseUrl(base + RequestTarget(path)));
		request.repeat = repeat;
		request.max_body_bytes = kMaxReplyBytes;
		return request;
	} catch (std::invalid_argument &e) {
		throw InvalidInputException("sharepoint: " + string(e.what()));
	}
}

http::Attempt SendWithLogin(const RequestScope &scope, http::Request request, http::Authenticator &login,
                            Urgency urgency) {
	return Send(scope, std::move(request), &login, kMaxGraphAttempts, urgency);
}

http::Attempt SendSigned(const RequestScope &scope, const string &url, http::Request request, int tries,
                         Urgency urgency) {
	http::Url address;
	try {
		address = http::ParseUrl(url);
	} catch (std::invalid_argument &) {
	}
	if (!address.origin.Secure()) {
		throw InvalidInputException(
		    "sharepoint: refusing a pre-authenticated URL that is not a well-formed https URL");
	}
	request.origin = std::move(address.origin);
	request.target = std::move(address.target);
	return Send(scope, std::move(request), nullptr, tries, urgency);
}

http::Attempt SendToThisMachine(const RequestScope &scope, const string &url, http::Request request) {
	try {
		auto address = http::ParseUrl(url);
		request.origin = std::move(address.origin);
		request.target = std::move(address.target);
	} catch (std::invalid_argument &e) {
		http::Attempt none;
		none.failure = http::Failure::CONNECT;
		none.error = e.what();
		return none;
	}
	Patience patience;
	patience.connect = std::chrono::seconds(1);
	patience.silence = std::chrono::seconds(10);
	return Send(scope, std::move(request), nullptr, 1, Urgency::QUERY, patience);
}

} // namespace sharepoint
} // namespace duckdb
