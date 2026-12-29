//===----------------------------------------------------------------------===//
// duckdb-fourd: fourd_query()
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#include "fourd_scan.hpp"

#include "fourd_storage.hpp"
#include "fourd_types.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/query_result.hpp"

namespace duckdb {

//! The types are not known before the answer, so the first page is kept small in case there are BLOBs
static constexpr idx_t FIRST_PAGE = 100;

//! The answer that bind got, for the first execution to use
struct FourdOpenResult {
	std::mutex lock;
	unique_ptr<FourdResult> result;
};

struct FourdQueryData : public TableFunctionData {
	shared_ptr<FourdPool> pool;
	string sql;
	shared_ptr<FourdOpenResult> open = make_shared_ptr<FourdOpenResult>();

	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<FourdQueryData>();
		result->pool = pool;
		result->sql = sql;
		result->open = open;
		return std::move(result);
	}
	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<FourdQueryData>();
		return pool == other.pool && sql == other.sql;
	}
};

struct FourdQueryState : public GlobalTableFunctionState {
	unique_ptr<FourdResult> result;
	bool started = false;
	std::atomic<idx_t> rows_read {0};
	std::atomic<idx_t> rows_total {0};
};

//! Skip white space and comments
static idx_t SkipBlank(const string &sql, idx_t pos) {
	while (pos < sql.size()) {
		if (StringUtil::CharacterIsSpace(sql[pos])) {
			pos++;
		} else if (sql.compare(pos, 2, "--") == 0) {
			while (pos < sql.size() && sql[pos] != '\n' && sql[pos] != '\r') {
				pos++;
			}
		} else if (sql.compare(pos, 2, "/*") == 0) {
			auto end = sql.find("*/", pos + 2);
			pos = end == string::npos ? sql.size() : end + 2;
		} else {
			break;
		}
	}
	return pos;
}

void FourdQuery::VerifySelect(const string &sql) {
	auto pos = SkipBlank(sql, 0);
	static const string SELECT = "select";
	auto after = pos + SELECT.size();
	if (!StringUtil::CIEquals(sql.substr(pos, SELECT.size()), SELECT) ||
	    (after < sql.size() && (StringUtil::CharacterIsAlphaNumeric(sql[after]) || sql[after] == '_'))) {
		throw BinderException("fourd_query only accepts a SELECT statement: this extension never writes to 4D");
	}
	if (sql.find('\0') != string::npos) {
		throw BinderException("fourd_query: the statement contains a zero byte");
	}
	pos = after;
	while (pos < sql.size()) {
		auto next = SkipBlank(sql, pos);
		if (next != pos) {
			pos = next;
			continue;
		}
		auto c = sql[pos];
		if (c == '\'' || c == '[') {
			// a doubled quote is read as the end of one string and the start of another
			auto end = sql.find(c == '[' ? ']' : '\'', pos + 1);
			pos = end == string::npos ? sql.size() : end + 1;
			continue;
		}
		if (c == ';' && SkipBlank(sql, pos + 1) < sql.size()) {
			throw BinderException("fourd_query only accepts one statement");
		}
		pos++;
	}
}

static unique_ptr<FunctionData> QueryBind(ClientContext &context, TableFunctionBindInput &input,
                                          vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException("fourd_query needs the name of an attached database and a SELECT statement");
	}
	auto data = make_uniq<FourdQueryData>();
	data->pool = FourdStorage::GetAttached(context, StringValue::Get(input.inputs[0]));
	data->sql = StringValue::Get(input.inputs[1]);
	FourdQuery::VerifySelect(data->sql);

	// 4D cannot describe a statement without running it
	auto result = data->pool->Query(context, data->sql, MinValue(FIRST_PAGE, data->pool->PageSize(context)));
	for (idx_t i = 0; i < result->ColumnCount(); i++) {
		return_types.push_back(FourdTypes::FromResult(*result, i));
		auto name = result->ColumnName(i);
		names.emplace_back(name.empty() ? "column" + to_string(i + 1) : name);
	}
	QueryResult::DeduplicateColumns(names);
	data->open->result = std::move(result);
	return std::move(data);
}

static unique_ptr<GlobalTableFunctionState> QueryInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<FourdQueryState>();
}

static void QueryExecute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<FourdQueryData>();
	auto &state = input.global_state->Cast<FourdQueryState>();
	if (!state.started) {
		{
			std::lock_guard<std::mutex> guard(data.open->lock);
			state.result = std::move(data.open->result);
		}
		if (!state.result) {
			// a prepared statement that runs again
			state.result = data.pool->Query(context, data.sql, MinValue(FIRST_PAGE, data.pool->PageSize(context)));
		}
		state.started = true;
		state.rows_total = state.result->RowCount();
		if (state.result->ColumnCount() != output.ColumnCount()) {
			throw InvalidInputException("4D sent another number of columns than when the statement was prepared");
		}
		for (idx_t i = 0; i < output.ColumnCount(); i++) {
			FourdTypes::Verify(*state.result, i, output.data[i].GetType());
		}
	}
	if (!state.result) {
		return;
	}
	auto count = MinValue<idx_t>(state.result->Fetch(context, data.pool->PageSize(context)), STANDARD_VECTOR_SIZE);
	if (count == 0) {
		state.result.reset();
		return;
	}
	for (idx_t i = 0; i < output.ColumnCount(); i++) {
		FourdTypes::Convert(*state.result, i, count, output.data[i]);
	}
	state.result->Advance(count);
	state.rows_read += count;
	output.SetChildCardinality(count);
}

static double QueryProgress(ClientContext &, const FunctionData *, const GlobalTableFunctionState *state_p) {
	if (!state_p) {
		return 0;
	}
	auto &state = state_p->Cast<FourdQueryState>();
	auto total = state.rows_total.load();
	return total == 0 ? 0 : MinValue(100.0, 100.0 * double(state.rows_read.load()) / double(total));
}

static InsertionOrderPreservingMap<string> QueryToString(TableFunctionToStringInput &input) {
	InsertionOrderPreservingMap<string> result;
	result["4D SQL"] = input.bind_data->Cast<FourdQueryData>().sql;
	return result;
}

TableFunction FourdQuery::GetFunction() {
	TableFunction function(Identifier("fourd_query"), {LogicalType::VARCHAR, LogicalType::VARCHAR}, QueryExecute,
	                       QueryBind, QueryInit);
	function.table_scan_progress = QueryProgress;
	function.to_string = QueryToString;
	function.verify_serialization = false;
	return function;
}

} // namespace duckdb
