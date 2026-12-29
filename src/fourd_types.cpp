//===----------------------------------------------------------------------===//
// duckdb-fourd: types and values
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#include "fourd_client.hpp"
#include "fourd_types.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"

namespace duckdb {

LogicalType FourdTypes::FromCatalog(int64_t data_type, bool objects_as_json) {
	switch (data_type) {
	case BOOLEAN:
		return LogicalType::BOOLEAN;
	case BYTE:
		return LogicalType::TINYINT;
	case SMALLINT:
		return LogicalType::SMALLINT;
	case INTEGER:
		return LogicalType::INTEGER;
	case INT64:
		return LogicalType::BIGINT;
	case REAL:
	case FLOAT:
		return LogicalType::DOUBLE;
	case DATE:
		return LogicalType::DATE;
	case TIME:
		return LogicalType::INTERVAL;
	case VARCHAR:
	case TEXT:
		return LogicalType::VARCHAR;
	case UUID:
		return LogicalType::UUID;
	case PICTURE:
	case BLOB:
		return LogicalType::BLOB;
	case OBJECT:
		return objects_as_json ? LogicalType::JSON() : LogicalType::BLOB;
	default:
		return LogicalType::INVALID;
	}
}

LogicalType FourdTypes::FromResult(const FourdResult &result, idx_t column) {
	auto type = result.GetImpl().result->row_type.Column[column].type;
	switch (type) {
	case VK_BOOLEAN:
		return LogicalType::BOOLEAN;
	case VK_BYTE:
		return LogicalType::TINYINT;
	case VK_WORD:
		return LogicalType::SMALLINT;
	case VK_LONG:
		return LogicalType::INTEGER;
	case VK_LONG8:
		return LogicalType::BIGINT;
	case VK_REAL:
		return LogicalType::DOUBLE;
	case VK_TIME:
	case VK_TIMESTAMP:
		return LogicalType::DATE;
	case VK_DURATION:
		return LogicalType::INTERVAL;
	case VK_TEXT:
	case VK_STRING:
		return LogicalType::VARCHAR;
	case VK_BLOB:
	case VK_IMAGE:
	case VK_BLOB_OBJ:
		return LogicalType::BLOB;
	default:
		throw NotImplementedException("Column \"%s\" has the 4D type %s, which cannot be read. Use CAST in the "
		                              "SELECT, for example CAST([column] AS VARCHAR)",
		                              result.ColumnName(column), stringFromType(type));
	}
}

void FourdTypes::Verify(const FourdResult &result, idx_t column, const LogicalType &type) {
	auto actual = FromResult(result, column);
	if (actual.id() == type.id() || (type.id() == LogicalTypeId::UUID && actual.id() == LogicalTypeId::VARCHAR)) {
		return;
	}
	throw InvalidInputException("4D sent column \"%s\" as %s where %s was expected. If the structure of the database "
	                            "has changed, run CALL fourd_clear_cache()",
	                            result.ColumnName(column), actual.ToString(), type.ToString());
}

//===--------------------------------------------------------------------===//
// Text
//===--------------------------------------------------------------------===//
static inline uint32_t NextCodePoint(const_data_ptr_t utf16, idx_t units, idx_t &pos) {
	auto unit = [&](idx_t i) {
		return uint32_t(utf16[i * 2]) | (uint32_t(utf16[i * 2 + 1]) << 8);
	};
	auto code = unit(pos++);
	if (code < 0xD800 || code > 0xDFFF) {
		return code;
	}
	if (code <= 0xDBFF && pos < units) {
		auto low = unit(pos);
		if (low >= 0xDC00 && low <= 0xDFFF) {
			pos++;
			return 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
		}
	}
	return 0xFFFD;
}

idx_t FourdTypes::UTF8Length(const_data_ptr_t utf16, idx_t units) {
	idx_t length = 0;
	for (idx_t pos = 0; pos < units;) {
		auto code = NextCodePoint(utf16, units, pos);
		length += code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
	}
	return length;
}

void FourdTypes::ToUTF8(const_data_ptr_t utf16, idx_t units, char *target) {
	for (idx_t pos = 0; pos < units;) {
		auto code = NextCodePoint(utf16, units, pos);
		if (code < 0x80) {
			*target++ = char(code);
		} else if (code < 0x800) {
			*target++ = char(0xC0 | (code >> 6));
			*target++ = char(0x80 | (code & 0x3F));
		} else if (code < 0x10000) {
			*target++ = char(0xE0 | (code >> 12));
			*target++ = char(0x80 | ((code >> 6) & 0x3F));
			*target++ = char(0x80 | (code & 0x3F));
		} else {
			*target++ = char(0xF0 | (code >> 18));
			*target++ = char(0x80 | ((code >> 12) & 0x3F));
			*target++ = char(0x80 | ((code >> 6) & 0x3F));
			*target++ = char(0x80 | (code & 0x3F));
		}
	}
}

string FourdTypes::GetString(const FourdResult &result, idx_t row, idx_t column) {
	auto &cell = result.GetImpl().Cell(row, column);
	if (cell.null || (cell.type != VK_TEXT && cell.type != VK_STRING)) {
		return string();
	}
	auto &text = *static_cast<const FOURD_STRING *>(cell.pValue);
	string value(UTF8Length(text.data, idx_t(text.length)), '\0');
	ToUTF8(text.data, idx_t(text.length), &value[0]);
	return value;
}

int64_t FourdTypes::GetInteger(const FourdResult &result, idx_t row, idx_t column) {
	auto &cell = result.GetImpl().Cell(row, column);
	if (cell.null) {
		return 0;
	}
	switch (cell.type) {
	case VK_BOOLEAN:
	case VK_BYTE:
	case VK_WORD:
		return *static_cast<const int16_t *>(cell.pValue);
	case VK_LONG:
		return *static_cast<const int32_t *>(cell.pValue);
	case VK_LONG8:
		return *static_cast<const int64_t *>(cell.pValue);
	default:
		return 0;
	}
}

//===--------------------------------------------------------------------===//
// Columns
//===--------------------------------------------------------------------===//
template <class WIRE, class T, class OP>
static void ConvertCells(const FourdResult &result, idx_t column, idx_t count, Vector &target, OP convert) {
	auto &impl = result.GetImpl();
	auto data = FlatVector::GetDataMutable<T>(target);
	for (idx_t row = 0; row < count; row++) {
		auto &cell = impl.Cell(row, column);
		if (cell.null || !cell.pValue || !convert(*static_cast<const WIRE *>(cell.pValue), data[row])) {
			FlatVector::SetNull(target, row, true);
		}
	}
}

template <class WIRE, class T>
static void ConvertNumbers(const FourdResult &result, idx_t column, idx_t count, Vector &target) {
	ConvertCells<WIRE, T>(result, column, count, target, [](const WIRE &value, T &output) {
		output = T(value);
		return true;
	});
}

void FourdTypes::Convert(const FourdResult &result, idx_t column, idx_t count, Vector &target) {
	switch (target.GetType().id()) {
	case LogicalTypeId::BOOLEAN:
		ConvertCells<FOURD_BOOLEAN, bool>(result, column, count, target, [](FOURD_BOOLEAN value, bool &output) {
			output = value != 0;
			return true;
		});
		break;
	case LogicalTypeId::TINYINT:
		ConvertNumbers<FOURD_BYTE, int8_t>(result, column, count, target);
		break;
	case LogicalTypeId::SMALLINT:
		ConvertNumbers<FOURD_WORD, int16_t>(result, column, count, target);
		break;
	case LogicalTypeId::INTEGER:
		ConvertNumbers<FOURD_LONG, int32_t>(result, column, count, target);
		break;
	case LogicalTypeId::BIGINT:
		ConvertNumbers<FOURD_LONG8, int64_t>(result, column, count, target);
		break;
	case LogicalTypeId::DOUBLE:
		ConvertNumbers<FOURD_REAL, double>(result, column, count, target);
		break;
	case LogicalTypeId::DATE:
		ConvertCells<FOURD_TIMESTAMP, date_t>(
		    result, column, count, target, [&](const FOURD_TIMESTAMP &value, date_t &output) {
			    // the time part is dropped; 4D's empty date is all zero
			    if (value.year == 0 && value.mounth == 0 && value.day == 0) {
				    return false;
			    }
			    if (!Date::TryFromDate(value.year, value.mounth, value.day, output)) {
				    throw InvalidInputException("4D sent an impossible date in column \"%s\": %d-%d-%d",
				                                result.ColumnName(column), int(value.year), int(value.mounth),
				                                int(value.day));
			    }
			    return true;
		    });
		break;
	case LogicalTypeId::INTERVAL:
		ConvertCells<FOURD_DURATION, interval_t>(result, column, count, target,
		                                         [](const FOURD_DURATION &value, interval_t &output) {
			                                         output.months = 0;
			                                         output.days = 0;
			                                         output.micros = value * Interval::MICROS_PER_MSEC;
			                                         return true;
		                                         });
		break;
	case LogicalTypeId::VARCHAR:
		ConvertCells<FOURD_STRING, string_t>(
		    result, column, count, target, [&](const FOURD_STRING &value, string_t &output) {
			    auto units = idx_t(value.length);
			    output = StringVector::EmptyString(target, UTF8Length(value.data, units));
			    ToUTF8(value.data, units, output.GetDataWriteable());
			    output.Finalize();
			    return true;
		    });
		break;
	case LogicalTypeId::UUID:
		ConvertCells<FOURD_STRING, hugeint_t>(
		    result, column, count, target, [&](const FOURD_STRING &value, hugeint_t &output) {
			    if (value.length == 0) {
				    return false;
			    }
			    string text(UTF8Length(value.data, idx_t(value.length)), '\0');
			    ToUTF8(value.data, idx_t(value.length), &text[0]);
			    if (!UUID::FromString(text, output)) {
				    throw InvalidInputException("4D sent a value that is not a UUID in column \"%s\"",
				                                result.ColumnName(column));
			    }
			    return true;
		    });
		break;
	case LogicalTypeId::BLOB:
		ConvertCells<FOURD_BLOB, string_t>(
		    result, column, count, target, [&](const FOURD_BLOB &value, string_t &output) {
			    output =
			        StringVector::AddStringOrBlob(target, static_cast<const char *>(value.data), idx_t(value.length));
			    return true;
		    });
		break;
	default:
		throw InternalException("duckdb-fourd: no conversion to %s", target.GetType().ToString());
	}
}

} // namespace duckdb
