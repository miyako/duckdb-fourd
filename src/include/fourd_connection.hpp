//===----------------------------------------------------------------------===//
// fourd-duckdb: connections to a 4D SQL server
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/optional_ptr.hpp"

#include <atomic>
#include <mutex>

namespace duckdb {
class ClientContext;
class FourdConnection;
class FourdPool;
class FourdWatchdog;
class KeyValueSecret;

//! The settings of a connection. The password never leaves this struct: Display() is the only printed form.
struct FourdOptions {
	string host = "localhost";
	uint16_t port = 19812;
	string user;
	string password;
	//! Seconds, for TCP, TLS and LOGIN together
	uint32_t connect_timeout = 30;
	//! Seconds without a byte from the server, 0 = wait for ever
	uint32_t read_timeout = 0;
	//! Rows per page; the setting fourd_page_size applies if it is not given
	optional_idx page_size;
	//! Picture formats to ask for; empty = as stored
	string image_types;
	//! A FOURD_TLS_MODE
	int ssl_mode = 0;
	string ssl_ca;
	string ssl_cert;
	string ssl_key;
	string ssl_hostname;

	//! Read "key=value key='value with spaces'", with the values of the secret as defaults
	static FourdOptions Parse(const string &connection_string, optional_ptr<const KeyValueSecret> secret = nullptr);
	//! The keys a secret or a connection string can have
	static const vector<string> &Keys();
	//! host:port
	string Display() const;

private:
	void Set(const string &key, const string &value);
};

//! An open result set. It holds on to its connection until it is destroyed.
class FourdResult {
public:
	struct Impl;

	FourdResult(shared_ptr<FourdPool> pool, shared_ptr<FourdConnection> connection, unique_ptr<Impl> impl);
	~FourdResult();

	idx_t RowCount() const;
	idx_t ColumnCount() const;
	string ColumnName(idx_t column) const;

	//! Make sure that unread rows are buffered, asking for up to max_rows of them if none are.
	//! Returns their number, 0 at the end.
	idx_t Fetch(ClientContext &context, idx_t max_rows);
	//! Skip rows that have been read
	void Advance(idx_t rows);

	const Impl &GetImpl() const {
		return *impl;
	}

private:
	friend class FourdPool;

	//! Tell 4D that no more rows are wanted. With release, free the result too.
	void CloseStatement(bool release) noexcept;
	void BufferChanged();

	shared_ptr<FourdPool> pool;
	shared_ptr<FourdConnection> connection;
	unique_ptr<Impl> impl;
	//! The statement needs no closing on the server any more
	bool closed = false;
	//! First row that has not been read
	idx_t position = 0;
	//! Average bytes of a row in the last page
	idx_t row_bytes = 0;
};

//! The connections to one server. Each scan uses one of its own as long as fourd_connection_limit allows; above it,
//! scans share them (a connection can have several open results), so that no query ever waits for itself.
class FourdPool : public enable_shared_from_this<FourdPool> {
public:
	explicit FourdPool(FourdOptions options);
	~FourdPool();

	const FourdOptions &Options() const {
		return options;
	}
	//! Rows per page for this connection
	idx_t PageSize(ClientContext &context) const;
	//! Connect, to find out now whether that is possible
	void Check(ClientContext &context);
	//! Send a statement. first_rows is the size of the first page.
	unique_ptr<FourdResult> Query(ClientContext &context, const string &sql, idx_t first_rows);

private:
	friend class FourdResult;

	shared_ptr<FourdConnection> Acquire(ClientContext &context, bool &reused);
	void Release(FourdConnection &connection);
	void Forget(FourdConnection &connection);

	const FourdOptions options;
	shared_ptr<FourdWatchdog> watchdog;
	std::mutex lock;
	vector<shared_ptr<FourdConnection>> connections;
};

} // namespace duckdb
