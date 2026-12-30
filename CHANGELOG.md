# Changelog

## 0.1.0

First version, for DuckDB 2.0.1, on top of [SQLlib_4D](https://github.com/miyako/SQLlib_4D) 2.0.2. Tested with
4D 21.2.

- `ATTACH … (TYPE fourd)` shows the tables and views of a 4D database, read only.
- Filters on integers, booleans, dates, Reals, UUIDs and text, and `LIMIT`, are sent to 4D where that cannot change the
  result.
- `fourd_scan`, `fourd_query` and `fourd_clear_cache`.
- Secrets of type `fourd`; TLS with optional verification of the server's certificate.
- Timeouts, and queries that can be interrupted.
- A record that is deleted while its result is read gives 4D's error 1220, and the connection stays usable.
