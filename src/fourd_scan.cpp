//===----------------------------------------------------------------------===//
// duckdb-fourd: reading a table
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#include "fourd_scan.hpp"

#include "fourd_filter.hpp"
#include "fourd_storage.hpp"
#include "fourd_types.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"

namespace duckdb {

//! Rows of the first page if a table has BLOBs or pictures. Later pages follow the size of the rows.
static constexpr idx_t FIRST_PAGE_WITH_BLOBS = 16;
//! What the optimizer is told about a table that was never read
static constexpr idx_t DEFAULT_CARDINALITY = 10000;

static bool IsPushdownEnabled(ClientContext &context) {
	bool enabled = true;
	context.TryGetCurrentSetting(Identifier("fourd_pushdown"), enabled);
	return enabled;
}

//===--------------------------------------------------------------------===//
// Bind data
//===--------------------------------------------------------------------===//
unique_ptr<FunctionData> FourdScanData::Copy() const {
	auto result = make_uniq<FourdScanData>();
	result->pool = pool;
	result->table = table;
	result->entry = entry;
	result->entry_owner = entry_owner;
	result->filters = filters;
	result->limit = limit;
	result->explain_columns = explain_columns;
	return std::move(result);
}

bool FourdScanData::Equals(const FunctionData &other_p) const {
	auto &other = other_p.Cast<FourdScanData>();
	return pool == other.pool && table == other.table && filters == other.filters && limit == other.limit;
}

//! The cheapest column to read if only the number of rows counts
static idx_t SmallestColumn(const FourdTable &table) {
	idx_t best = 0;
	idx_t best_size = NumericLimits<idx_t>::Maximum();
	for (idx_t i = 0; i < table.columns.size(); i++) {
		auto &type = table.columns[i].type;
		auto size = table.columns[i].as_text                  ? 1000
		            : TypeIsConstantSize(type.InternalType()) ? GetTypeIdSize(type.InternalType())
		                                                      : 500;
		if (size < best_size) {
			best = i;
			best_size = size;
		}
	}
	return best;
}

string FourdScanData::SelectList(const vector<column_t> &column_ids) const {
	string result;
	auto add = [&](const FourdColumn &column) {
		auto name = FourdFilter::QuoteIdentifier(column.name);
		result += result.empty() ? "" : ", ";
		result += column.as_text ? "CAST(" + name + " AS VARCHAR)" : name;
	};
	for (auto &column_id : column_ids) {
		if (column_id < table->columns.size()) {
			add(table->columns[column_id]);
		}
	}
	if (result.empty()) {
		add(table->columns[SmallestColumn(*table)]);
	}
	return result;
}

string FourdScanData::BuildQuery(const string &select_list) const {
	auto sql = "SELECT " + select_list + " FROM " + FourdFilter::QuoteIdentifier(table->name);
	if (!filters.empty()) {
		sql += " WHERE " + StringUtil::Join(filters, " AND ");
	}
	if (limit.IsValid()) {
		sql += " LIMIT " + to_string(limit.GetIndex());
	}
	return sql;
}

//===--------------------------------------------------------------------===//
// Scan
//===--------------------------------------------------------------------===//
struct FourdScanState : public GlobalTableFunctionState {
	//! For each column of the output, its place in the result; invalid for the empty column of count(*)
	vector<optional_idx> source;
	string sql;
	idx_t first_rows = 1;
	idx_t page_rows = 1;
	//! Sent with the first call, so that several scans of a query run at the same time
	unique_ptr<FourdResult> result;
	bool finished = false;
	std::atomic<idx_t> rows_read {0};
	std::atomic<idx_t> rows_total {0};
};

static unique_ptr<GlobalTableFunctionState> ScanInit(ClientContext &context, TableFunctionInitInput &input) {
	auto &data = input.bind_data->Cast<FourdScanData>();
	auto state = make_uniq<FourdScanState>();
	idx_t columns = 0;
	bool has_blobs = false;
	for (auto &column_id : input.column_ids) {
		if (column_id < data.table->columns.size()) {
			state->source.emplace_back(columns++);
			has_blobs = has_blobs || data.table->columns[column_id].type.id() == LogicalTypeId::BLOB;
		} else {
			state->source.emplace_back();
		}
	}
	state->sql = data.BuildQuery(data.SelectList(input.column_ids));
	state->page_rows = data.pool->PageSize(context);
	// the number of rows comes with the first answer
	state->first_rows = columns == 0 ? 1
	                    : has_blobs  ? MinValue(FIRST_PAGE_WITH_BLOBS, state->page_rows)
	                                 : state->page_rows;
	return std::move(state);
}

static void ScanExecute(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<FourdScanData>();
	auto &state = input.global_state->Cast<FourdScanState>();
	if (state.finished) {
		return;
	}
	bool only_count = true;
	for (auto &source : state.source) {
		only_count = only_count && !source.IsValid();
	}
	if (!state.result && state.rows_total == 0) {
		state.result = data.pool->Query(context, state.sql, state.first_rows);
		state.rows_total = state.result->RowCount();
		if (data.filters.empty() && !data.limit.IsValid()) {
			data.table->row_count = int64_t(state.rows_total.load());
		}
		for (idx_t i = 0; i < state.source.size(); i++) {
			if (state.source[i].IsValid()) {
				FourdTypes::Verify(*state.result, state.source[i].GetIndex(), output.data[i].GetType());
			}
		}
		if (only_count) {
			state.result.reset();
		}
	}
	idx_t count;
	if (only_count) {
		count = MinValue<idx_t>(state.rows_total - state.rows_read, STANDARD_VECTOR_SIZE);
	} else {
		count = MinValue<idx_t>(state.result->Fetch(context, state.page_rows), STANDARD_VECTOR_SIZE);
	}
	if (count == 0) {
		state.finished = true;
		state.result.reset();
		return;
	}
	for (idx_t i = 0; i < state.source.size(); i++) {
		if (state.source[i].IsValid()) {
			FourdTypes::Convert(*state.result, state.source[i].GetIndex(), count, output.data[i]);
		} else {
			ConstantVector::SetNull(output.data[i], count_t(count));
		}
	}
	if (state.result) {
		state.result->Advance(count);
	}
	state.rows_read += count;
	output.SetChildCardinality(count);
}

static double ScanProgress(ClientContext &, const FunctionData *, const GlobalTableFunctionState *state_p) {
	if (!state_p) {
		return 0;
	}
	auto &state = state_p->Cast<FourdScanState>();
	auto total = state.rows_total.load();
	return total == 0 ? 0 : MinValue(100.0, 100.0 * double(state.rows_read.load()) / double(total));
}

static unique_ptr<NodeStatistics> ScanCardinality(ClientContext &, const FunctionData *data_p) {
	auto &data = data_p->Cast<FourdScanData>();
	auto rows = data.table->row_count.load();
	auto estimate = rows < 0 ? DEFAULT_CARDINALITY : idx_t(rows);
	if (!data.filters.empty()) {
		// the same guess as DuckDB makes for a filter it knows nothing about
		estimate = MaxValue<idx_t>(estimate / 5, 1);
	}
	if (data.limit.IsValid()) {
		estimate = MinValue(estimate, data.limit.GetIndex());
	}
	return make_uniq<NodeStatistics>(estimate);
}

static InsertionOrderPreservingMap<string> ScanToString(TableFunctionToStringInput &input) {
	InsertionOrderPreservingMap<string> result;
	auto &data = input.bind_data->Cast<FourdScanData>();
	result["Table"] = data.table->name;
	result["4D SQL"] = data.BuildQuery(data.explain_columns.empty() ? "..." : data.explain_columns);
	return result;
}

static BindInfo ScanBindInfo(TableFunctionGetBindInfoInput &) {
	return BindInfo(ScanType::EXTERNAL);
}

static optional_ptr<TableCatalogEntry> ScanTableEntry(optional_ptr<const FunctionData> data) {
	return data ? data->Cast<FourdScanData>().entry : nullptr;
}

virtual_column_map_t FourdScan::VirtualColumns() {
	// no rowid, as 4D has none that is stable; the empty column is what count(*) asks for
	virtual_column_map_t result;
	result.insert(make_pair(COLUMN_IDENTIFIER_EMPTY, TableColumn("", LogicalType::BOOLEAN)));
	return result;
}

static virtual_column_map_t ScanVirtualColumns(ClientContext &, optional_ptr<FunctionData>) {
	return FourdScan::VirtualColumns();
}

//===--------------------------------------------------------------------===//
// Pushdown
//===--------------------------------------------------------------------===//
static void ScanPushdownFilter(ClientContext &context, LogicalGet &get, FunctionData *data_p,
                               vector<unique_ptr<Expression>> &filters) {
	if (!IsPushdownEnabled(context)) {
		return;
	}
	auto &data = data_p->Cast<FourdScanData>();
	auto column_name = [&](const Expression &expr) -> string {
		if (expr.GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
			return string();
		}
		auto &binding = expr.Cast<BoundColumnRefExpression>().Binding();
		if (binding.table_index != get.table_index) {
			return string();
		}
		auto column_id = get.GetColumnIndex(binding).GetPrimaryIndex();
		if (column_id >= data.table->columns.size() || data.table->columns[column_id].as_text) {
			return string();
		}
		return FourdFilter::QuoteIdentifier(data.table->columns[column_id].name);
	};
	vector<unique_ptr<Expression>> remaining;
	for (auto &filter : filters) {
		auto translated = filter->IsVolatile() ? FourdFilter() : FourdFilter::Translate(*filter, column_name);
		if (!translated.sql.empty() &&
		    std::find(data.filters.begin(), data.filters.end(), translated.sql) == data.filters.end()) {
			// the optimizer comes here several times with the filters that stayed
			data.filters.push_back(translated.sql);
		}
		if (translated.sql.empty() || !translated.exact) {
			remaining.push_back(std::move(filter));
		}
	}
	filters = std::move(remaining);
}

static bool IsScan(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_GET && op.Cast<LogicalGet>().function.function == ScanExecute;
}

static void OptimizeScans(ClientContext &context, LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_LIMIT) {
		auto &limit = op.Cast<LogicalLimit>();
		reference<LogicalOperator> child = *op.children[0];
		while (child.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
			child = *child.get().children[0];
		}
		auto offset_type = limit.offset_val.Type();
		if (IsScan(child) && IsPushdownEnabled(context) && limit.limit_val.Type() == LimitNodeType::CONSTANT_VALUE &&
		    (offset_type == LimitNodeType::CONSTANT_VALUE || offset_type == LimitNodeType::UNSET)) {
			// Nothing is filtered in between. OFFSET is left to DuckDB: past the end it is an error in 4D.
			auto offset = offset_type == LimitNodeType::UNSET ? 0 : limit.offset_val.GetConstantValue();
			auto rows = limit.limit_val.GetConstantValue();
			static constexpr idx_t MAX_LIMIT = 1000000000;
			if (rows <= MAX_LIMIT && offset <= MAX_LIMIT) {
				child.get().Cast<LogicalGet>().bind_data->Cast<FourdScanData>().limit = rows + offset;
			}
		}
	}
	if (IsScan(op)) {
		auto &get = op.Cast<LogicalGet>();
		auto &data = get.bind_data->Cast<FourdScanData>();
		vector<column_t> column_ids;
		for (auto &column : get.GetColumnIds()) {
			column_ids.push_back(column.GetPrimaryIndex());
		}
		data.explain_columns = data.SelectList(column_ids);
	}
	for (auto &child : op.children) {
		OptimizeScans(context, *child);
	}
}

static void Optimize(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	OptimizeScans(input.context, *plan);
}

OptimizerExtension FourdScan::GetOptimizer() {
	OptimizerExtension result;
	result.optimize_function = Optimize;
	return result;
}

//===--------------------------------------------------------------------===//
// Functions
//===--------------------------------------------------------------------===//
static unique_ptr<FunctionData> ScanBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw BinderException("fourd_scan needs a connection string and the name of a table");
	}
	string secret;
	auto entry = input.named_parameters.find("secret");
	if (entry != input.named_parameters.end()) {
		secret = entry->second.ToString();
	}
	auto result = make_uniq<FourdScanData>();
	result->pool = FourdStorage::Connect(context, StringValue::Get(input.inputs[0]), secret);
	auto name = StringValue::Get(input.inputs[1]);
	auto tables = FourdTable::Load(context, *result->pool, name);
	if (tables.empty()) {
		// 4D may compare text exactly, but its names are the same in any case
		tables = FourdTable::Load(context, *result->pool);
		for (idx_t i = tables.size(); i-- > 0;) {
			if (!StringUtil::CIEquals(tables[i]->name, name)) {
				tables.erase_at(i);
			}
		}
	}
	if (tables.empty()) {
		throw BinderException("There is no table or view \"%s\" at %s", name, result->pool->Options().Display());
	}
	result->table = tables[0];
	for (auto &column : result->table->columns) {
		return_types.push_back(column.type);
		names.emplace_back(column.name);
	}
	return std::move(result);
}

TableFunction FourdScan::GetFunction() {
	TableFunction function(Identifier("fourd_scan"), {LogicalType::VARCHAR, LogicalType::VARCHAR}, ScanExecute,
	                       ScanBind, ScanInit);
	function.cardinality = ScanCardinality;
	function.to_string = ScanToString;
	function.table_scan_progress = ScanProgress;
	function.pushdown_complex_filter = ScanPushdownFilter;
	function.get_bind_info = ScanBindInfo;
	function.get_table_entry = ScanTableEntry;
	function.get_virtual_columns = ScanVirtualColumns;
	function.projection_pushdown = true;
	// Table filters are not used: they would include those that a hash join makes up while it runs.
	function.filter_pushdown = false;
	function.verify_serialization = false;
	return function;
}

TableFunction FourdScan::GetPublicFunction() {
	auto function = GetFunction();
	function.GetSignature().WithTypedKwargs("options",
	                                        [](TypedKwargs &options) { options.Add("secret", LogicalType::VARCHAR); });
	return function;
}

//===--------------------------------------------------------------------===//
// Catalogue
//===--------------------------------------------------------------------===//
static void LoadColumns(ClientContext &context, FourdPool &pool, const string &sql,
                        vector<shared_ptr<FourdTable>> &tables, vector<vector<pair<int64_t, int64_t>>> &types) {
	auto result = pool.Query(context, sql, pool.PageSize(context));
	auto has_position = result->ColumnCount() > 3;
	case_insensitive_map_t<idx_t> index;
	while (auto rows = result->Fetch(context, pool.PageSize(context))) {
		for (idx_t row = 0; row < rows; row++) {
			auto table_name = FourdTypes::GetString(*result, row, 0);
			auto entry = index.find(table_name);
			if (entry == index.end()) {
				entry = index.emplace(table_name, tables.size()).first;
				tables.push_back(make_shared_ptr<FourdTable>());
				tables.back()->name = table_name;
				types.emplace_back();
			}
			FourdColumn column;
			column.name = FourdTypes::GetString(*result, row, 1);
			tables[entry->second]->columns.push_back(std::move(column));
			auto position = has_position ? FourdTypes::GetInteger(*result, row, 3) : int64_t(row);
			types[entry->second].emplace_back(FourdTypes::GetInteger(*result, row, 2), position);
		}
		result->Advance(rows);
	}
}

vector<shared_ptr<FourdTable>> FourdTable::Load(ClientContext &context, FourdPool &pool, const string &only_table) {
	vector<shared_ptr<FourdTable>> tables;
	vector<vector<pair<int64_t, int64_t>>> types; // DATA_TYPE and COLUMN_ID
	string table_filter;
	string view_filter;
	if (!only_table.empty() && FourdFilter::IsPlainText(only_table)) {
		auto literal = FourdFilter::Literal(Value(only_table));
		table_filter = " WHERE [TABLE_NAME] = " + literal;
		view_filter = " WHERE [VIEW_NAME] = " + literal;
	}
	LoadColumns(context, pool,
	            "SELECT [TABLE_NAME], [COLUMN_NAME], [DATA_TYPE], [COLUMN_ID] FROM [_USER_COLUMNS]" + table_filter,
	            tables, types);
	LoadColumns(context, pool, "SELECT [VIEW_NAME], [COLUMN_NAME], [DATA_TYPE] FROM [_USER_VIEW_COLUMNS]" + view_filter,
	            tables, types);

	// 4D compares names without regard to case; so does DuckDB
	vector<shared_ptr<FourdTable>> result;
	bool objects_as_json = true;
	bool objects_probed = false;
	for (idx_t t = 0; t < tables.size(); t++) {
		auto &table = *tables[t];
		if (!only_table.empty() && !StringUtil::CIEquals(table.name, only_table)) {
			continue;
		}
		auto usable = table.name.find(']') == string::npos;
		vector<idx_t> order;
		for (idx_t c = 0; c < table.columns.size(); c++) {
			order.push_back(c);
		}
		std::stable_sort(order.begin(), order.end(),
		                 [&](idx_t a, idx_t b) { return types[t][a].second < types[t][b].second; });
		vector<FourdColumn> columns;
		for (auto c : order) {
			auto column = std::move(table.columns[c]);
			if (column.name.empty() || column.name.find(']') != string::npos) {
				continue; // cannot be written in 4D's SQL
			}
			auto data_type = types[t][c].first;
			if (data_type == FourdTypes::OBJECT && usable && !objects_probed) {
				// older versions of 4D cannot cast objects
				objects_probed = true;
				try {
					pool.Query(context,
					           "SELECT CAST(" + FourdFilter::QuoteIdentifier(column.name) + " AS VARCHAR) FROM " +
					               FourdFilter::QuoteIdentifier(table.name) + " LIMIT 1",
					           1);
				} catch (InvalidInputException &) {
					objects_as_json = false;
				}
			}
			column.type = FourdTypes::FromCatalog(data_type, objects_as_json);
			column.as_text = data_type == FourdTypes::OBJECT && objects_as_json;
			if (column.type.id() == LogicalTypeId::INVALID) {
				column.type = LogicalType::VARCHAR;
				column.as_text = true;
			}
			columns.push_back(std::move(column));
		}
		table.columns = std::move(columns);
		if (usable && !table.columns.empty()) {
			result.push_back(tables[t]);
		}
	}
	return result;
}

} // namespace duckdb
