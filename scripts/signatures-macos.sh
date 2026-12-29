#!/bin/bash
# Signs an extension before and after DuckDB's footer is appended, and says what codesign and DuckDB think of it.
#
#   scripts/signatures-macos.sh fourd.duckdb_extension
#
# Uses an ad-hoc signature, whose checks of the file are those of a Developer ID. Nothing is changed or published.
set -uo pipefail
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
size=$(stat -f%z "$1")
# DuckDB's footer: a WebAssembly section header, 256 bytes of metadata and 256 bytes for DuckDB's signature
footer=534

report() {
	codesign --verify --strict "$2" 2>/dev/null && valid="valid" || valid="NOT valid"
	python3 -c "import duckdb, sys; duckdb.connect(config={'allow_unsigned_extensions': True}).load_extension(sys.argv[1])" \
		"$2" 2>/dev/null && loads="loads" || loads="does NOT load"
	echo "$1: signature $valid, $loads"
}
mkdir "$work/bare" "$work/before" "$work/after"
head -c $((size - footer)) "$1" >"$work/bare/fourd.duckdb_extension"
codesign --force --sign - "$work/bare/fourd.duckdb_extension" 2>/dev/null
report "signed, no footer" "$work/bare/fourd.duckdb_extension"
{ cat "$work/bare/fourd.duckdb_extension"; tail -c $footer "$1"; } >"$work/before/fourd.duckdb_extension"
report "signed, then footer" "$work/before/fourd.duckdb_extension"
cp "$1" "$work/after/fourd.duckdb_extension"
codesign --force --sign - "$work/after/fourd.duckdb_extension" 2>/dev/null || echo "codesign refuses the file with a footer"
report "footer, then signed" "$work/after/fourd.duckdb_extension"
