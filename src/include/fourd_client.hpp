//===----------------------------------------------------------------------===//
// duckdb-fourd: the C library, for the two files that touch it
//
// Copyright (c) 2026 Keisuke Miyako
// SPDX-License-Identifier: MIT
//===----------------------------------------------------------------------===//
#pragma once

#include "fourd_connection.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "fourd.h"

namespace duckdb {

struct FourdResult::Impl {
	//! Freed by FourdResult, with the lock of the connection
	FOURD_RESULT *result = nullptr;
	//! Index in the buffered page of the first row that has not been read
	idx_t page_offset = 0;

	//! The cell of an unread buffered row
	const FOURD_ELEMENT &Cell(idx_t row, idx_t column) const {
		return result->elmt[(page_offset + row) * result->row_type.nbColumn + column];
	}
};

} // namespace duckdb
