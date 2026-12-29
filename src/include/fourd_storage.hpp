//===----------------------------------------------------------------------===//
// fourd-duckdb: ATTACH
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#pragma once

#include "fourd_connection.hpp"

#include "duckdb/storage/storage_extension.hpp"

namespace duckdb {

struct FourdStorage {
	static shared_ptr<StorageExtension> Create();
	//! The connections for a connection string and a secret, by name or the unnamed one. Does not connect yet.
	static shared_ptr<FourdPool> Connect(ClientContext &context, const string &connection_string,
	                                     const string &secret_name);
	//! The connections of an attached database
	static shared_ptr<FourdPool> GetAttached(ClientContext &context, const string &name);
};

} // namespace duckdb
