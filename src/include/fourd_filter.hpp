//===----------------------------------------------------------------------===//
// fourd-duckdb: DuckDB expressions as 4D SQL
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#pragma once

#include "duckdb/common/types/value.hpp"
#include "duckdb/planner/expression.hpp"

#include <functional>

namespace duckdb {

struct FourdFilter {
	//! The condition for 4D; empty if there is none
	string sql;
	//! Whether 4D returns exactly the rows that DuckDB would keep. If not, it returns more, never fewer, and DuckDB
	//! has to apply the filter again.
	bool exact = false;

	//! The name of the column if the expression is one of the scanned table, else an empty string
	using column_name_t = std::function<string(const Expression &)>;

	static FourdFilter Translate(const Expression &filter, const column_name_t &column_name);

	//! [name]. Throws for the one character that cannot be quoted.
	static string QuoteIdentifier(const string &name);
	//! Whether text can be sent as a literal that 4D compares the way we need
	static bool IsPlainText(const string &text);
	//! A literal. The value must not be NULL.
	static string Literal(const Value &value);
};

} // namespace duckdb
