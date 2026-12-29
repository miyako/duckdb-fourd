//===----------------------------------------------------------------------===//
// duckdb-fourd: reading a table
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#pragma once

#include "fourd_connection.hpp"

#include "duckdb/common/table_column.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"

namespace duckdb {

struct FourdColumn {
	string name;
	LogicalType type;
	//! CAST([name] AS VARCHAR): objects, and types this version does not know
	bool as_text = false;
};

//! A table or view as 4D's catalogue describes it
struct FourdTable {
	string name;
	vector<FourdColumn> columns;
	//! Rows that the last complete scan found, for the optimizer; -1 = not known
	std::atomic<int64_t> row_count {-1};

	//! The columns of all tables and views, or of the given one only
	static vector<shared_ptr<FourdTable>> Load(ClientContext &context, FourdPool &pool,
	                                           const string &only_table = string());
};

struct FourdScanData : public TableFunctionData {
	shared_ptr<FourdPool> pool;
	shared_ptr<FourdTable> table;
	//! The entry in the catalogue, if the database is attached, and what keeps it alive
	optional_ptr<TableCatalogEntry> entry;
	shared_ptr<void> entry_owner;

	//! Conditions for 4D, joined with AND
	vector<string> filters;
	optional_idx limit;
	//! What EXPLAIN shows as the columns; the optimizer sets it once they are final
	string explain_columns;

	unique_ptr<FunctionData> Copy() const override;
	bool Equals(const FunctionData &other) const override;

	//! The columns of the SELECT for the columns that DuckDB asks for
	string SelectList(const vector<column_t> &column_ids) const;
	string BuildQuery(const string &select_list) const;
};

struct FourdScan {
	//! The function behind attached tables
	static TableFunction GetFunction();
	//! fourd_scan('connection', 'table')
	static TableFunction GetPublicFunction();
	//! Sends LIMIT to 4D
	static OptimizerExtension GetOptimizer();
	static virtual_column_map_t VirtualColumns();
};

struct FourdQuery {
	//! fourd_query('attached database', 'SELECT …')
	static TableFunction GetFunction();
	//! Throws unless this is one statement that starts with SELECT
	static void VerifySelect(const string &sql);
};

} // namespace duckdb
