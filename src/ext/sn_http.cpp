#include "sn_http.hpp"
#include "sn_oauth.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/printer.hpp"
#include "duckdb/main/client_context_state.hpp"

#include "duckdb_compat.hpp"
#include "sn_proxy.hpp"
#include "sn_result.hpp"
#include "sn_url.hpp"
#include "sn_version.hpp"

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "httplib.hpp"

#include "yyjson.hpp"

#include <openssl/sha.h>
#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <pthread.h>
#include <sys/socket.h>
#endif

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <unordered_set>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

namespace {

struct CachedToken {
	string access_token;
	std::chrono::steady_clock::time_point expires;
};

std::mutex token_mutex;
std::unordered_map<string, CachedToken> token_cache;
std::unordered_set<string> token_requests; // credentials a token is being fetched for
std::unordered_map<string, string> refresh_state; // login identity -> the live refresh token (authorization code)
std::unordered_map<string, std::unordered_set<string>> spent; // refresh tokens sent once, per login identity: never again
std::unordered_set<string> needs_login; // login identities whose last refresh answer was lost

//! A refresh token that rotated during a query: written into its secret when the statement ends, never from a scan thread.
struct Rotation {
	weak_ptr<DatabaseInstance> db;
	string secret_name, login_id, refresh_token;
};
std::vector<Rotation> rotations; // under token_mutex

string SqlText(const string &name) {
	string out = "'";
	for (char c : name) {
		out += c == '\'' ? string("''") : string(1, c);
	}
	return out + "'";
}

string LoginAdvice(const string &secret_name) {
	return "CALL servicenow_login(" + SqlText(secret_name) + ")";
}

struct PersistRotations : public ClientContextState {
	void QueryEnd(ClientContext &context) override {
		vector<Rotation> mine;
		{
			std::lock_guard<std::mutex> guard(token_mutex);
			for (auto it = rotations.begin(); it != rotations.end();) {
				auto db = it->db.lock();
				if (!db) { // its database is gone
					it = rotations.erase(it);
				} else if (db.get() == context.db.get()) {
					// only the newest rotation of a login counts
					mine.erase(std::remove_if(mine.begin(), mine.end(),
					                          [&](const Rotation &r) {
						                          return r.secret_name == it->secret_name && r.login_id == it->login_id;
					                          }),
					           mine.end());
					mine.push_back(*it);
					it = rotations.erase(it);
				} else {
					++it;
				}
			}
		}
		static std::mutex persisting; // one write-back at a time, in order
		std::lock_guard<std::mutex> one(persisting);
		for (auto &r : mine) {
			try {
				PersistLogin(context, r.secret_name, r.refresh_token, r.login_id, true);
			} catch (std::exception &e) {
				// never fails the query: this process keeps the new token; another process may need a new login
				Printer::Print("servicenow: could not store the new refresh token in secret '" + r.secret_name + "' (" +
				               ErrorData(e).RawMessage() + "); this process keeps using it");
			}
		}
	}
};

//! The login identity a token belongs to (docs/design/logins.md): two users of one OAuth app never share one.
string TokenKey(const Credentials &c) {
	IdentityInput in;
	in.provider = c.kind == AuthKind::OAUTH_JWT_BEARER           ? "jwt_bearer"
	              : c.kind == AuthKind::OAUTH_AUTHORIZATION_CODE ? "authorization_code"
	                                                              : "client_credentials";
	in.instance = c.instance;
	in.client_id = c.client_id;
	in.client_secret = c.client_secret;
	in.scope = c.oauth_scope;
	in.login_id = c.login_id;
	in.jwt_subject = c.jwt_subject;
	in.jwt_key_id = c.jwt_key_id;
	in.private_key_sha256 = c.private_key_sha256;
	in.client_cert_sha256 = c.client_cert_sha256;
	return TokenIdentity(in);
}

//! At most this many identities keep a token; expired ones go first. Called under token_mutex.
void Evict() {
	constexpr size_t kMaxIdentities = 256;
	const auto now = std::chrono::steady_clock::now();
	for (auto it = token_cache.begin(); it != token_cache.end();) {
		it = it->second.expires <= now && !token_requests.count(it->first) ? token_cache.erase(it) : std::next(it);
	}
	while (token_cache.size() > kMaxIdentities) {
		auto oldest = token_cache.begin();
		for (auto it = token_cache.begin(); it != token_cache.end(); ++it) {
			if (it->second.expires < oldest->second.expires) {
				oldest = it;
			}
		}
		token_cache.erase(oldest);
	}
	// the refresh state of a login is also in its secret: a dropped entry is read from there again
	while (refresh_state.size() > kMaxIdentities) {
		refresh_state.erase(refresh_state.begin());
	}
	if (spent.size() > kMaxIdentities) {
		spent.clear();
	}
}

string EnvOr(const char *name) {
	auto v = std::getenv(name);
	return v ? string(v) : string();
}

//! Holds SIGPIPE back in this thread. OpenSSL writes without MSG_NOSIGNAL, so a connection that broke raises it, and that
//! ends every program that does not ignore it: the DuckDB CLI, for one. A signal that was already waiting stays.
//! macOS sends it to the whole process, whatever this thread blocks: there MakeClient tells the sockets to raise none.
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

//! httplib ends a TLS session politely: it writes, and waits for the other side up to the read time-out. Whoever discards a
//! connection must not wait for a peer that is gone: with the read side shut, there is nothing to wait for.
struct CloseConnection {
	void operator()(duckdb_httplib_openssl::Client *client) const {
		HoldSigpipe hold;
		if (client->is_socket_open()) {
#ifdef _WIN32
			::shutdown(client->socket(), SD_RECEIVE);
#else
			::shutdown(client->socket(), SHUT_RD);
#endif
		}
		delete client;
	}
};
using ClientPtr = std::unique_ptr<duckdb_httplib_openssl::Client, CloseConnection>;

ClientPtr MakeClient(const InstanceUrl &instance, const string &ca_file,
                     const string &client_cert = string(), const string &client_key = string()) {
	// mTLS: the certificate on every connection (checked at CREATE SECRET, and read through DuckDB's file system before)
	ClientPtr client(client_cert.empty() || !instance.secure
	                     ? new duckdb_httplib_openssl::Client(instance.base.c_str())
	                     : new duckdb_httplib_openssl::Client(instance.base, client_cert, client_key));
	client->set_follow_location(false);
	client->set_keep_alive(true);
#ifdef SO_NOSIGPIPE
	client->set_socket_options([](socket_t sock) {
		int on = 1;
		::setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
	});
#endif
	if (instance.secure) {
		auto ca = ca_file.empty() ? EnvOr("SSL_CERT_FILE") : ca_file;
		if (!ca.empty()) {
			client->set_ca_cert_path(ca.c_str());
		}
		auto proxy = EnvOr("HTTPS_PROXY");
		if (proxy.empty()) {
			proxy = EnvOr("https_proxy");
		}
		if (!proxy.empty() && !NoProxyMatches(EnvOr("NO_PROXY") + "," + EnvOr("no_proxy"), instance.host, instance.port)) {
			ProxyConfig p;
			try {
				p = ParseProxy(proxy);
			} catch (std::invalid_argument &e) {
				throw InvalidInputException(string(e.what()));
			}
			client->set_proxy(p.host, p.port);
			if (!p.user.empty()) {
				client->set_proxy_basic_auth(p.user, p.password);
			}
		}
	}
	return client;
}

//! Open connections, process-wide. A connection belongs to one set of credentials and one way of reaching the
//! instance, and to one thread while it is lent out. No cookies are kept: an instance processes requests of one
//! session one after the other.
class ConnectionPool {
public:
	using Clock = std::chrono::steady_clock;
	struct Lease {
		ClientPtr client;
		Clock::time_point opened;
	};

	static ConnectionPool &Get() {
		// Never destroyed: OpenSSL may be gone before static destructors run. A forked child gets its own, because it
		// must neither use the parent's connections nor wait for a lock another thread held at that moment.
		static std::atomic<ConnectionPool *> pool {nullptr};
		static std::once_flag once;
		std::call_once(once, [] {
			pool = new ConnectionPool();
#ifndef _WIN32
			pthread_atfork(nullptr, nullptr, [] { pool = new ConnectionPool(); });
#endif
		});
		return *pool.load();
	}

	//! One governor per instance, kept for good: a pause it asked for outlives the query that ran into it.
	shared_ptr<SharedGovernor> GovernorOf(const string &base) {
		std::lock_guard<std::mutex> guard(lock);
		auto &slot = governors[base];
		if (!slot) {
			slot = make_shared_ptr<SharedGovernor>();
		}
		return slot;
	}

	Lease Take(const string &key) {
		vector<Lease> expired; // closed after the lock is released
		Lease found;
		{
			std::lock_guard<std::mutex> guard(lock);
			expired = DropIdle();
			auto it = idle.find(key);
			if (it != idle.end() && !it->second.empty()) {
				found = std::move(it->second.back().lease);
				it->second.pop_back();
				count--;
			}
		}
		return found;
	}

	void Return(const string &key, Lease lease) {
		vector<Lease> expired;
		{
			std::lock_guard<std::mutex> guard(lock);
			expired = DropIdle();
			if (count < kMaxIdle && Clock::now() - lease.opened < kLifetime) {
				idle[key].push_back({std::move(lease), Clock::now()});
				count++;
			}
		}
	}

private:
	static constexpr size_t kMaxIdle = 64;
	static constexpr std::chrono::minutes kLifetime {5}; // a changed trust store or address is noticed then

	struct Entry {
		Lease lease;
		Clock::time_point since;
	};

	ConnectionPool() {
		auto ms = EnvOr("SERVICENOW_POOL_IDLE_MS"); // for tests
		idle_time = std::chrono::milliseconds(ms.empty() ? 30000 : std::atoi(ms.c_str()));
	}

	//! Network calls happen outside the lock, so the caller discards what this returns.
	vector<Lease> DropIdle() {
		vector<Lease> out;
		const auto oldest = Clock::now() - idle_time;
		for (auto it = idle.begin(); it != idle.end();) {
			auto &list = it->second;
			for (size_t i = 0; i < list.size();) {
				if (list[i].since < oldest) {
					out.push_back(std::move(list[i].lease));
					list.erase(list.begin() + static_cast<std::ptrdiff_t>(i));
					count--;
				} else {
					i++;
				}
			}
			it = list.empty() ? idle.erase(it) : std::next(it);
		}
		return out;
	}

	std::mutex lock;
	std::unordered_map<string, vector<Entry>> idle;
	std::unordered_map<string, shared_ptr<SharedGovernor>> governors;
	size_t count = 0;
	std::chrono::milliseconds idle_time;
};

constexpr std::chrono::minutes ConnectionPool::kLifetime;

//! Everything that decides who is talking to what, and how it is checked. Hashed: the pool outlives secrets.
string PoolKey(const InstanceUrl &instance, const Credentials &c, const string &ca_file) {
	string text;
	for (auto &part : {instance.base, c.username, c.password, c.client_id, c.client_secret, c.oauth_scope, ca_file,
	                   c.client_cert_path, c.client_key_path, c.client_cert_sha256,
	                   EnvOr("SSL_CERT_FILE"), EnvOr("SSL_CERT_DIR"), EnvOr("HTTPS_PROXY"), EnvOr("https_proxy"),
	                   EnvOr("NO_PROXY"), EnvOr("no_proxy")}) {
		text += std::to_string(part.size()) + ":" + part;
	}
	unsigned char digest[32];
	SHA256(reinterpret_cast<const unsigned char *>(text.data()), text.size(), digest);
	return string(reinterpret_cast<const char *>(digest), sizeof(digest));
}

HttpResponse Convert(duckdb_httplib_openssl::Result &res) {
	HttpResponse r;
	r.status = res->status;
	r.body = std::move(res->body);
	for (auto &h : res->headers) {
		auto name = h.first;
		for (auto &ch : name) {
			ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
		}
		auto &slot = r.headers[name]; // a repeated header (Link) is one comma-separated list
		slot += (slot.empty() ? "" : ",") + h.second;
	}
	return r;
}

string PathOnlyTarget(const string &target) {
	auto q = target.find('?');
	return q == string::npos ? target : target.substr(0, q);
}

//! One request. A transport failure leaves `status` 0 and its text in `error`.
//! A read that fails after this long was not just unlucky: the page takes too long.
constexpr std::chrono::seconds kSlowFailure {10};

//! Why there is no answer.
struct Failure {
	string error; // empty: there is one
	bool tls = false;
	bool connect = false;  // nothing was sent
	bool too_long = false; // more than MaxPageBytes()
};

//! DuckDB's httplib has a limit of its own on one version and none on the other; a page beyond it is better read in parts.
size_t MaxPageBytes() {
	static const size_t bytes = [] {
		auto text = EnvOr("SERVICENOW_MAX_PAGE_BYTES"); // for tests
		return text.empty() ? size_t(64) << 20 : static_cast<size_t>(std::atoll(text.c_str()));
	}();
	return bytes;
}

HttpResponse Do(duckdb_httplib_openssl::Client &client, const string &method, const string &target,
                const string &body, const string &content_type, const duckdb_httplib_openssl::Headers &headers,
                size_t max_bytes, Failure &failure) {
	HoldSigpipe hold;
	string received;
	duckdb_httplib_openssl::Result res = [&]() {
		if (method == "GET") {
			return client.Get(target, headers, [&](const char *data, size_t n) {
				if (received.size() + n > max_bytes) {
					failure.too_long = true;
					return false;
				}
				received.append(data, n);
				return true;
			});
		} else if (method == "POST") {
			return client.Post(target, headers, body, content_type);
		} else if (method == "PATCH") {
			return client.Patch(target, headers, body, content_type);
		} else if (method == "PUT") {
			return client.Put(target, headers, body, content_type);
		} else if (method == "DELETE") {
			return client.Delete(target, headers);
		}
		throw InvalidInputException("servicenow: unsupported HTTP method " + method);
	}();
	if (!res) {
		using E = duckdb_httplib_openssl::Error;
		auto e = res.error();
		failure.error = failure.too_long ? "the answer is longer than " + std::to_string(max_bytes) + " bytes"
		                                 : duckdb_httplib_openssl::to_string(e);
		failure.tls = e == E::SSLConnection || e == E::SSLLoadingCerts || e == E::SSLServerVerification ||
		              e == E::SSLServerHostnameVerification;
		failure.connect = failure.tls || e == E::Connection || e == E::ConnectionTimeout;
		return HttpResponse();
	}
	auto r = Convert(res);
	if (method == "GET") {
		r.body = std::move(received);
	}
	return r;
}

//! Runs `request` on a thread of its own, so that a user or a failed stream does not wait for an instance that says
//! nothing. httplib allows stop() from another thread; while it connects, stop() waits for that.
void RunAbortable(duckdb_httplib_openssl::Client &client, const std::function<bool()> &cancelled,
                  const std::function<void()> &request) {
	std::mutex lock;
	std::condition_variable finished;
	bool done = false;
	std::exception_ptr failure;
	std::thread worker([&] {
		try {
			request();
		} catch (...) {
			failure = std::current_exception();
		}
		std::lock_guard<std::mutex> guard(lock);
		done = true;
		finished.notify_one();
	});
	{
		std::unique_lock<std::mutex> guard(lock);
		while (!finished.wait_for(guard, std::chrono::milliseconds(50), [&] { return done; })) {
			if (cancelled()) {
				guard.unlock();
				HoldSigpipe hold;
				client.stop(); // again if it came before the request had started
				guard.lock();
			}
		}
	}
	worker.join();
	if (failure) {
		std::rethrow_exception(failure);
	}
}

int64_t NowMs() {
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

//! Gives a permit back, at the latest when the attempt ends with an exception.
class PermitGuard {
public:
	PermitGuard(SharedGovernor &shared_p, const Governor::Permit &permit_p) : shared(shared_p), permit(permit_p) {
	}
	~PermitGuard() {
		Release(Governor::Outcome::OTHER);
	}
	void Release(Governor::Outcome outcome, int64_t retry_after_ms = -1) {
		if (!held) {
			return;
		}
		held = false;
		std::lock_guard<std::mutex> guard(shared.lock);
		shared.governor.Release(permit, outcome, NowMs(), retry_after_ms);
	}

private:
	SharedGovernor &shared;
	Governor::Permit permit;
	bool held = true;
};

[[noreturn]] void ThrowTransport(const string &method, const string &target, const string &error, bool tls_error,
                                 int attempts, bool https_read = false, bool nothing_sent = false) {
	string text = "ServiceNow request " + method + " " + PathOnlyTarget(target) + " failed" +
	              (attempts > 1 ? " after " + std::to_string(attempts) + " attempts" : string()) + ": " + error + ". ";
	if (tls_error) {
		throw TransportException(text + "If the instance or a proxy uses a private CA, name its certificate file in "
		                                "servicenow_ca_cert_file. If the instance requires a client certificate (mTLS), give the "
		                                "secret CLIENT_CERT_PATH and CLIENT_KEY_PATH, and check that the instance trusts that certificate",
		                         true);
	}
	// TLS 1.3 refuses a missing client certificate only after the handshake, which looks like a connection that broke
	throw TransportException(text + "Check that the instance is up and reachable from this machine; behind a proxy, set HTTPS_PROXY before starting DuckDB" +
	                             (method == "GET" ? "; servicenow_max_retries sets how often a read is retried" : "") +
	                             (https_read ? ". If the instance requires a client certificate (mTLS), give the secret "
	                                           "CLIENT_CERT_PATH and CLIENT_KEY_PATH"
	                                         : ""),
	                         nothing_sent);
}

void RequireExternalAccess(ClientContext &context) {
	Value v;
	if (duckdb_compat::TryGetContextSetting(context, "enable_external_access", v) && !v.IsNull() && !BooleanValue::Get(v)) {
		throw PermissionException("ServiceNow cannot be reached: enable_external_access is false in this session");
	}
}

string PathOnly(const string &target) {
	auto q = target.find('?');
	return q == string::npos ? target : target.substr(0, q);
}

} // namespace

string SnClient::UserAgent() {
	return "duckdb-servicenow/" + ServiceNowVersion();
}

SnClient::SnClient(ClientContext &context_p, Credentials creds_p)
    : context(context_p), creds(std::move(creds_p)), instance(ResolveInstance(context_p, creds)), max_retries(5) {
	RequireExternalAccess(context);
	governor = ConnectionPool::Get().GovernorOf(instance.base);
	Value v;
	if (duckdb_compat::TryGetContextSetting(context, "servicenow_max_retries", v) && !v.IsNull()) {
		max_retries = IntegerValue::Get(v);
	}
	if (duckdb_compat::TryGetContextSetting(context, "servicenow_ca_cert_file", v) && !v.IsNull()) {
		ca_file = v.ToString();
	}
}

void SnClient::CheckInterrupt() {
	if (stop && *stop) {
		throw StreamStopped();
	}
	if (context.IsInterrupted()) {
		throw InterruptException();
	}
}

Governor::Permit SnClient::Acquire(const string &method, const string &target, bool login) {
	while (true) {
		CheckInterrupt();
		int64_t wait = 0;
		{
			std::lock_guard<std::mutex> guard(governor->lock);
			if (governor->governor.TryAcquire(NowMs(), last_permit, wait, login || stop == nullptr)) {
				return last_permit;
			}
		}
		if (deadline != std::chrono::steady_clock::time_point() &&
		    std::chrono::steady_clock::now() + std::chrono::milliseconds(wait) > deadline) {
			ThrowTransport(method, target, "the instance asked for a pause, and there is no time to wait for its end", false, 1);
		}
		Sleep(static_cast<long>(wait));
	}
}

void SnClient::ReportSlow() {
	std::lock_guard<std::mutex> guard(governor->lock);
	governor->governor.Slow(last_permit, NowMs());
}

void SnClient::Sleep(long ms) {
	auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
	while (std::chrono::steady_clock::now() < until) {
		CheckInterrupt();
		std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(
		    std::chrono::milliseconds(50), until - std::chrono::steady_clock::now()));
	}
}

HttpResponse SnClient::Exchange(const string &method, const string &target, const string &body,
                                const string &content_type, const string &authorization, Repeat repeat,
                                const string &accept, size_t max_bytes) {
	const auto key = PoolKey(instance, creds, ca_file);
	// what may be sent twice: reads, and what the caller says is safe (the client credentials grant). Anything else gets a
	// connection of its own: an authorization code, a refresh token or a JWT id works once.
	const bool repeatable = repeat == Repeat::SAFE || (repeat == Repeat::BY_METHOD && method == "GET");
	const bool login = target == "/oauth_token.do";
	const bool page = report_heavy && method == "GET";
	const bool hurried = deadline != std::chrono::steady_clock::time_point();
	auto limit = [&](duckdb_httplib_openssl::Client &c) { // a pooled connection carries the last user's limits
		std::chrono::milliseconds left(300000);
		if (hurried) {
			left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
			if (left.count() <= 0) {
				ThrowTransport(method, target, "no answer in time", false, 1, false, true);
			}
		}
		c.set_connection_timeout(std::min<std::chrono::milliseconds>(left, std::chrono::seconds(30)));
		c.set_read_timeout(left);
		c.set_max_timeout(hurried ? left : std::chrono::milliseconds(0));
	};
	auto lease = repeatable ? ConnectionPool::Get().Take(key) : ConnectionPool::Lease();
	bool reused = lease.client != nullptr;
	auto open = [&]() {
		lease.client.reset();
		if (!creds.client_cert_path.empty()) { // DuckDB's file access rules apply to the certificate and its key
			ReadCredentialFile(context, "CLIENT_CERT_PATH", creds.client_cert_path);
			ReadCredentialFile(context, "CLIENT_KEY_PATH", creds.client_key_path);
		}
		lease.client = MakeClient(instance, ca_file, creds.client_cert_path, creds.client_key_path);
		lease.opened = std::chrono::steady_clock::now();
		reused = false;
	};
	if (!reused) {
		open();
	}
	duckdb_httplib_openssl::Headers headers = {
	    {"Accept", accept}, {"User-Agent", UserAgent()}, {"X-UserAgent", UserAgent()}};
	if (!authorization.empty()) {
		headers.emplace("Authorization", authorization);
	}
	for (int attempt = 0;; attempt++) {
		CheckInterrupt();
		Failure failure;
		const auto permit = Acquire(method, target, login);
		PermitGuard held(*governor, permit);
		limit(*lease.client); // after the wait for the permit
		const auto sent = std::chrono::steady_clock::now();
		HttpResponse r;
		auto request = [&] {
			r = Do(*lease.client, method, target, body, content_type, headers,
			       max_bytes ? max_bytes : page ? MaxPageBytes() : size_t(1) << 30, failure);
		};
		if (repeatable) {
			RunAbortable(*lease.client, [&] { return context.IsInterrupted() || (stop && *stop); }, request);
		} else {
			request(); // a write that may have arrived is worth its answer
		}
		const auto took = std::chrono::steady_clock::now() - sent;
		if (failure.error.empty() && (r.status == 429 || r.status == 503)) {
			auto after = r.Header("retry-after");
			held.Release(Governor::Outcome::THROTTLED, after.empty() ? -1 : RetryDelayMs(after, 0));
		} else {
			held.Release(failure.error.empty() && r.status < 500 ? Governor::Outcome::SUCCESS : Governor::Outcome::OTHER);
		}
		if (!failure.error.empty()) {
			try {
				if (repeatable) {
					CheckInterrupt(); // we may have ended it ourselves; a write is never ended by us, and its loss is what matters
				}
			} catch (...) {
				lease.client.reset();
				throw;
			}
			if (failure.too_long) {
				lease.client.reset();
				auto text = "ServiceNow request " + method + " " + PathOnlyTarget(target) + " stopped: " + failure.error;
				if (page) {
					throw PageTooHeavy {text, PageTooHeavy::BYTES};
				}
				if (max_bytes) {
					throw ResponseTooLong(text);
				}
				throw IOException(text);
			}
			if (reused && !failure.tls && took < std::chrono::seconds(1)) {
				// the instance had closed the idle connection: not a failed attempt. A time-out is one.
				open();
				attempt--;
				continue;
			}
			if (page && !failure.connect && took > kSlowFailure) {
				lease.client.reset();
				throw PageTooHeavy {"ServiceNow request " + method + " " + PathOnlyTarget(target) + " failed: " + failure.error,
				                    PageTooHeavy::TIMEOUT};
			}
			// a read can be repeated; whether a write arrived is unknown
			if (!repeatable || failure.tls || attempt >= max_retries) {
				lease.client.reset();
				ThrowTransport(method, target, failure.error, failure.tls, attempt + 1, instance.secure && !failure.connect,
				               failure.connect);
			}
			Sleep(RetryDelayMs("", attempt));
			open();
			continue;
		}
		attempts = attempt + 1;
		last_ms = std::chrono::duration<double, std::milli>(took).count();
		auto kind = ParseError(r.status, "").kind;
		// a gateway gave up on the page: at once if it waited for long, otherwise when it does so again
		if (page && r.status == 504 && (took > kSlowFailure || attempt > 0)) {
			ConnectionPool::Get().Return(key, std::move(lease));
			throw PageTooHeavy {FormatError(ParseError(r.status, Redact(r.body)), method, PathOnlyTarget(target)),
			                    PageTooHeavy::TIMEOUT};
		}
		// 429: refused before anything happened. After the others a write may have been applied. A single-use request
		// (a code, a refresh token, a JWT) is never repeated here: its caller decides.
		if (((r.status == 429 && repeat != Repeat::NEVER) || (repeatable && (r.status == 502 || r.status == 503 || r.status == 504))) &&
		    IsRetryable(kind) && attempt < max_retries) {
			Sleep(RetryDelayMs(r.Header("retry-after"), attempt));
			continue;
		}
		if (repeatable) {
			ConnectionPool::Get().Return(key, std::move(lease));
		} else {
			lease.client.reset();
		}
		return r;
	}
}

string SnClient::Redact(const string &text) const {
	std::vector<std::string> secrets = {
	    creds.password, creds.client_secret, UrlEncode(creds.password), UrlEncode(creds.client_secret), last_token,
	    JsonEscaped(creds.password), JsonEscaped(creds.client_secret),
	    duckdb_httplib_openssl::detail::base64_encode(creds.username + ":" + creds.password)};
	return LiveSecrets().Redact(RedactSecrets(text, secrets));
}

string SnClient::Advice(int status) const {
	const string tried = attempts > 1 ? " after " + std::to_string(attempts) + " attempts" : string();
	switch (status) {
	case 401:
		if (creds.kind != AuthKind::BASIC) {
			return ". " + instance.base + " rejected the login of secret '" + creds.secret_name +
			       "'. Check its CLIENT_ID and CLIENT_SECRET";
		}
		return ". " + instance.base + " rejected the login of secret '" + creds.secret_name +
		       "'. Check its USERNAME and PASSWORD. If they are right, the user may lack the role snc_basic_auth_api_access, "
		       "which recent releases require for password logins: ask the instance's administrator";
	case 403:
		return ". The user of secret '" + creds.secret_name + "' may not read this on " + instance.base +
		       ". Ask the administrator for read access to the table and, on recent releases, for the role "
		       "snc_platform_rest_api_access";
	case 429:
		return ". The instance still limits this user's requests" + tried +
		       ". Run the load later, lower servicenow_max_streams, or ask the administrator about the rate limit";
	case 502:
	case 503:
	case 504:
		return ". The instance or a proxy in front of it was not available" + tried +
		       ". Try again later; servicenow_max_retries sets how often a read is repeated";
	default:
		return "";
	}
}

SnClient::Token SnClient::FetchToken(const Credentials &live) {
	const string form_type = "application/x-www-form-urlencoded";
	QueryParams form;
	if (live.kind == AuthKind::OAUTH_AUTHORIZATION_CODE) {
		const auto key = TokenKey(live);
		const auto advice = LoginAdvice(live.secret_name);
		LiveSecrets().Add(live.client_secret);
		auto stored = [&]() { // the token in the secret, if it belongs to this login and was never sent
			auto again = ResolveCredentials(context, live.secret_name);
			std::lock_guard<std::mutex> guard(token_mutex);
			auto &used = spent[key];
			return again.login_id == live.login_id && !again.refresh_token.empty() && !used.count(again.refresh_token)
			           ? again.refresh_token
			           : string();
		};
		string refresh;
		{
			std::lock_guard<std::mutex> guard(token_mutex);
			auto it = refresh_state.find(key);
			refresh = it != refresh_state.end() ? it->second : live.refresh_token;
			if (needs_login.count(key) || spent[key].count(refresh)) {
				refresh.clear();
			}
		}
		if (refresh.empty()) { // the last answer was lost: only a newer stored token that was never sent helps
			refresh = stored();
			if (refresh.empty()) {
				throw IOException("servicenow: secret " + SqlText(live.secret_name) +
				                  " needs a new login: its last refresh token may be used up: " + advice);
			}
		}
		auto spend = [&](const string &token) {
			std::lock_guard<std::mutex> guard(token_mutex);
			auto &used = spent[key];
			if (used.size() > 64) {
				used.clear();
			}
			used.insert(token);
		};
		for (int attempt = 0;; attempt++) {
			LiveSecrets().Add(refresh);
			form = {{"grant_type", "refresh_token"}, {"client_id", live.client_id}};
			if (!live.client_secret.empty()) {
				form.emplace_back("client_secret", live.client_secret);
			}
			form.emplace_back("refresh_token", refresh);
			HttpResponse r;
			try {
				// never resent by Exchange: the instance may already have rotated it, and the old one would be dead
				r = Exchange("POST", "/oauth_token.do", QueryString(form), form_type, "", Repeat::NEVER);
			} catch (TransportException &e) {
				if (e.nothing_sent && attempt < max_retries) {
					Sleep(500L << std::min(attempt, 5));
					continue;
				}
				if (e.nothing_sent) {
					throw;
				}
				spend(refresh);
				{
					std::lock_guard<std::mutex> guard(token_mutex);
					needs_login.insert(key);
				}
				throw IOException("servicenow: the answer to the refresh of secret " + SqlText(live.secret_name) +
				                  " was lost, so its refresh token may be used up: " + advice);
			}
			if (r.status >= 200 && r.status < 300) {
				auto a = ParseTokenAnswer(r.body);
				if (a.access_token.empty()) {
					throw IOException("ServiceNow's answer to the refresh of secret " + SqlText(live.secret_name) + " has no access_token");
				}
				const auto next = a.refresh_token.empty() ? refresh : a.refresh_token; // none: the old one stays
				LiveSecrets().Add(next);
				if (next != refresh) {
					spend(refresh);
					std::lock_guard<std::mutex> guard(token_mutex);
					refresh_state[key] = next;
					rotations.push_back({weak_ptr<DatabaseInstance>(context.db), live.secret_name, live.login_id, next});
					WatchRotations(context); // in time for the next statement if not already watched
				}
				return {a.access_token, next, a.expires_in};
			}
			if (r.status == 429 && attempt < max_retries) { // refused before it ran: the same token again
				Sleep(RetryDelayMs(r.Header("retry-after"), attempt));
				continue;
			}
			const auto code = OAuthErrorCode(r.body);
			if (code.empty()) { // not an OAuth answer: the instance failed, the login is fine
				throw IOException("servicenow: ServiceNow answered " + std::to_string(r.status) + " to the refresh of secret " +
				                  SqlText(live.secret_name) + "; try again later" +
				                  (r.status == 429 ? " (the instance still limits requests)" : string()));
			}
			if (code == "invalid_grant") {
				spend(refresh);
				auto other = attempt == 0 ? stored() : string();
				if (!other.empty() && other != refresh) { // another process rotated it and stored the new one
					refresh = other;
					continue;
				}
			}
			throw IOException("servicenow: the login of secret " + SqlText(live.secret_name) + " expired or was revoked (" +
			                  LiveSecrets().Redact(DescribeOAuthError(r.body)) + "): " + advice);
		}
	}
	if (creds.kind == AuthKind::OAUTH_JWT_BEARER) {
		const auto pem = ReadCredentialFile(context, "PRIVATE_KEY_PATH", creds.private_key_path);
		for (int attempt = 0;; attempt++) {
			JwtRequest req;
			req.client_id = creds.client_id;
			req.subject = creds.jwt_subject;
			req.key_id = creds.jwt_key_id;
			string assertion;
			try {
				assertion = MakeAssertion(req, pem);
			} catch (std::exception &e) {
				throw InvalidInputException("servicenow: PRIVATE_KEY_PATH '" + creds.private_key_path + "': " + e.what());
			}
			LiveSecrets().Add(assertion);
			form = {{"grant_type", "urn:ietf:params:oauth:grant-type:jwt-bearer"}, {"client_id", creds.client_id}};
			if (!creds.client_secret.empty()) {
				form.emplace_back("client_secret", creds.client_secret);
			}
			form.emplace_back("assertion", assertion);
			// never resent: a JWT id works once. A busy instance gets a new assertion.
			auto r = Exchange("POST", "/oauth_token.do", QueryString(form), form_type, "", Repeat::NEVER);
			if ((r.status == 429 || r.status == 502 || r.status == 503 || r.status == 504) && attempt < max_retries) {
				Sleep(500L << std::min(attempt, 5));
				continue;
			}
			if (r.status < 200 || r.status >= 300) {
				throw IOException("ServiceNow refused the JWT of secret '" + creds.secret_name + "' (" + DescribeOAuthError(r.body) +
				                  "). Check that JWT_KEY_ID names the certificate of PRIVATE_KEY_PATH in the instance's JWT "
				                  "verifier map, and that JWT_SUBJECT is a user's user_name");
			}
			auto a = ParseTokenAnswer(r.body);
			if (a.access_token.empty()) {
				throw IOException("ServiceNow's answer to the JWT of secret '" + creds.secret_name + "' has no access_token");
			}
			return {a.access_token, string(), a.expires_in};
		}
	}
	form = {{"grant_type", "client_credentials"}, {"client_id", live.client_id}, {"client_secret", live.client_secret}};
	if (!live.oauth_scope.empty()) {
		form.emplace_back("scope", live.oauth_scope);
	}
	auto r = Exchange("POST", "/oauth_token.do", QueryString(form), form_type, "", Repeat::SAFE);
	if (r.status < 200 || r.status >= 300) {
		throw IOException(FormatError(ParseError(r.status, Redact(r.body)), "POST", "/oauth_token.do") + Advice(r.status));
	}
	auto a = ParseTokenAnswer(r.body);
	if (a.access_token.empty()) {
		throw IOException("ServiceNow token response from " + instance.base + "/oauth_token.do has no access_token. Check that "
		                  "CLIENT_ID belongs to an OAuth client on this instance that allows the client credentials grant");
	}
	return {a.access_token, string(), a.expires_in};
}

SnClient::Token SnClient::ExchangeCode(const string &code, const string &code_verifier, const string &redirect_uri) {
	LiveSecrets().Add(code);
	LiveSecrets().Add(code_verifier);
	QueryParams form = {{"grant_type", "authorization_code"}, {"code", code}, {"redirect_uri", redirect_uri},
	                    {"client_id", creds.client_id}, {"code_verifier", code_verifier}};
	if (!creds.client_secret.empty()) {
		form.emplace_back("client_secret", creds.client_secret);
	}
	// an authorization code works once: never resent
	auto r = Exchange("POST", "/oauth_token.do", QueryString(form), "application/x-www-form-urlencoded", "", Repeat::NEVER);
	if (r.status < 200 || r.status >= 300) {
		throw IOException("servicenow_login: the instance refused the login of secret " + SqlText(creds.secret_name) + " (" +
		                  DescribeOAuthError(r.body) + ")");
	}
	auto a = ParseTokenAnswer(r.body);
	if (a.access_token.empty() || a.refresh_token.empty()) {
		throw IOException("servicenow_login: the instance's answer for secret " + SqlText(creds.secret_name) +
		                  " has no " + (a.access_token.empty() ? "access_token" : "refresh_token") +
		                  "; check that the OAuth application issues refresh tokens");
	}
	LiveSecrets().Add(a.access_token);
	LiveSecrets().Add(a.refresh_token);
	return {a.access_token, a.refresh_token, a.expires_in};
}

string SnClient::UserOf(const string &access_token) {
	try {
		auto r = Exchange("GET",
		                  "/api/now/table/sys_user?" + QueryString({{"sysparm_query", "sys_id=javascript:gs.getUserID()"},
		                                                            {"sysparm_fields", "user_name"},
		                                                            {"sysparm_limit", "1"}}),
		                  "", "", "Bearer " + access_token);
		if (r.status < 200 || r.status >= 300) {
			return string();
		}
		auto doc = yyjson_read(r.body.data(), r.body.size(), 0);
		string user;
		if (doc) {
			auto rows = yyjson_obj_get(yyjson_doc_get_root(doc), "result");
			auto first = rows && yyjson_is_arr(rows) ? yyjson_arr_get_first(rows) : nullptr;
			auto name = first ? yyjson_obj_get(first, "user_name") : nullptr;
			if (name && yyjson_is_str(name)) {
				user = yyjson_get_str(name);
			}
			yyjson_doc_free(doc);
		}
		return user;
	} catch (IOException &) {
		return string();
	}
}

void CheckSameLogin(const Credentials &attached, const Credentials &now) {
	if (now.kind != attached.kind || now.instance != attached.instance || now.client_id != attached.client_id ||
	    now.client_cert_sha256 != attached.client_cert_sha256) {
		throw InvalidInputException("servicenow: secret " + SqlText(attached.secret_name) +
		                            " changed since ATTACH (another instance, client, provider or client certificate); DETACH " +
		                            "and ATTACH it again");
	}
}

void WatchRotations(ClientContext &context) {
	context.registered_state->GetOrCreate<PersistRotations>("servicenow_persist_rotations");
}

void SeedLogin(const Credentials &creds, const string &access_token, const string &refresh_token, int64_t expires_in) {
	const auto key = TokenKey(creds); // the same identity a lookup computes, mTLS included
	std::lock_guard<std::mutex> guard(token_mutex);
	Evict();
	needs_login.erase(key);
	refresh_state[key] = refresh_token;
	token_cache[key] = {access_token,
	                    std::chrono::steady_clock::now() + std::chrono::seconds(expires_in > 120 ? expires_in - 60 : expires_in / 2)};
}

bool SnClient::LoginPending() const {
	return creds.kind == AuthKind::OAUTH_AUTHORIZATION_CODE && ResolveCredentials(context, creds.secret_name).login_id.empty();
}

string SnClient::AuthorizationHeader(bool force_refresh) {
	if (creds.kind == AuthKind::BASIC) {
		return "Basic " + duckdb_httplib_openssl::detail::base64_encode(creds.username + ":" + creds.password);
	}
	// the secret as it is now: a login may have happened after ATTACH copied the credentials
	const Credentials live = creds.kind == AuthKind::OAUTH_AUTHORIZATION_CODE ? ResolveCredentials(context, creds.secret_name) : creds;
	CheckSameLogin(creds, live);
	if (live.kind == AuthKind::OAUTH_AUTHORIZATION_CODE && live.login_id.empty()) {
		throw InvalidInputException("servicenow: secret " + SqlText(live.secret_name) + " has no login yet: " + LoginAdvice(live.secret_name));
	}
	auto key = TokenKey(live);
	const auto rejected = force_refresh ? last_token : string();
	while (true) { // one stream fetches a token, the others wait for it
		{
			std::lock_guard<std::mutex> guard(token_mutex);
			auto it = token_cache.find(key);
			if (it != token_cache.end() && it->second.access_token != rejected &&
			    it->second.expires > std::chrono::steady_clock::now()) {
				last_token = it->second.access_token;
				return "Bearer " + last_token;
			}
			if (token_requests.insert(key).second) {
				break;
			}
		}
		if (deadline != std::chrono::steady_clock::time_point() && std::chrono::steady_clock::now() > deadline) {
			ThrowTransport("POST", "/oauth_token.do", "no answer in time", false, 1);
		}
		Sleep(20);
	}
	struct Finished {
		string key;
		~Finished() {
			std::lock_guard<std::mutex> guard(token_mutex);
			token_requests.erase(key);
		}
	} finished {key};
	auto token = FetchToken(live);
	LiveSecrets().Add(token.access_token);
	last_token = token.access_token;
	const auto expires_in = token.expires_in;
	std::lock_guard<std::mutex> guard(token_mutex);
	Evict();
	// refresh a minute early so a token never expires mid-request
	token_cache[key] = {token.access_token,
	                    std::chrono::steady_clock::now() + std::chrono::seconds(expires_in > 120 ? expires_in - 60 : expires_in / 2)};
	return "Bearer " + token.access_token;
}

HttpResponse SnClient::SendRaw(const string &method, const string &path, const QueryParams &query, const string &body,
                               const string &content_type) {
	auto target = query.empty() ? path : path + "?" + QueryString(query);
	auto r = Exchange(method, target, body, content_type, AuthorizationHeader(false));
	// a refused token: again with a new one, unless the request may have done something
	if (r.status == 401 && creds.kind != AuthKind::BASIC && method == "GET") {
		r = Exchange(method, target, body, content_type, AuthorizationHeader(true));
	}
	return r;
}

HttpResponse SnClient::Send(const string &method, const string &path, const QueryParams &query,
                            const string &json_body) {
	auto r = SendRaw(method, path, query, json_body, "application/json");
	auto err = ParseError(r.status, r.status >= 200 && r.status < 300 ? "" : Redact(r.body));
	if (r.status == 403) {
		auto text = FormatError(err, method, PathOnly(path));
		throw ForbiddenException(text + Advice(r.status), text);
	}
	if (r.status < 200 || r.status >= 300) {
		throw IOException(FormatError(err, method, PathOnly(path)) + Advice(r.status));
	}
	// a 200 with an HTML body is a login or hibernation page, not data
	auto first = r.body.find_first_not_of(" \t\r\n");
	if (first != string::npos && r.body[first] == '<') {
		throw IOException(FormatError(ParseError(r.status, Redact(r.body)), method, PathOnly(path)) +
		                  ". Check that INSTANCE is the instance's own address, that the instance is not hibernating, and that no "
		                  "proxy or single sign-on page answers for it");
	}
	return r;
}

HttpResponse SnClient::Download(const string &path, size_t max_bytes) {
	auto r = Exchange("GET", path, "", "", AuthorizationHeader(false), Repeat::BY_METHOD, "*/*", max_bytes);
	if (r.status == 401 && creds.kind != AuthKind::BASIC) {
		r = Exchange("GET", path, "", "", AuthorizationHeader(true), Repeat::BY_METHOD, "*/*", max_bytes);
	}
	if (r.status >= 300 && r.status < 400) {
		throw IOException("ServiceNow answered GET " + PathOnly(path) + " with " + std::to_string(r.status) +
		                  ", a redirect to another address; it is not followed, so that the login goes to the instance only");
	}
	if (r.status < 200 || r.status >= 300) {
		auto err = ParseError(r.status, Redact(r.body));
		auto text = FormatError(err, "GET", PathOnly(path));
		if (r.status == 403) {
			throw ForbiddenException(text + Advice(r.status), text);
		}
		throw IOException(text + Advice(r.status));
	}
	return r; // 2xx: the file's bytes, untouched
}

HttpResponse SnClient::Get(const string &path, const QueryParams &query) {
	return Send("GET", path, query, "");
}

void ExplainForbiddenField(const ForbiddenException &e, const Credentials &creds, const string &table, const string &query) {
	if (!query.empty() && StringUtil::Contains(e.own_words, "present in the query")) {
		throw IOException(e.own_words + ". The user of secret '" + creds.secret_name + "' may not filter " + table + " by one of these fields: " +
		                  query + ". Ask the administrator for read access to the field, or leave the condition out");
	}
}

HttpResponse GetRows(SnClient &client, const string &path, const QueryParams &query_p, ResultDoc &doc, bool one_object) {
	// Paging ends on X-Total-Count or an empty page, never on the Link header. The instance builds that header from the
	// whole URL three times and refuses a long query with 400 "Pagination not supported" (measured: from about 2,350
	// bytes); DuckDB 1.5's HTTP client cannot read a header line over 8 KB either.
	auto query = query_p;
	bool asked = false;
	for (auto &kv : query) {
		asked = asked || kv.first == "sysparm_suppress_pagination_header";
	}
	if (!asked && StringUtil::StartsWith(path, "/api/now/table/")) { // the Table API; the Stats API has no such header
		query.emplace_back("sysparm_suppress_pagination_header", "true");
	}
	auto r = client.Get(path, query);
	string error;
	switch (doc.Parse(r.body, error, one_object)) {
	case ResultKind::OK:
		string().swap(r.body); // parsed: not two copies of a page
		return r;
	case ResultKind::ERROR_BODY: {
		auto text = "ServiceNow answered GET " + path + " with an error after it had started: " + client.Redact(error);
		if (client.ReportsHeavy()) {
			throw PageTooHeavy {text, PageTooHeavy::CANCELLED};
		}
		throw IOException(text);
	}
	default:
		throw IOException("ServiceNow: unexpected response to GET " + path + " (no JSON \"result\" array). Check that INSTANCE points to the "
		                  "instance itself and that no proxy changes the answer");
	}
}

HttpResponse PlainHttp(ClientContext &context, const InstanceUrl &instance, const string &method, const string &target,
                       const string &body) {
	RequireExternalAccess(context);
	auto client = MakeClient(instance, "");
	duckdb_httplib_openssl::Headers headers = {{"Accept", "application/json"},
	                                           {"User-Agent", SnClient::UserAgent()}};
	Failure failure;
	auto r = Do(*client, method, target, body, "application/json", headers, size_t(1) << 30, failure);
	if (!failure.error.empty()) {
		ThrowTransport(method, target, failure.error, failure.tls, 1);
	}
	return r;
}

} // namespace servicenow
} // namespace duckdb
