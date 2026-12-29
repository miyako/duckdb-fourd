//===----------------------------------------------------------------------===//
// duckdb-fourd: DuckDB expressions as 4D SQL
//
// A condition is sent only if 4D is known to return at least the rows that DuckDB would keep. The rules come from
// probing 4D 21.2; test/live/property.py checks them with random filters. See "Pushdown" in SPEC.md.
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#include "fourd_filter.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"

#include <cmath>

namespace duckdb {

static constexpr idx_t MAX_IN_VALUES = 500;
static constexpr idx_t MAX_TEXT_BYTES = 255;

string FourdFilter::QuoteIdentifier(const string &name) {
	if (name.empty() || name.find(']') != string::npos || name.find('\0') != string::npos) {
		throw InvalidInputException("4D has no way to write the name \"%s\" in SQL", name);
	}
	return "[" + name + "]";
}

bool FourdFilter::IsPlainText(const string &text) {
	if (text.size() > MAX_TEXT_BYTES) {
		return false;
	}
	for (auto c : text) {
		// @ is a wildcard in 4D
		if (static_cast<unsigned char>(c) < 0x20 || c == '@' || c == 0x7F) {
			return false;
		}
	}
	// what an unpaired surrogate became when it was read; 4D would not find it
	return text.find("\xEF\xBF\xBD") == string::npos;
}

string FourdFilter::Literal(const Value &value) {
	switch (value.type().id()) {
	case LogicalTypeId::BOOLEAN:
		return BooleanValue::Get(value) ? "TRUE" : "FALSE";
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
		return to_string(value.GetValue<int64_t>());
	case LogicalTypeId::DOUBLE: {
		// 17 digits: the shortest form that always reads back as the same number
		auto text = StringUtil::Format("%.17g", DoubleValue::Get(value));
		return text.find_first_of(".e") == string::npos ? text + ".0" : text;
	}
	case LogicalTypeId::DATE: {
		int32_t year, month, day;
		Date::Convert(DateValue::Get(value), year, month, day);
		return StringUtil::Format("'%04d-%02d-%02d'", year, month, day);
	}
	case LogicalTypeId::UUID:
		return "'" + StringUtil::Upper(StringUtil::Replace(value.ToString(), "-", "")) + "'";
	case LogicalTypeId::VARCHAR:
		return "'" + StringUtil::Replace(StringValue::Get(value), "'", "''") + "'";
	default:
		throw InternalException("duckdb-fourd: no literal for %s", value.type().ToString());
	}
}

static FourdFilter Exact(string sql) {
	return FourdFilter {std::move(sql), true};
}
static FourdFilter Superset(string sql) {
	return FourdFilter {std::move(sql), false};
}

static bool CanCompare(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DATE:
	case LogicalTypeId::UUID:
		return true;
	case LogicalTypeId::VARCHAR:
		return !type.IsJSONType() && StringType::GetCollation(type).empty();
	default:
		return false;
	}
}

//! 4D's first date. An empty date sorts before it and is NULL here, but not in 4D.
static const char *const FIRST_DATE = "'0001-01-01'";

//! A date in 4D can have a time part, which DuckDB does not see: a day is a range.
static FourdFilter CompareDate(const string &column, ExpressionType comparison, date_t day) {
	if (day < Date::FromDate(1, 1, 1) || day > Date::FromDate(9998, 12, 31)) {
		return FourdFilter();
	}
	auto from = FourdFilter::Literal(Value::DATE(day));
	auto next = FourdFilter::Literal(Value::DATE(date_t(day.days + 1)));
	auto not_empty = column + " >= " + FIRST_DATE;
	switch (comparison) {
	case ExpressionType::COMPARE_EQUAL:
		return Exact("(" + column + " >= " + from + " AND " + column + " < " + next + ")");
	case ExpressionType::COMPARE_NOTEQUAL:
		return Exact("(" + not_empty + " AND (" + column + " < " + from + " OR " + column + " >= " + next + "))");
	case ExpressionType::COMPARE_GREATERTHAN:
		return Exact(column + " >= " + next);
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return Exact(column + " >= " + from);
	case ExpressionType::COMPARE_LESSTHAN:
		return Exact("(" + not_empty + " AND " + column + " < " + from + ")");
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return Exact("(" + not_empty + " AND " + column + " < " + next + ")");
	default:
		return FourdFilter();
	}
}

//! 4D compares reals with a tolerance: = finds neighbours too, and < and > miss them.
static FourdFilter CompareReal(const string &column, ExpressionType comparison, const Value &value) {
	if (!std::isfinite(DoubleValue::Get(value))) {
		return FourdFilter();
	}
	auto literal = FourdFilter::Literal(value);
	switch (comparison) {
	case ExpressionType::COMPARE_EQUAL:
		return Superset(column + " = " + literal);
	case ExpressionType::COMPARE_GREATERTHAN:
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return Superset(column + " >= " + literal);
	case ExpressionType::COMPARE_LESSTHAN:
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return Superset(column + " <= " + literal);
	default:
		return FourdFilter();
	}
}

static FourdFilter Compare(const string &column, const LogicalType &type, ExpressionType comparison,
                           const Expression &other) {
	if (column.empty() || other.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return FourdFilter();
	}
	auto &value = other.Cast<BoundConstantExpression>().GetValue();
	// 4D wraps a constant that does not fit the type of the column, so both have to be the same
	if (value.IsNull() || value.type().id() != type.id() || !CanCompare(type)) {
		return FourdFilter();
	}
	const char *symbol;
	switch (comparison) {
	case ExpressionType::COMPARE_EQUAL:
		symbol = " = ";
		break;
	case ExpressionType::COMPARE_NOTEQUAL:
		symbol = " <> ";
		break;
	case ExpressionType::COMPARE_LESSTHAN:
		symbol = " < ";
		break;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		symbol = " <= ";
		break;
	case ExpressionType::COMPARE_GREATERTHAN:
		symbol = " > ";
		break;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		symbol = " >= ";
		break;
	default:
		return FourdFilter();
	}
	auto is_equality = comparison == ExpressionType::COMPARE_EQUAL || comparison == ExpressionType::COMPARE_NOTEQUAL;
	switch (type.id()) {
	case LogicalTypeId::DATE:
		return CompareDate(column, comparison, DateValue::Get(value));
	case LogicalTypeId::DOUBLE:
		return CompareReal(column, comparison, value);
	case LogicalTypeId::VARCHAR:
		// 4D's collation can ignore case and accents: = may find more, and nothing else can be used
		if (comparison != ExpressionType::COMPARE_EQUAL || !FourdFilter::IsPlainText(StringValue::Get(value))) {
			return FourdFilter();
		}
		return Superset(column + symbol + FourdFilter::Literal(value));
	case LogicalTypeId::UUID:
		if (comparison != ExpressionType::COMPARE_EQUAL) {
			return FourdFilter();
		}
		return Superset(column + symbol + FourdFilter::Literal(value));
	case LogicalTypeId::BOOLEAN:
		if (!is_equality) {
			return FourdFilter();
		}
		return Exact(column + symbol + FourdFilter::Literal(value));
	default:
		return Exact(column + symbol + FourdFilter::Literal(value));
	}
}

static FourdFilter TranslateConjunction(const BoundConjunctionExpression &expr,
                                        const FourdFilter::column_name_t &column_name) {
	auto is_and = expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND;
	FourdFilter result;
	result.exact = true;
	for (auto &child : expr.GetChildren()) {
		auto part = FourdFilter::Translate(*child, column_name);
		if (part.sql.empty()) {
			if (!is_and) {
				return FourdFilter();
			}
			result.exact = false;
			continue;
		}
		result.exact = result.exact && part.exact;
		result.sql += (result.sql.empty() ? "" : is_and ? " AND " : " OR ") + part.sql;
	}
	if (result.sql.empty()) {
		return FourdFilter();
	}
	result.sql = "(" + result.sql + ")";
	return result;
}

static FourdFilter TranslateIn(const BoundOperatorExpression &expr, const FourdFilter::column_name_t &column_name) {
	auto &children = expr.GetChildren();
	auto &type = children[0]->GetReturnType();
	auto column = column_name(*children[0]);
	if (column.empty() || children.size() < 2 || children.size() - 1 > MAX_IN_VALUES) {
		return FourdFilter();
	}
	bool as_list = type.IsIntegral();
	FourdFilter result;
	result.exact = true;
	for (idx_t i = 1; i < children.size(); i++) {
		auto part = Compare(column, type, ExpressionType::COMPARE_EQUAL, *children[i]);
		if (part.sql.empty()) {
			return FourdFilter();
		}
		result.exact = result.exact && part.exact;
		if (as_list) {
			result.sql +=
			    (i == 1 ? "" : ", ") + FourdFilter::Literal(children[i]->Cast<BoundConstantExpression>().GetValue());
		} else {
			// IN with dates finds nothing in 4D
			result.sql += (i == 1 ? "" : " OR ") + part.sql;
		}
	}
	result.sql = as_list ? column + " IN (" + result.sql + ")" : "(" + result.sql + ")";
	return result;
}

static FourdFilter TranslateNullTest(const BoundOperatorExpression &expr,
                                     const FourdFilter::column_name_t &column_name) {
	auto &child = *expr.GetChildren()[0];
	auto column = column_name(child);
	auto is_null = expr.GetExpressionType() == ExpressionType::OPERATOR_IS_NULL;
	if (column.empty()) {
		return FourdFilter();
	}
	auto &type = child.GetReturnType();
	if (type.id() == LogicalTypeId::DATE) {
		return is_null ? Exact("(" + column + " IS NULL OR " + column + " < " + FIRST_DATE + ")")
		               : Exact(column + " >= " + FIRST_DATE);
	}
	if (type.id() == LogicalTypeId::BOOLEAN || type.id() == LogicalTypeId::DOUBLE || type.IsIntegral()) {
		return Exact(column + (is_null ? " IS NULL" : " IS NOT NULL"));
	}
	return FourdFilter();
}

FourdFilter FourdFilter::Translate(const Expression &filter, const column_name_t &column_name) {
	auto type = filter.GetExpressionType();
	if (type == ExpressionType::BOUND_COLUMN_REF) {
		// WHERE flag
		auto column = column_name(filter);
		return column.empty() || filter.GetReturnType().id() != LogicalTypeId::BOOLEAN ? FourdFilter()
		                                                                               : Exact(column + " = TRUE");
	}
	if (type == ExpressionType::COMPARE_BETWEEN) {
		auto &between = filter.Cast<BoundFunctionExpression>();
		auto &input = BoundBetweenExpression::Input(between);
		auto column = column_name(input);
		auto lower = Compare(column, input.GetReturnType(), BoundBetweenExpression::LowerComparisonType(between),
		                     BoundBetweenExpression::LowerBound(between));
		auto upper = Compare(column, input.GetReturnType(), BoundBetweenExpression::UpperComparisonType(between),
		                     BoundBetweenExpression::UpperBound(between));
		if (lower.sql.empty() || upper.sql.empty()) {
			auto &part = lower.sql.empty() ? upper : lower;
			part.exact = false;
			return part;
		}
		return FourdFilter {"(" + lower.sql + " AND " + upper.sql + ")", lower.exact && upper.exact};
	}
	if (BoundComparisonExpression::IsComparison(filter)) {
		auto &comparison = filter.Cast<BoundFunctionExpression>();
		auto &left = BoundComparisonExpression::Left(comparison);
		auto &right = BoundComparisonExpression::Right(comparison);
		if (left.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			return Compare(column_name(right), right.GetReturnType(), FlipComparisonExpression(type), left);
		}
		return Compare(column_name(left), left.GetReturnType(), type, right);
	}
	switch (type) {
	case ExpressionType::CONJUNCTION_AND:
	case ExpressionType::CONJUNCTION_OR:
		return TranslateConjunction(filter.Cast<BoundConjunctionExpression>(), column_name);
	case ExpressionType::COMPARE_IN:
		return TranslateIn(filter.Cast<BoundOperatorExpression>(), column_name);
	case ExpressionType::OPERATOR_IS_NULL:
	case ExpressionType::OPERATOR_IS_NOT_NULL:
		return TranslateNullTest(filter.Cast<BoundOperatorExpression>(), column_name);
	case ExpressionType::OPERATOR_NOT: {
		auto &child = *filter.Cast<BoundOperatorExpression>().GetChildren()[0];
		auto column = child.GetExpressionType() == ExpressionType::BOUND_COLUMN_REF ? column_name(child) : string();
		return column.empty() ? FourdFilter() : Exact(column + " = FALSE");
	}
	default:
		return FourdFilter();
	}
}

} // namespace duckdb
