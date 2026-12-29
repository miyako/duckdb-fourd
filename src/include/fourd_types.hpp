//===----------------------------------------------------------------------===//
// fourd-duckdb: types and values
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#pragma once

#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"

namespace duckdb {
class FourdResult;
class Vector;

struct FourdTypes {
	//! DATA_TYPE of _USER_COLUMNS
	enum CatalogType : int64_t {
		BOOLEAN = 1,
		BYTE = 2,
		SMALLINT = 3,
		INTEGER = 4,
		INT64 = 5,
		REAL = 6,
		FLOAT = 7,
		DATE = 8,
		TIME = 9,
		VARCHAR = 10,
		PICTURE = 12,
		UUID = 13,
		TEXT = 14,
		BLOB = 18,
		OBJECT = 21
	};

	//! The type of a column of a table; INVALID if DATA_TYPE is unknown
	static LogicalType FromCatalog(int64_t data_type, bool objects_as_json);
	//! The type of a column of a result. Throws for what the client library cannot decode.
	static LogicalType FromResult(const FourdResult &result, idx_t column);

	//! Throws unless the column of the result can be stored as this type
	static void Verify(const FourdResult &result, idx_t column, const LogicalType &type);
	//! Write the next unread rows of a column into a flat vector
	static void Convert(const FourdResult &result, idx_t column, idx_t count, Vector &target);
	//! A cell of an unread row, for the catalogue
	static string GetString(const FourdResult &result, idx_t row, idx_t column);
	static int64_t GetInteger(const FourdResult &result, idx_t row, idx_t column);

	//! The length in bytes of UTF-16LE text as UTF-8. Unpaired surrogates become U+FFFD.
	static idx_t UTF8Length(const_data_ptr_t utf16, idx_t units);
	//! Write exactly UTF8Length() bytes
	static void ToUTF8(const_data_ptr_t utf16, idx_t units, char *target);
};

} // namespace duckdb
