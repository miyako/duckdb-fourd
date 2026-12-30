//===----------------------------------------------------------------------===//
// fourd-duckdb: unit tests for what needs no server
//
// fourd_unit_tests          the unit tests
// fourd_unit_tests PORT     also interrupts queries on the 4D of test/fixture/serve.sh
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#include "fourd_connection.hpp"
#include "fourd_extension.hpp"
#include "fourd_filter.hpp"
#include "fourd_scan.hpp"
#include "fourd_types.hpp"

#include "duckdb.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <limits>
#include <thread>

using namespace duckdb; // NOLINT

static int failures = 0;
static int checks = 0;

static void Check(bool ok, const string &what, int line) {
	checks++;
	if (!ok) {
		failures++;
		printf("line %d: %s\n", line, what.c_str());
	}
}
static void CheckEqual(const string &actual, const string &expected, int line) {
	Check(actual == expected, "got      " + actual + "\n         expected " + expected, line);
}
template <class FUNCTION>
static string Error(FUNCTION function) {
	try {
		function();
	} catch (std::exception &ex) {
		return ErrorData(ex).RawMessage();
	}
	return "no error";
}
#define EQUAL(A, B) CheckEqual(A, B, __LINE__)
#define CHECK(A)    Check(A, #A, __LINE__)

//===--------------------------------------------------------------------===//
// Text
//===--------------------------------------------------------------------===//
static string Decode(const std::u16string &text) {
	vector<data_t> bytes;
	for (auto unit : text) {
		bytes.push_back(data_t(unit & 0xFF));
		bytes.push_back(data_t(unit >> 8));
	}
	string result(FourdTypes::UTF8Length(bytes.data(), text.size()), '?');
	FourdTypes::ToUTF8(bytes.data(), text.size(), &result[0]);
	return result;
}

static void TestText() {
	EQUAL(Decode(u""), "");
	EQUAL(Decode(u"abc"), "abc");
	EQUAL(Decode(u"\u00e9\u07ff"), "\xC3\xA9\xDF\xBF");
	EQUAL(Decode(u"\u0800\uffff"), "\xE0\xA0\x80\xEF\xBF\xBF");
	EQUAL(Decode(u"\U0001F600"), "\xF0\x9F\x98\x80");
	EQUAL(Decode(u"\U00010000\U0010FFFF"), "\xF0\x90\x80\x80\xF4\x8F\xBF\xBF");
	EQUAL(Decode(std::u16string(1, char16_t(0))), string(1, '\0'));
	// unpaired surrogates
	EQUAL(Decode({char16_t(0xD83D)}), "\xEF\xBF\xBD");
	EQUAL(Decode({char16_t(0xDE00)}), "\xEF\xBF\xBD");
	EQUAL(Decode({char16_t(0xD83D), u'x'}), "\xEF\xBF\xBDx");
	EQUAL(Decode({char16_t(0xD83D), char16_t(0xD83D), char16_t(0xDE00)}), "\xEF\xBF\xBD\xF0\x9F\x98\x80");
	EQUAL(Decode({char16_t(0xDE00), char16_t(0xD83D)}), "\xEF\xBF\xBD\xEF\xBF\xBD");
}

//===--------------------------------------------------------------------===//
// Connection strings
//===--------------------------------------------------------------------===//
static void TestOptions() {
	auto options = FourdOptions::Parse("");
	EQUAL(options.Display(), "localhost:19812");
	CHECK(options.connect_timeout == 30 && options.read_timeout == 0 && !options.page_size.IsValid());

	options = FourdOptions::Parse(" host = db.example.com  PORT=19836 user='a b' password='it\\'s = \\\\ here' "
	                              "sslmode=Verify-Full page_size=7 ssl_cert=c.pem");
	EQUAL(options.Display(), "db.example.com:19836");
	EQUAL(options.user, "a b");
	EQUAL(options.password, "it's = \\ here");
	EQUAL(options.ssl_key, "c.pem");
	CHECK(options.ssl_mode == 4 && options.page_size.GetIndex() == 7);
	EQUAL(FourdOptions::Parse("host=::1").Display(), "[::1]:19812");

	KeyValueSecret secret({}, Identifier("fourd"), Identifier("config"), Identifier("s"));
	secret.secret_map[Identifier("host")] = Value("secret-host");
	secret.secret_map[Identifier("password")] = Value("from-secret");
	options = FourdOptions::Parse("host=here", &secret);
	EQUAL(options.host + "/" + options.password, "here/from-secret");

	// what is wrong is said without repeating what may be part of a password
	const char *bad[] = {"password=hunter two2",
	                     "password='hunter2",
	                     "password=hunter two=2",
	                     "port=hunter2",
	                     "port=0",
	                     "port=65536",
	                     "port=",
	                     "connect_timeout=0",
	                     "sslmode=hunter2",
	                     "image_types='hunter2\r\nX:1'",
	                     "host=",
	                     "read_timeout=-1",
	                     "port=99999999999999999999"};
	for (auto text : bad) {
		auto error = Error([&]() { FourdOptions::Parse(text); });
		CHECK(error != "no error");
		CHECK(error.find("hunter") == string::npos && error.find("two") == string::npos);
	}
}

//===--------------------------------------------------------------------===//
// fourd_query
//===--------------------------------------------------------------------===//
static void TestVerifySelect() {
	const char *good[] = {"SELECT 1 FROM t", " \n select* FROM t;",
	                      "-- comment\n/* and ; another */ SELECT ';' FROM [a;b]; -- end; of it",
	                      "SELECT 'it''s; fine' FROM t", "SELECT(1) FROM t"};
	const char *bad[] = {"",
	                     "DELETE FROM t",
	                     "SELECTION FROM t",
	                     "SELECT_1",
	                     "-- SELECT 1",
	                     "/* SELECT",
	                     "SELECT 1 FROM t; DELETE FROM t",
	                     "SELECT '--' FROM t; DELETE FROM t",
	                     "SELECT 'a' FROM t /* ' */; DELETE FROM t -- '",
	                     "UPDATE t SET a = (SELECT 1 FROM t)"};
	for (auto sql : good) {
		EQUAL(Error([&]() { FourdQuery::VerifySelect(sql); }), "no error");
	}
	for (auto sql : bad) {
		CHECK(Error([&]() { FourdQuery::VerifySelect(sql); }) != "no error");
	}
}

//===--------------------------------------------------------------------===//
// Filters
//===--------------------------------------------------------------------===//
static unique_ptr<Expression> Column(const string &name, LogicalType type) {
	return make_uniq<BoundColumnRefExpression>(Identifier(name), std::move(type), ColumnBinding());
}
static unique_ptr<Expression> Constant(Value value) {
	return make_uniq<BoundConstantExpression>(std::move(value));
}
static unique_ptr<Expression> Compare(ExpressionType type, const string &name, Value value) {
	auto column_type = value.type();
	return BoundComparisonExpression::Create(type, Column(name, column_type), Constant(std::move(value)));
}
static string Translate(const Expression &expr) {
	auto result = FourdFilter::Translate(expr, [](const Expression &column) {
		return column.GetExpressionType() == ExpressionType::BOUND_COLUMN_REF
		           ? "[" + column.GetName().GetIdentifierName() + "]"
		           : string();
	});
	return result.sql.empty() ? "-" : (result.exact ? "exact: " : "superset: ") + result.sql;
}
static string Translate(ExpressionType type, Value value) {
	return Translate(*Compare(type, "x", std::move(value)));
}

static constexpr auto EQ = ExpressionType::COMPARE_EQUAL;
static constexpr auto NE = ExpressionType::COMPARE_NOTEQUAL;
static constexpr auto LT = ExpressionType::COMPARE_LESSTHAN;
static constexpr auto LE = ExpressionType::COMPARE_LESSTHANOREQUALTO;
static constexpr auto GT = ExpressionType::COMPARE_GREATERTHAN;
static constexpr auto GE = ExpressionType::COMPARE_GREATERTHANOREQUALTO;

static void TestFilters() {
	EQUAL(Translate(EQ, Value::INTEGER(-5)), "exact: [x] = -5");
	EQUAL(Translate(NE, Value::SMALLINT(5)), "exact: [x] <> 5");
	EQUAL(Translate(GE, Value::BIGINT(NumericLimits<int64_t>::Minimum())), "exact: [x] >= -9223372036854775808");
	EQUAL(Translate(EQ, Value::BOOLEAN(true)), "exact: [x] = TRUE");
	EQUAL(Translate(LT, Value::BOOLEAN(true)), "-");
	EQUAL(Translate(EQ, Value(LogicalType::INTEGER)), "-"); // NULL

	// 4D's tolerance: = and the inclusive comparisons find too much, the others would find too little
	EQUAL(Translate(EQ, Value::DOUBLE(0.1)), "superset: [x] = 0.10000000000000001");
	EQUAL(Translate(GT, Value::DOUBLE(3)), "superset: [x] >= 3.0");
	EQUAL(Translate(LT, Value::DOUBLE(1e300)), "superset: [x] <= 1.0000000000000001e+300");
	EQUAL(Translate(NE, Value::DOUBLE(3)), "-");
	EQUAL(Translate(EQ, Value::DOUBLE(std::numeric_limits<double>::infinity())), "-");
	EQUAL(Translate(LE, Value::DOUBLE(std::numeric_limits<double>::quiet_NaN())), "-");

	// a date can have a time part in 4D, and an empty one is not NULL there
	auto day = Value::DATE(Date::FromDate(2024, 2, 29));
	EQUAL(Translate(EQ, day), "exact: ([x] >= '2024-02-29' AND [x] < '2024-03-01')");
	EQUAL(Translate(NE, day), "exact: ([x] >= '0001-01-01' AND ([x] < '2024-02-29' OR [x] >= '2024-03-01'))");
	EQUAL(Translate(GT, day), "exact: [x] >= '2024-03-01'");
	EQUAL(Translate(GE, day), "exact: [x] >= '2024-02-29'");
	EQUAL(Translate(LT, day), "exact: ([x] >= '0001-01-01' AND [x] < '2024-02-29')");
	EQUAL(Translate(LE, day), "exact: ([x] >= '0001-01-01' AND [x] < '2024-03-01')");
	EQUAL(Translate(EQ, Value::DATE(Date::FromDate(9999, 12, 31))), "-");
	EQUAL(Translate(EQ, Value::DATE(Date::FromDate(0, 12, 31))), "-");
	EQUAL(Translate(LT, Value::DATE(date_t::infinity())), "-");

	EQUAL(Translate(EQ, Value("it's [é]")), "superset: [x] = 'it''s [é]'");
	EQUAL(Translate(NE, Value("a")), "-");
	EQUAL(Translate(LT, Value("a")), "-");
	EQUAL(Translate(EQ, Value("a@")), "-");
	EQUAL(Translate(EQ, Value("a\nb")), "-");
	EQUAL(Translate(EQ, Value("\xEF\xBF\xBD")), "-");
	EQUAL(Translate(EQ, Value(string(256, 'a'))), "-");
	EQUAL(Translate(EQ, Value::UUID("01234567-89ab-cdef-0123-456789abcdef")),
	      "superset: [x] = '0123456789ABCDEF0123456789ABCDEF'");
	EQUAL(Translate(EQ, Value::BLOB("a")), "-");
	EQUAL(Translate(EQ, Value::INTERVAL(0, 0, 1)), "-");

	// constant first, other types, no column
	EQUAL(Translate(
	          *BoundComparisonExpression::Create(LT, Constant(Value::INTEGER(1)), Column("x", LogicalType::INTEGER))),
	      "exact: [x] > 1");
	EQUAL(Translate(*BoundComparisonExpression::Create(LT, Column("x", LogicalType::INTEGER),
	                                                   Column("y", LogicalType::INTEGER))),
	      "-");

	// AND may leave a part to DuckDB, OR may not
	auto conjunction = [](ExpressionType type, Value first, Value second) {
		return Translate(*make_uniq<BoundConjunctionExpression>(type, Compare(EQ, "x", std::move(first)),
		                                                        Compare(EQ, "y", std::move(second))));
	};
	auto AND = ExpressionType::CONJUNCTION_AND;
	auto OR = ExpressionType::CONJUNCTION_OR;
	EQUAL(conjunction(AND, Value::INTEGER(1), Value::INTEGER(2)), "exact: ([x] = 1 AND [y] = 2)");
	EQUAL(conjunction(OR, Value::INTEGER(1), Value::DOUBLE(2)), "superset: ([x] = 1 OR [y] = 2.0)");
	EQUAL(conjunction(AND, Value::INTEGER(1), Value("a@")), "superset: ([x] = 1)");
	EQUAL(conjunction(OR, Value::INTEGER(1), Value("a@")), "-");

	EQUAL(Translate(*BoundBetweenExpression::Create(Column("x", LogicalType::INTEGER), Constant(Value::INTEGER(1)),
	                                                Constant(Value::INTEGER(9)), true, false)),
	      "exact: ([x] >= 1 AND [x] < 9)");
	EQUAL(Translate(*BoundBetweenExpression::Create(Column("x", LogicalType::INTEGER), Constant(Value::INTEGER(1)),
	                                                Column("y", LogicalType::INTEGER), true, true)),
	      "superset: [x] >= 1");

	auto op = [](ExpressionType type, vector<unique_ptr<Expression>> children) {
		BoundOperatorExpression expr(type, LogicalType::BOOLEAN);
		expr.GetChildrenMutable() = std::move(children);
		return Translate(expr);
	};
	auto list = [&](const LogicalType &type, const vector<Value> &values) {
		vector<unique_ptr<Expression>> children;
		children.push_back(Column("x", type));
		for (auto &value : values) {
			children.push_back(Constant(value));
		}
		return children;
	};
	auto IN = ExpressionType::COMPARE_IN;
	EQUAL(op(IN, list(LogicalType::INTEGER, {Value::INTEGER(1), Value::INTEGER(-2)})), "exact: [x] IN (1, -2)");
	EQUAL(op(IN, list(LogicalType::INTEGER, {Value::INTEGER(1), Value(LogicalType::INTEGER)})), "-");
	EQUAL(op(IN, list(LogicalType::DATE, {day})), "exact: (([x] >= '2024-02-29' AND [x] < '2024-03-01'))");
	EQUAL(op(IN, list(LogicalType::VARCHAR, {Value("a"), Value("b")})), "superset: ([x] = 'a' OR [x] = 'b')");
	EQUAL(op(IN, list(LogicalType::VARCHAR, {Value("a"), Value("b@")})), "-");
	auto IS_NULL = ExpressionType::OPERATOR_IS_NULL;
	auto IS_NOT_NULL = ExpressionType::OPERATOR_IS_NOT_NULL;
	EQUAL(op(IS_NULL, list(LogicalType::DOUBLE, {})), "exact: [x] IS NULL");
	EQUAL(op(IS_NOT_NULL, list(LogicalType::BIGINT, {})), "exact: [x] IS NOT NULL");
	EQUAL(op(IS_NULL, list(LogicalType::DATE, {})), "exact: ([x] IS NULL OR [x] < '0001-01-01')");
	EQUAL(op(IS_NOT_NULL, list(LogicalType::DATE, {})), "exact: [x] >= '0001-01-01'");
	EQUAL(op(IS_NULL, list(LogicalType::BLOB, {})), "-");
	EQUAL(op(ExpressionType::OPERATOR_NOT, list(LogicalType::BOOLEAN, {})), "exact: [x] = FALSE");
	EQUAL(Translate(*Column("x", LogicalType::BOOLEAN)), "exact: [x] = TRUE");

	EQUAL(FourdFilter::QuoteIdentifier("order date"), "[order date]");
	CHECK(Error([]() { FourdFilter::QuoteIdentifier("a]b"); }) != "no error");
}

//===--------------------------------------------------------------------===//
// Interrupts, with a server
//===--------------------------------------------------------------------===//
static void TestInterrupt(const string &port) {
	using Clock = std::chrono::steady_clock;
	auto milliseconds = [](Clock::time_point since) {
		return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since).count();
	};
	DuckDB db(nullptr);
	db.LoadStaticExtension<FourdExtension>();
	Connection connection(db);
	auto ask = [&](const string &sql) {
		auto result = connection.Query(sql);
		if (result->HasError()) {
			return result->GetError();
		}
		auto chunk = result->Fetch();
		return chunk && chunk->size() > 0 ? chunk->GetValue(0, 0).ToString() : string();
	};
	ask("ATTACH 'host=127.0.0.1 user=Designer port=" + port + "' AS erp (TYPE fourd, READ_ONLY)");
	ask("SET fourd_page_size=1");
	const string slow = "SELECT count(a.id + b.id) FROM erp.Numbers a JOIN erp.Numbers b ON a.id = b.id";
	// the first query is slower than those that follow
	EQUAL(ask(slow), "5003");
	auto start = Clock::now();
	EQUAL(ask(slow), "5003");
	auto full = milliseconds(start);
	idx_t stopped = 0;
	idx_t late = 0;
	std::atomic<bool> answered(false);
	for (idx_t i = 0; i < 20; i++) {
		// at another moment each time: connecting, reading the catalogue, the first page, between pages
		if (i % 4 == 0) {
			ask("CALL fourd_clear_cache()");
		}
		int64_t took = 0;
		bool too_late = false;
		answered = false;
		std::thread interrupt([&]() {
			std::this_thread::sleep_for(std::chrono::milliseconds(full * int64_t(i) / 25));
			start = Clock::now();
			too_late = answered;
			connection.Interrupt();
		});
		auto answer = ask(slow);
		answered = true;
		interrupt.join();
		took = milliseconds(start);
		bool interrupted = StringUtil::Contains(answer, "INTERRUPT");
		stopped += interrupted ? 1 : 0;
		late += too_late ? 1 : 0;
		if (!interrupted && !too_late) {
			printf("interrupt %d after %d ms came to nothing: %s\n", int(i), int(full * int64_t(i) / 25),
			       answer.c_str());
		}
		Check(took < 1500, "an interrupt took " + to_string(took) + " ms", __LINE__);
		// what follows is not disturbed
		EQUAL(ask("SELECT count(*) FROM erp.Orders"), "200");
	}
	printf("%d of 20 interrupts stopped a query of %d ms, %d came after its end\n", int(stopped), int(full), int(late));
	CHECK(stopped >= 10);
}

int main(int argc, char **argv) {
	TestText();
	TestOptions();
	TestVerifySelect();
	TestFilters();
	if (argc > 1) {
		TestInterrupt(argv[1]);
	}
	printf("%d checks, %d failed\n", checks, failures);
	return failures == 0 ? 0 : 1;
}
