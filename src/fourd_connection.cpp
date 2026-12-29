//===----------------------------------------------------------------------===//
// fourd-duckdb: connections to a 4D SQL server
//
// This is the only file that uses internals of SQLlib_4D (fourd_int.h): see "Developing" in README.md.
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#include "fourd_client.hpp"
extern "C" {
#include "fourd_int.h"
}

#include "duckdb/common/exception.hpp"
#include "duckdb/common/printer.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/secret/secret.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <thread>

#ifndef _WIN32
#include <csignal>
#include <poll.h>
#endif

namespace duckdb {

using Clock = std::chrono::steady_clock;

//! How long 4D may take to finish an answer after the query was interrupted
static constexpr auto INTERRUPT_GRACE = std::chrono::milliseconds(500);
//! How long closing a statement or logging out may take
static constexpr auto GOODBYE_TIMEOUT = std::chrono::seconds(2);
//! Rows are fetched in smaller pages if a page would be larger than this
static constexpr idx_t PAGE_BYTES = 16 * 1024 * 1024;

//===--------------------------------------------------------------------===//
// Options
//===--------------------------------------------------------------------===//
const vector<string> &FourdOptions::Keys() {
	static const vector<string> keys {"host",         "port",      "user",        "password", "connect_timeout",
	                                  "read_timeout", "page_size", "image_types", "sslmode",  "ssl_ca",
	                                  "ssl_cert",     "ssl_key",   "ssl_hostname"};
	return keys;
}

static uint32_t ParseNumber(const string &key, const string &text, uint32_t min, uint32_t max) {
	uint64_t value = 0;
	bool valid = !text.empty() && text.size() <= 10;
	for (auto c : text) {
		valid = valid && c >= '0' && c <= '9';
		value = value * 10 + uint64_t(c - '0');
	}
	if (!valid || value < min || value > max) {
		throw InvalidInputException("4D connection: %s must be a number from %d to %d", key, min, max);
	}
	return uint32_t(value);
}

void FourdOptions::Set(const string &key, const string &value) {
	static constexpr uint32_t MAX_SECONDS = 2147483;
	if (value.find('\0') != string::npos) {
		throw InvalidInputException("4D connection: %s must not contain a zero byte", key);
	}
	if (key == "host") {
		host = value;
	} else if (key == "port") {
		port = uint16_t(ParseNumber(key, value, 1, 65535));
	} else if (key == "user") {
		user = value;
	} else if (key == "password") {
		password = value;
	} else if (key == "connect_timeout") {
		connect_timeout = ParseNumber(key, value, 1, MAX_SECONDS);
	} else if (key == "read_timeout") {
		read_timeout = ParseNumber(key, value, 0, MAX_SECONDS);
	} else if (key == "page_size") {
		page_size = ParseNumber(key, value, 1, 1000000);
	} else if (key == "image_types") {
		// this goes into a header line of the login
		if (value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 .-+/") !=
		    string::npos) {
			throw InvalidInputException("4D connection: image_types must be names separated by spaces, such as "
			                            "'png jpg'");
		}
		image_types = value;
	} else if (key == "sslmode") {
		static const case_insensitive_map_t<int> modes {
		    {"disabled", FOURD_TLS_DISABLED},       {"disable", FOURD_TLS_DISABLED},
		    {"preferred", FOURD_TLS_PREFERRED},     {"prefer", FOURD_TLS_PREFERRED},
		    {"required", FOURD_TLS_REQUIRED},       {"require", FOURD_TLS_REQUIRED},
		    {"verify_ca", FOURD_TLS_VERIFY_CA},     {"verify-ca", FOURD_TLS_VERIFY_CA},
		    {"verify_full", FOURD_TLS_VERIFY_FULL}, {"verify-full", FOURD_TLS_VERIFY_FULL}};
		auto entry = modes.find(value);
		if (entry == modes.end()) {
			throw InvalidInputException("4D connection: sslmode must be disabled, preferred, required, verify_ca or "
			                            "verify_full");
		}
		ssl_mode = entry->second;
	} else if (key == "ssl_ca") {
		ssl_ca = value;
	} else if (key == "ssl_cert") {
		ssl_cert = value;
	} else if (key == "ssl_key") {
		ssl_key = value;
	} else if (key == "ssl_hostname") {
		ssl_hostname = value;
	} else {
		throw InvalidInputException("4D connection: unknown key \"%s\"; expected one of %s", key,
		                            StringUtil::Join(Keys(), ", "));
	}
}

FourdOptions FourdOptions::Parse(const string &text, optional_ptr<const KeyValueSecret> secret) {
	FourdOptions result;
	if (secret) {
		for (auto &key : Keys()) {
			Value value;
			if (secret->TryGetValue(Identifier(key), value) && !value.IsNull()) {
				result.Set(key, value.ToString());
			}
		}
	}

	// Errors name the key at most: what looks like one may be the end of a password with a space in it.
	idx_t pos = 0;
	auto skip_space = [&]() {
		while (pos < text.size() && StringUtil::CharacterIsSpace(text[pos])) {
			pos++;
		}
	};
	while (true) {
		skip_space();
		if (pos >= text.size()) {
			break;
		}
		string key;
		while (pos < text.size() && text[pos] != '=' && !StringUtil::CharacterIsSpace(text[pos])) {
			key += StringUtil::CharacterToLower(text[pos++]);
		}
		skip_space();
		if (pos >= text.size() || text[pos] != '=') {
			throw InvalidInputException("4D connection: expected \"key=value key=value\", but one part has no \"=\". "
			                            "Put values with spaces in single quotes");
		}
		pos++;
		skip_space();
		string value;
		if (pos < text.size() && text[pos] == '\'') {
			pos++;
			bool closed = false;
			while (pos < text.size()) {
				auto c = text[pos++];
				if (c == '\'') {
					closed = true;
					break;
				}
				if (c == '\\' && pos < text.size()) {
					c = text[pos++];
				}
				value += c;
			}
			if (!closed) {
				throw InvalidInputException("4D connection: a quoted value is not closed");
			}
		} else {
			while (pos < text.size() && !StringUtil::CharacterIsSpace(text[pos])) {
				auto c = text[pos++];
				if (c == '\\' && pos < text.size()) {
					c = text[pos++];
				}
				value += c;
			}
		}
		auto &keys = Keys();
		if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
			throw InvalidInputException("4D connection: unknown key; expected one of %s", StringUtil::Join(keys, ", "));
		}
		result.Set(key, value);
	}
	if (result.host.empty()) {
		throw InvalidInputException("4D connection: host must not be empty");
	}
	if (result.ssl_key.empty()) {
		result.ssl_key = result.ssl_cert;
	}
	return result;
}

string FourdOptions::Display() const {
	return (host.find(':') == string::npos ? host : "[" + host + "]") + ":" + to_string(port);
}

//===--------------------------------------------------------------------===//
// Watchdog
//===--------------------------------------------------------------------===//
//! SQLlib_4D blocks in recv(). This thread shuts the socket down if the query is interrupted, or a deadline passes,
//! while it does.
class FourdWatchdog {
public:
	struct Request {
		SOCKET socket;
		optional_ptr<ClientContext> context;
		bool has_deadline = false;
		Clock::time_point deadline;
		bool interrupted = false;
		Clock::time_point interrupted_at;
		bool fired = false;
	};

	~FourdWatchdog() {
		{
			std::lock_guard<std::mutex> guard(lock);
			stop = true;
		}
		wake.notify_all();
		if (thread.joinable()) {
			thread.join();
		}
	}

	void Add(Request &request) {
		std::lock_guard<std::mutex> guard(lock);
		if (!thread.joinable()) {
			thread = std::thread([this]() { Run(); });
		}
		requests.push_back(&request);
		if (requests.size() == 1) {
			wake.notify_all();
		}
	}
	void Remove(Request &request) {
		std::lock_guard<std::mutex> guard(lock);
		requests.erase(std::find(requests.begin(), requests.end(), &request));
	}

private:
	void Run() {
		std::unique_lock<std::mutex> guard(lock);
		while (!stop) {
			if (requests.empty()) {
				wake.wait(guard);
				continue;
			}
			wake.wait_for(guard, std::chrono::milliseconds(50));
			auto now = Clock::now();
			for (auto request : requests) {
				if (request->fired) {
					continue;
				}
				if (!request->interrupted && request->context && request->context->IsInterrupted()) {
					request->interrupted = true;
					request->interrupted_at = now;
				}
				if ((request->interrupted && now - request->interrupted_at >= INTERRUPT_GRACE) ||
				    (request->has_deadline && now >= request->deadline)) {
					request->fired = true;
#ifdef _WIN32
					shutdown(request->socket, SD_BOTH);
					CancelIoEx(reinterpret_cast<HANDLE>(request->socket), nullptr);
#else
					shutdown(request->socket, SHUT_RDWR);
#endif
				}
			}
		}
	}

	std::mutex lock;
	std::condition_variable wake;
	std::thread thread;
	vector<Request *> requests;
	bool stop = false;
};

//! Watches one blocking call. The socket must not be closed while this exists.
class WatchedCall {
public:
	WatchedCall(FourdWatchdog &watchdog, SOCKET socket, optional_ptr<ClientContext> context) : watchdog(watchdog) {
		request.socket = socket;
		request.context = context;
		watchdog.Add(request);
	}
	WatchedCall(FourdWatchdog &watchdog, SOCKET socket, optional_ptr<ClientContext> context, Clock::time_point deadline)
	    : watchdog(watchdog) {
		request.socket = socket;
		request.context = context;
		request.has_deadline = true;
		request.deadline = deadline;
		watchdog.Add(request);
	}
	~WatchedCall() {
		watchdog.Remove(request);
	}

private:
	FourdWatchdog &watchdog;
	FourdWatchdog::Request request;
};

//! Writing to a connection that the server has closed raises SIGPIPE, which would end the host process.
class IgnoreSigpipe {
#if defined(_WIN32) || defined(__APPLE__) // macOS: SO_NOSIGPIPE, see FourdConnection::Open
public:
	IgnoreSigpipe() {
	}
	~IgnoreSigpipe() {
	}
#else
public:
	IgnoreSigpipe() {
		sigset_t pending;
		sigemptyset(&pending);
		sigpending(&pending);
		was_pending = sigismember(&pending, SIGPIPE) == 1;
		sigemptyset(&pipe_set);
		sigaddset(&pipe_set, SIGPIPE);
		pthread_sigmask(SIG_BLOCK, &pipe_set, &old_mask);
	}
	~IgnoreSigpipe() {
		if (!was_pending) {
			struct timespec none = {0, 0};
			while (sigtimedwait(&pipe_set, nullptr, &none) == -1 && errno == EINTR) {
			}
		}
		pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
	}

private:
	sigset_t pipe_set;
	sigset_t old_mask;
	bool was_pending;
#endif
};

//===--------------------------------------------------------------------===//
// Errors
//===--------------------------------------------------------------------===//
//! 4D describes most failures as "Failed to execute statement."; the number tells them apart.
struct KnownError {
	int code;
	const char *sqlstate;
	const char *meaning;
};
static const KnownError KNOWN_ERRORS[] = {
    {1001, "HY000", "invalid argument, such as an OFFSET past the end"},
    {1101, "42S02", "the table does not exist"},
    {1102, "42S22", "the column does not exist"},
    {1103, "42S02", "the table is not in the FROM clause"},
    {1104, "42000", "the column name is ambiguous"},
    {1108, "HY004", "the types are incompatible"},
    {1110, "07002", "wrong number of parameters"},
    {1111, "HY105", "incompatible parameter type"},
    {1112, "42000", "the function does not exist"},
    {1113, "22012", "division by zero"},
    {1220, "HY000",
     "a record could not be loaded, probably because it was deleted while the query was running; run the query again"},
    {1124, "HY004", "values of different types in one predicate"},
    {1203, "HYC00", "4D does not implement this"},
    {1214, "22003", "value out of range"},
    {1301, "42000", "syntax error, often a reserved word that needs [brackets]"},
};

[[noreturn]] static void ThrowServerError(int64_t code, const string &message, const string &sql) {
	string sqlstate = "HY000";
	string meaning;
	for (auto &known : KNOWN_ERRORS) {
		if (known.code == code) {
			sqlstate = known.sqlstate;
			meaning = StringUtil::Format(" (%s)", known.meaning);
		}
	}
	auto text = StringUtil::Format("4D error %lld, SQLSTATE %s: %s%s", code, sqlstate, message, meaning);
	if (!sql.empty()) {
		text += "\n4D SQL: " + sql;
	}
	throw InvalidInputException(text);
}

//===--------------------------------------------------------------------===//
// Connection
//===--------------------------------------------------------------------===//
class FourdConnection {
public:
	explicit FourdConnection(shared_ptr<FourdWatchdog> watchdog_p) : watchdog(std::move(watchdog_p)) {
	}
	~FourdConnection() {
		if (!server) {
			return;
		}
		IgnoreSigpipe no_sigpipe;
		if (server->connected) {
			WatchedCall watch(*watchdog, server->socket, nullptr, Clock::now() + GOODBYE_TIMEOUT);
			fourd_protocol_logout(server);
		}
		if (server->connected) {
			fourd_socket_disconnect(server);
		}
		FreeAbandoned();
		fourd_free(server);
	}

	void Open(ClientContext &context, const FourdOptions &options);
	//! Leave a result to whoever has the connection's lock next
	void Abandon(FOURD_RESULT *result) noexcept {
		try {
			std::lock_guard<std::mutex> guard(abandoned_lock);
			abandoned.push_back(result);
		} catch (...) { // NOLINT: called from a destructor; without memory it is freed with the process
		}
	}
	//! Free such results. Needs the lock.
	void FreeAbandoned() noexcept {
		std::lock_guard<std::mutex> guard(abandoned_lock);
		for (auto &result : abandoned) {
			result->id_statement = 0;
			fourd_free_result(result);
		}
		abandoned.clear();
	}
	//! Whether an idle connection can still be used. The server only ever answers, so there is nothing to read on
	//! one unless it was closed.
	bool IsAlive() const {
		if (!server || !server->connected) {
			return false;
		}
#ifdef _WIN32
		WSAPOLLFD entry = {server->socket, POLLRDNORM, 0};
		return WSAPoll(&entry, 1, 0) == 0;
#else
		struct pollfd entry = {server->socket, POLLIN, 0};
		return poll(&entry, 1, 0) == 0;
#endif
	}
	bool IsConnected() const {
		return server && server->connected;
	}
	//! After these errors what follows on the wire is not a reply header any more.
	void DisconnectIfLost() {
		auto code = server->error_code;
		if (code == -1 || (code >= 3000 && code <= 3014 && code != 3005) ||
		    StringUtil::StartsWith(server->error_string, "server reported an error for")) {
			if (server->connected) {
				fourd_socket_disconnect(server);
			}
		}
	}

	FOURD *server = nullptr;
	shared_ptr<FourdWatchdog> watchdog;
	uint32_t read_timeout = 0;
	//! Held while talking to the server, and while the library changes its list of results
	std::timed_mutex io_lock;
	std::mutex abandoned_lock;
	vector<FOURD_RESULT *> abandoned;
	//! Open results, protected by the pool's lock
	idx_t users = 0;
};

//! Waits for another scan's page on a shared connection, but not after an interrupt
class ConnectionLock {
public:
	ConnectionLock(ClientContext &context, FourdConnection &connection) : lock(connection.io_lock, std::defer_lock) {
		while (!lock.try_lock_for(std::chrono::milliseconds(50))) {
			context.BlockingInterruptCheck();
		}
	}

	void Unlock() {
		lock.unlock();
	}

private:
	std::unique_lock<std::timed_mutex> lock;
};

void FourdConnection::Open(ClientContext &context, const FourdOptions &options) {
	auto deadline = Clock::now() + std::chrono::seconds(options.connect_timeout);
	auto remaining_ms = [&]() {
		auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
		return left > 1 ? (unsigned int)(left) : 1U;
	};
	IgnoreSigpipe no_sigpipe;

	server = fourd_init();
	if (!server) {
		throw IOException("Cannot initialize the 4D client library");
	}
	auto internal = fourd_internal(server);
	fourd_options_init(&internal->options);
	internal->options.connect_timeout_ms = options.connect_timeout * 1000 + 1000; // the watchdog is first
	internal->options.tls_mode = FOURD_TLS_MODE(options.ssl_mode);
	internal->options.tls_ca_file = options.ssl_ca.empty() ? nullptr : options.ssl_ca.c_str();
	internal->options.tls_cert_file = options.ssl_cert.empty() ? nullptr : options.ssl_cert.c_str();
	internal->options.tls_key_file = options.ssl_cert.empty() ? nullptr : options.ssl_key.c_str();
	internal->port = options.port;
	internal->host = strdup(options.host.c_str());
	internal->tls_hostname = options.ssl_hostname.empty() ? nullptr : strdup(options.ssl_hostname.c_str());
	snprintf(internal->protocol_version, sizeof(internal->protocol_version), "13.0");
	internal->options.protocol_version = internal->protocol_version;

	auto connect = [&]() {
		if (fourd_socket_connect(server, options.host.c_str(), options.port, remaining_ms()) != FOURD_OK) {
			return FOURD_ERROR;
		}
#ifdef __APPLE__
		int on = 1;
		setsockopt(server->socket, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
		return FOURD_OK;
	};
	// fourd_connect_ex() is not used because it has no choice of picture formats, and cannot be interrupted.
	auto status = connect();
	if (status == FOURD_OK && options.ssl_mode != FOURD_TLS_DISABLED) {
		{
			WatchedCall watch(*watchdog, server->socket, &context, deadline);
			status = fourd_tls_start(server, FOURD_TLS_MODE(options.ssl_mode));
		}
		if (status != FOURD_OK && options.ssl_mode == FOURD_TLS_PREFERRED && Clock::now() < deadline &&
		    !context.IsInterrupted()) {
			fourd_socket_disconnect(server);
			status = connect();
		}
	}
	bool login = status == FOURD_OK;
	if (login) {
		fourd_set_error(server, 0, "");
		WatchedCall watch(*watchdog, server->socket, &context, deadline);
		status =
		    fourd_protocol_login(server, options.user.c_str(), options.password.c_str(), options.image_types.c_str());
	}
	// these point into the options
	internal->options.tls_ca_file = internal->options.tls_cert_file = internal->options.tls_key_file = nullptr;
	if (status != FOURD_OK) {
		if (server->connected) {
			fourd_socket_disconnect(server);
		}
		context.BlockingInterruptCheck();
		if (Clock::now() >= deadline) {
			throw IOException("Cannot connect to 4D at %s: no answer within %d seconds", options.Display(),
			                  options.connect_timeout);
		}
		if (login && server->error_code != -1) {
			throw IOException("4D at %s refused the login (error %lld): check the user name and the password",
			                  options.Display(), int64_t(server->error_code));
		}
		throw IOException("Cannot connect to 4D at %s: %s", options.Display(), string(server->error_string));
	}
	read_timeout = options.read_timeout;
	if (read_timeout > 0) {
#ifdef _WIN32
		DWORD timeout = DWORD(read_timeout) * 1000;
#else
		struct timeval timeout = {};
		timeout.tv_sec = time_t(read_timeout);
#endif
		setsockopt(server->socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof(timeout));
	}
}

//===--------------------------------------------------------------------===//
// Pool
//===--------------------------------------------------------------------===//
FourdPool::FourdPool(FourdOptions options_p)
    : options(std::move(options_p)), watchdog(make_shared_ptr<FourdWatchdog>()) {
}

FourdPool::~FourdPool() {
}

idx_t FourdPool::PageSize(ClientContext &context) const {
	if (options.page_size.IsValid()) {
		return options.page_size.GetIndex();
	}
	uint64_t page_size = STANDARD_VECTOR_SIZE;
	context.TryGetCurrentSetting(Identifier("fourd_page_size"), page_size);
	return page_size;
}

shared_ptr<FourdConnection> FourdPool::Acquire(ClientContext &context, bool &reused) {
	uint64_t limit = 4;
	context.TryGetCurrentSetting(Identifier("fourd_connection_limit"), limit);

	std::lock_guard<std::mutex> guard(lock);
	optional_ptr<FourdConnection> best;
	idx_t best_index = 0;
	for (idx_t i = 0; i < connections.size(); i++) {
		if (!best || connections[i]->users < best->users) {
			best = connections[i].get();
			best_index = i;
		}
	}
	reused = best && (best->users == 0 || connections.size() >= limit);
	if (!reused) {
		connections.push_back(make_shared_ptr<FourdConnection>(watchdog));
		best_index = connections.size() - 1;
	}
	connections[best_index]->users++;
	return connections[best_index];
}

void FourdPool::Check(ClientContext &context) {
	bool reused;
	auto connection = Acquire(context, reused);
	FourdResult release(shared_from_this(), connection, make_uniq<FourdResult::Impl>());
	ConnectionLock io(context, *connection);
	if (!connection->IsConnected()) {
		try {
			connection->Open(context, options);
		} catch (...) {
			Forget(*connection);
			throw;
		}
	}
}

void FourdPool::Release(FourdConnection &connection) {
	std::lock_guard<std::mutex> guard(lock);
	connection.users--;
}

void FourdPool::Forget(FourdConnection &connection) {
	std::lock_guard<std::mutex> guard(lock);
	for (idx_t i = 0; i < connections.size(); i++) {
		if (connections[i].get() == &connection) {
			connections.erase_at(i);
			return;
		}
	}
}

unique_ptr<FourdResult> FourdPool::Query(ClientContext &context, const string &sql, idx_t first_rows) {
	bool show_queries = false;
	context.TryGetCurrentSetting(Identifier("fourd_debug_show_queries"), show_queries);
	if (show_queries) {
		Printer::Print("4D SQL: " + sql);
	}
	while (true) {
		context.BlockingInterruptCheck();
		bool reused;
		auto connection = Acquire(context, reused);
		// releases the connection however this ends
		auto result = make_uniq<FourdResult>(shared_from_this(), connection, make_uniq<FourdResult::Impl>());
		ConnectionLock io(context, *connection);
		if (!connection->server) {
			reused = false;
			try {
				connection->Open(context, options);
			} catch (...) {
				Forget(*connection);
				throw;
			}
		} else if (!connection->IsAlive()) {
			// closed while it was idle, or by a scan that shares it
			Forget(*connection);
			continue;
		}

		auto server = connection->server;
		auto start = Clock::now();
		IgnoreSigpipe no_sigpipe;
		{
			WatchedCall watch(*watchdog, server->socket, &context);
			fourd_internal(server)->options.fetch_page_size = (unsigned int)(MaxValue<idx_t>(first_rows, 1));
			result->impl->result = ::fourd_query(server, sql.c_str());
		}
		if (result->impl->result) {
			if (result->impl->result->resultType != RESULT_SET) {
				throw InvalidInputException("4D sent no rows for this statement; only SELECT can be used");
			}
			io.Unlock();
			result->BufferChanged();
			return result;
		}

		int64_t code = server->error_code;
		string message = server->error_string;
		connection->DisconnectIfLost();
		if (!connection->IsConnected()) {
			Forget(*connection);
		}
		context.BlockingInterruptCheck();
		if (code != -1) {
			ThrowServerError(code, message, sql);
		}
		if (options.read_timeout > 0 && Clock::now() - start >= std::chrono::seconds(options.read_timeout)) {
			throw IOException("4D at %s did not answer within %d seconds (read_timeout)", options.Display(),
			                  options.read_timeout);
		}
		if (!reused) {
			throw IOException("The connection to 4D at %s was lost: %s", options.Display(), message);
		}
		// The server may have dropped the idle connection a moment ago. Only SELECT is ever sent, so ask again.
	}
}

//===--------------------------------------------------------------------===//
// Result
//===--------------------------------------------------------------------===//
FourdResult::FourdResult(shared_ptr<FourdPool> pool_p, shared_ptr<FourdConnection> connection_p,
                         unique_ptr<Impl> impl_p)
    : pool(std::move(pool_p)), connection(std::move(connection_p)), impl(std::move(impl_p)) {
}

FourdResult::~FourdResult() {
	CloseStatement(true);
	pool->Release(*connection);
}

idx_t FourdResult::RowCount() const {
	return impl->result->row_count;
}

idx_t FourdResult::ColumnCount() const {
	return impl->result->row_type.nbColumn;
}

string FourdResult::ColumnName(idx_t column) const {
	return impl->result->row_type.Column[column].sColumnName;
}

void FourdResult::CloseStatement(bool release) noexcept {
	auto result = impl->result;
	if (!result || (closed && !release)) {
		return;
	}
	try {
		// A scan that shares the connection may be waiting for its page; do not hold up the end of this one. The
		// library keeps a list of the results of a connection, so even freeing one needs the lock.
		std::unique_lock<std::timed_mutex> io(connection->io_lock, std::defer_lock);
		if (closed ? io.try_lock() : io.try_lock_for(GOODBYE_TIMEOUT)) {
			if (!closed && result->id_statement != 0 && connection->IsAlive()) {
				IgnoreSigpipe no_sigpipe;
				int status;
				{
					WatchedCall watch(*connection->watchdog, connection->server->socket, nullptr,
					                  Clock::now() + GOODBYE_TIMEOUT);
					status = fourd_close_statement(result);
				}
				if (status != FOURD_OK) {
					connection->DisconnectIfLost();
					if (!connection->IsConnected()) {
						pool->Forget(*connection);
					}
				}
			}
			closed = true;
			// closed or lost: the library has nothing to tell the server any more
			result->id_statement = 0;
			if (release) {
				impl->result = nullptr;
				fourd_free_result(result);
				connection->FreeAbandoned();
			}
			return;
		}
	} catch (...) { // NOLINT: called from the destructor
	}
	if (release && impl->result) {
		impl->result = nullptr;
		connection->Abandon(result);
	}
}

//! The size of a page in memory, to choose the size of the next one
static idx_t PageBytes(const FOURD_RESULT &result) {
	idx_t bytes = 0;
	auto cells = idx_t(result.row_count_sent) * result.row_type.nbColumn;
	for (idx_t i = 0; i < cells; i++) {
		auto &cell = result.elmt[i];
		bytes += sizeof(FOURD_ELEMENT) + sizeof(int64_t);
		if (cell.null || !cell.pValue) {
			continue;
		}
		switch (cell.type) {
		case VK_TEXT:
		case VK_STRING:
			bytes += idx_t(static_cast<FOURD_STRING *>(cell.pValue)->length) * 2;
			break;
		case VK_BLOB:
		case VK_IMAGE:
		case VK_BLOB_OBJ:
			bytes += idx_t(static_cast<FOURD_BLOB *>(cell.pValue)->length);
			break;
		default:
			break;
		}
	}
	return bytes;
}

void FourdResult::BufferChanged() {
	auto &result = *impl->result;
	impl->page_offset = 0;
	if (result.elmt && result.row_count_sent > 0) {
		row_bytes = PageBytes(result) / result.row_count_sent;
	}
	if (idx_t(result.first_row) + result.row_count_sent >= result.row_count) {
		// everything is here: 4D need not keep the statement
		CloseStatement(false);
	}
}

idx_t FourdResult::Fetch(ClientContext &context, idx_t max_rows) {
	auto &result = *impl->result;
	auto buffered = idx_t(result.first_row) + result.row_count_sent;
	if (result.elmt && position < buffered) {
		return buffered - position;
	}
	if (position >= result.row_count) {
		return 0;
	}
	context.BlockingInterruptCheck();
	if (row_bytes > 0) {
		max_rows = MinValue(max_rows, PAGE_BYTES / row_bytes);
	}
	max_rows = MaxValue<idx_t>(max_rows, 1);
	{
		ConnectionLock io(context, *connection);
		auto server = connection->server;
		if (!connection->IsConnected()) {
			throw IOException("The connection to 4D at %s was lost", pool->Options().Display());
		}
		auto start = Clock::now();
		IgnoreSigpipe no_sigpipe;
		int status;
		{
			WatchedCall watch(*connection->watchdog, server->socket, &context);
			fourd_internal(server)->options.fetch_page_size = (unsigned int)(max_rows);
			result.numRow = int(position) - 1;
			status = fourd_next_row(&result);
		}
		if (status != 1) {
			int64_t code = server->error_code;
			string message = server->error_string;
			connection->DisconnectIfLost();
			if (!connection->IsConnected()) {
				pool->Forget(*connection);
			}
			context.BlockingInterruptCheck();
			if (code != -1) {
				ThrowServerError(code, message, string());
			}
			if (connection->read_timeout > 0 &&
			    Clock::now() - start >= std::chrono::seconds(connection->read_timeout)) {
				throw IOException("4D at %s did not answer within %d seconds (read_timeout)", pool->Options().Display(),
				                  connection->read_timeout);
			}
			throw IOException("The connection to 4D at %s was lost: %s", pool->Options().Display(), message);
		}
	}
	BufferChanged();
	return result.row_count_sent;
}

void FourdResult::Advance(idx_t rows) {
	position += rows;
	impl->page_offset += rows;
}

} // namespace duckdb
