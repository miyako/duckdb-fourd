# fourd-duckdb: query 4D from DuckDB

Status: specification for 0.1.0. Live test port: **19836**.

## 1. Why

4D's SQL is made for applications. It has no window functions, no derived tables, no Parquet. DuckDB has all of that and reads other databases through `ATTACH`. With this extension a 4D database becomes a DuckDB schema:

```sql
LOAD fourd;
ATTACH 'host=db.example.com user=reports sslmode=verify_full' AS erp (TYPE fourd, READ_ONLY);

SELECT city, sum(total), rank() OVER (ORDER BY sum(total) DESC)
FROM erp.Orders JOIN erp.Customers USING (customer_id)
GROUP BY city;

COPY (FROM erp.Orders) TO 'orders.parquet';
```

It turns "how do I get my 4D data into something modern?" into one statement, joins 4D with CSV, Parquet, PostgreSQL or MySQL in the same query, and is the quickest migration and archiving tool one could build on SQLlib_4D. No DuckDB extension for 4D was found.

First users: an analyst who gets a nightly Parquet export; a 4D developer who moves a database elsewhere.

## 2. Scope

In 0.1: **read only**. `ATTACH`, catalogue, table scans with projection, filter and limit pushdown, a raw query function, secrets.

Not in 0.1: INSERT, UPDATE, DELETE and DDL on 4D (refused with an error: DuckDB itself refuses most of them on a read-only database, the extension the rest), consistent snapshots over several tables, WebAssembly, use in the browser, DuckDB versions other than the current stable one.

## 3. Architecture

C++ from DuckDB's official extension template, as the community repository expects, with SQLlib_4D compiled in and OpenSSL through vcpkg.

```
fourd_extension.cpp     registration, settings, secret type
fourd_storage.cpp       StorageExtension: attach, transaction manager
fourd_catalog.cpp       catalogue, schema "main", table entries, cache
fourd_scan.cpp          table function: bind, init, scan, pushdown, progress
fourd_query.cpp         fourd_query(); fourd_execute() is NOT provided
fourd_connection.cpp    pool of FOURD connections, options, errors
fourd_types.cpp         mapping, page -> DataChunk
fourd_filter.cpp        expression -> 4D SQL
```

DuckDB's internal C++ interfaces change with each version. Pin the version, keep the uses of internals in few files, and look at how the official `postgres`, `mysql` and `sqlite` extensions solve the same thing; study them, do not copy without their notice.

## 4. Interface

- `ATTACH '<key=value …>' AS name (TYPE fourd, READ_ONLY)`; keys as in appendix A.2, in libpq's style. Without `READ_ONLY` it still attaches read only and says so once.
- `CREATE SECRET (TYPE fourd, HOST …, PORT …, USER …, PASSWORD …, SSLMODE …)`; the password is redacted in `duckdb_secrets()`. The connection string's values win over the secret's.
- `fourd_scan('<connection>', 'Table')` for one table without attaching.
- `fourd_query('name', 'SELECT …')` sends the text to 4D unchanged. Read only by contract: it accepts one statement that begins with SELECT.
- `CALL fourd_clear_cache()` forgets the catalogue.
- Settings: `fourd_page_size` (default 2048, a DuckDB vector), `fourd_pushdown` (on), `fourd_connection_limit` (4), `fourd_debug_show_queries`.

## 5. Types

| 4D | DuckDB |
| --- | --- |
| Boolean | BOOLEAN |
| Integer / Long / 64 bits | SMALLINT / INTEGER / BIGINT |
| BYTE (SQL only) | TINYINT |
| Real | DOUBLE |
| Alpha, Text | VARCHAR |
| UUID | UUID; the catalogue tells them apart (DATA_TYPE 13). `fourd_query` has no catalogue and returns the 32 digits as VARCHAR |
| Date | DATE; TIMESTAMP is not offered, and a time part is dropped with a documented note. An empty date is NULL |
| Time | INTERVAL, as it may exceed 24 h |
| BLOB, Picture | BLOB |
| Object | JSON, by adding `CAST(col AS VARCHAR)` to the generated query; if the cast fails, BLOB. Tried once per database, not per table: it depends on the version of 4D, not on the data |

Text goes from UTF-16LE to UTF-8 in the scan; unpaired surrogates become U+FFFD, because DuckDB requires valid UTF-8.

## 6. Pushdown

Wrong rows are worse than slow ones: a filter is sent to 4D only when both sides mean exactly the same, and DuckDB applies it again unless that is proven unnecessary.

- Projection: always; `count(*)` alone reads the smallest column.
- Filters: `=, <>, <, <=, >, >=, IS [NOT] NULL, IN` on integers, booleans and dates, joined with AND and OR, are exact and are not repeated by DuckDB.
- **Reals**: 4D compares them with a tolerance. `=`, `>=` and `<=` find at least what DuckDB finds; `<` and `>` can find less, so they are sent as `<=` and `>=`; `<>` is not sent. DuckDB always filters again.
- **Dates** can have a time part, `IN` on dates finds nothing in 4D 21.2, and an empty date is not NULL there but sorts before 0001-01-01. Every filter on dates is therefore written as a range of whole days, and an empty date never matches, as it is NULL in DuckDB.
- Times are not pushed: comparing with `'24:00:00'` is an error (1505). Text and BLOB `IS NULL` are left to DuckDB.
- **Text comparisons**: 4D's `=` on text ignores case and accents by its collation, and `@` can act as a wildcard, while DuckDB compares bytes. In the fixture `=` turned out to be exact in case, accents and wildcards; that is probably a setting of the database, so nothing relies on it. As 4D can return more rows than DuckDB keeps, equality may be pushed and filtered again, but `<>` and ranges on text must not be. Values that contain `@` are not pushed.
- `LIMIT` only when no filter stays behind in DuckDB. `OFFSET` is not pushed, because 4D answers an offset past the end with error 1001; `LIMIT n OFFSET m` is sent as `LIMIT n+m`. `ORDER BY … LIMIT` is not pushed, because collations differ.
- Values are written as literals by one tested function, or bound as parameters. `EXPLAIN` shows the SQL that goes to 4D.

Property test: for thousands of random filters the result with `fourd_pushdown` on equals that with it off.

Parallelism: one connection per scan. Several tables of one query scan in parallel, up to the limit. Splitting one table by key ranges is left to a later version, as rows could change in between.

An interrupted query stops between pages, and closes the socket if 4D does not answer.

## 7. Transactions

DuckDB's transaction on an attached 4D maps to nothing on the 4D side in 0.1: each scan sees committed data at its own time. This is in the documentation in bold.

Tried on 4D 21.2 (2026-12): **a 4D transaction does not give a stable view**, so there is nothing to propose for 0.2. After `START TRANSACTION`, a second session's UPDATE and DELETE were not held up by the records the first had read, and the first session's next SELECT showed them. Even one open result is not a snapshot: 4D picks the records when the statement runs and reads them when their page is fetched. A record changed meanwhile arrives with the new values; at one deleted meanwhile the reply ends with row status `0xFF` and error 1220. SQLlib_4D 2.0.1 recognises it: the query fails with that error, and the connection stays usable. (2.0.0 did not, and it looked like a lost connection.) A stable export needs a copy of the data file, or a time when nobody writes.

## 8. Tests

DuckDB's `sqllogictest` files, with the replay server started by a small helper. The test runner lets doubles differ by 1 %, so they are compared as text. As replay is exact, scans in replay tests run with one thread. C++ unit tests for filters and types. The live run includes the property test of section 6 and an export of every type to Parquet and back.

Building DuckDB is heavy: on the owner's machine use at most 4 parallel jobs, and ccache.

## 9. Distribution

DuckDB loads only extensions signed by DuckDB, or by the community repository, unless it is started with `-unsigned`. The real way to users is therefore a pull request to `duckdb/community-extensions` with `description.yml`, after which `INSTALL fourd FROM community` works. That submission is the owner's decision; prepare the file and test it with DuckDB's CI tools. The DuckDB signature is appended to the file, so test whether Apple's and Microsoft's signatures can coexist with it, and write down the result; where they cannot, the community repository is the only published channel.

### Signatures

DuckDB reads 534 bytes at the very end of the file: a header, its metadata and its own signature. Tested with `scripts/signatures-macos.sh` and `scripts/signatures-windows.ps1` (workflow `signatures.yml`):

| | macOS, `codesign --verify --strict` | Windows, `Get-AuthenticodeSignature` |
| --- | --- | --- |
| Signed, no footer | valid; DuckDB does not load it | `Valid`; DuckDB does not load it |
| Signed, then DuckDB's footer appended | not valid ("main executable failed strict validation"); loads | `NotSigned`; loads |
| Footer first, then signed | `codesign` refuses the file | `Valid`; DuckDB does not load it, as the footer is no longer at the end |

So **no file can carry both**, and the community repository is the only channel for binaries. `release.yml` tags a version and publishes its notes, without files. Neither Apple secrets nor an entry in the Windows signing policy are needed.

## 10. Milestones

1. Template builds with SQLlib_4D; `fourd_query` returns all types.
2. `ATTACH`, catalogue, projection, secrets.
3. Filter and limit pushdown with the property test, cancel, progress.
4. Five platforms, documentation with export and migration recipes, `description.yml`, 0.1.0.

Accepted when: the example at the top runs against the live fixture; the property test finds no difference; an export of all types to Parquet equals what PDO_4D reads.

---

# Appendix A. Rules shared by all SQLlib_4D siblings

## A.1 Foundation

- Built on [SQLlib_4D](https://github.com/miyako/SQLlib_4D) (`lib4d_sql`, C, multi-licensed, used under BSD), as a git submodule at `third_party/SQLlib_4D`, pinned to a release tag. Now at **v2.0.2**, which connects safely in a process with 1,024 or more open files. Since v2.0.1 `fourd_free_result` changes a list on the connection and may talk to the server, so freeing a result needs the connection's lock too. Nothing in the submodule is edited here; defects go upstream.
- `FOURD_OPTIONS` (host, TLS, page size, protocol version) and the public `FOURD_API` functions in `lib4d_sql/fourd.h` are the only interface used, wherever that is enough. Where it is not, isolate the use of internals in one file and list it in the README's developer section.
- The library is linked statically into the binary. Only the entry points the host needs are exported (macOS `-exported_symbol`, Linux version script, Windows `.def`), so that names never clash with other modules in the process.
- A connection is not thread safe. The binding serialises calls on one connection, and never holds a runtime-wide lock (GIL and the like) while waiting for the network.
- New code is written from scratch under the MIT licence, "Copyright (c) 2026 Keisuke Miyako". Code is not copied from other drivers. `THIRD_PARTY_NOTICES.md` covers SQLlib_4D and, in binaries, OpenSSL.
- [PDO_4D](https://github.com/miyako/PDO_4D) (MIT, same owner) is the reference implementation for behaviour, tests, build scripts and release workflow. Read it first; its solutions may be reused.

## A.2 Connection settings, the same in every sibling

| Setting | Default | Meaning |
| --- | --- | --- |
| host, port | `localhost`, `19812` | |
| user, password | | |
| connect timeout | 30 s | Covers TCP, TLS and LOGIN |
| read timeout | 0 = none | Longest wait for one answer |
| page size | 100 | Rows per FETCH-RESULT |
| image types | empty | Formats wanted for pictures; empty = as stored |
| sslmode | `disabled` | `disabled`, `preferred`, `required`, `verify_ca`, `verify_full` |
| ssl ca / cert / key / hostname | | PEM paths; name expected in the certificate |

The documentation states plainly that password and data travel unencrypted unless `sslmode` says otherwise, and that only `verify_full` proves the server's identity. Secrets never appear in error messages, logs, or a connection's printed form.

## A.3 What is known about 4D

From PDO_4D (tested against 4D 21.2) and tabularis-4d. Confirm each point against the live fixture when the project first depends on it, and correct this file where 4D disagrees.

**SQL**

- Identifiers are quoted with brackets: `[order date]`. Double quotes and backticks are errors. Strings use single quotes, doubled inside; a backslash is an ordinary character.
- Column names come back in capitals, unless `*` or an alias is used: `SELECT name AS [name]`.
- `SELECT … LIMIT n OFFSET m` works. Derived tables (`FROM (SELECT …)`) cannot be parsed. Joins, subqueries in predicates, views and `CAST` exist. Probe anything else before relying on it, and record the result in the repository.
- Placeholders are `?`. A scanner that rewrites named ones has to skip strings, `[names]`, `--` and `/* */` comments.
- One statement per request. No generated-key retrieval: there is no equivalent of last insert id.
- `COUNT(*)` can be NULL instead of 0 when nothing matches.
- An empty Text, BLOB, Picture or Object is stored as NULL, an empty Alpha is not. A Real that is not a number is stored as NULL.
- Several statements in one request run, but only the last one's result comes back.
- A row error after the first page, such as a division by zero in the select list, crashes the 4D 21.2 server (found by fourd-dotnet).
- Transactions: `START TRANSACTION`, `COMMIT TRANSACTION`, `ROLLBACK TRANSACTION`. Isolation levels cannot be chosen. A server has one database; there is no `USE`.
- If the first record a table ever had is read inside the transaction that added it, and then rolled back, 4D cannot read the table (error 1220) until another record is added (21.2, 21.3 LTS, 21 R5). Without the read it is fine.
- A `UNIQUE` column in a table without a primary key rejects every insert with 1248; `PRIMARY KEY` works.
- DDL locks the schema: parallel DDL fails with 1208 or 1167.

**Values**

| 4D | Wire type | Notes |
| --- | --- | --- |
| Boolean | `VK_BOOLEAN` | |
| Integer, Long Integer | `VK_BYTE`, `VK_WORD`, `VK_LONG` | |
| Integer 64 bits | `VK_LONG8` | |
| Real | `VK_REAL` | IEEE double; there is no exact decimal |
| Alpha, Text, UUID | `VK_STRING`, `VK_TEXT` | UTF-16LE from the library, with a length in code units |
| Date | `VK_TIME` in the library's naming | Has a time part, normally zero. A zero date (year, month and day 0) is 4D's empty date |
| Time | `VK_DURATION` | Milliseconds; may exceed 24 h |
| BLOB, Picture | `VK_BLOB`, `VK_IMAGE` | Bytes. A picture whose format is not requested arrives as NULL |
| Object | `VK_BLOB_OBJ` | 4D's own binary encoding; `CAST(field AS VARCHAR)` gives JSON |
| (float) | `VK_FLOAT` | Not decoded; report it as unsupported and suggest a CAST |

**Parameters**

- NULL has to be sent with a type 4D accepts in that place; `WHERE x = NULL` is not a match, as in all SQL.
- 4D does not convert between text and numbers (1108, 1111, 1124). A typed host language sends native types and leaves it at that. A driver that receives everything as text retries with the other type, as PDO_4D does.
- `IMAGE` and object values cannot be bound. Dates and times are bound as text (`2024-02-29`, `08:30:00`) or as `VK_TIMESTAMP`; test both against 4D and use the one that works everywhere.

**Catalogue**

- `_USER_TABLES(TABLE_NAME, TEMPORARY, …)`, `_USER_VIEWS(VIEW_NAME, …)`
- `_USER_COLUMNS(TABLE_NAME, COLUMN_NAME, DATA_TYPE, DATA_LENGTH, NULLABLE, AUTOINCREMENT, AUTOGENERATE, COLUMN_ID)`; DATA_TYPE is 1 BOOLEAN, 2 BYTE, 3 SMALLINT, 4 INT, 5 INT64, 6 REAL, 7 FLOAT, 8 DATE, 9 TIME, 10 VARCHAR, 12 PICTURE, 13 UUID, 14 TEXT, 18 BLOB, 21 OBJECT
- `_USER_CONSTRAINTS(CONSTRAINT_ID, CONSTRAINT_NAME, CONSTRAINT_TYPE, TABLE_NAME, RELATED_TABLE_NAME, DELETE_RULE)`; type P primary, R foreign
- `_USER_CONS_COLUMNS(CONSTRAINT_ID, TABLE_NAME, COLUMN_NAME, COLUMN_POSITION, RELATED_COLUMN_NAME)`
- `_USER_INDEXES(INDEX_ID, INDEX_NAME, TABLE_NAME, UNIQUENESS)`, `_USER_IND_COLUMNS(INDEX_ID, TABLE_NAME, COLUMN_NAME, COLUMN_POSITION)`

**Errors.** The server's text is mostly "Failed to execute statement."; the number tells failures apart. Messages say what the number means. The library's own SQLSTATEs are partly PostgreSQL's; use the standard ones below.

| 4D | SQLSTATE | Meaning |
| --- | --- | --- |
| 1101 / 1102 | 42S02 / 42S22 | No such table / column |
| 1105 | 28000 at login; alias clash (42000) in a statement | |
| 1108, 1111, 1124 | HY004, HY105, HY004 | Incompatible types |
| 1110 | 07002 | Wrong number of parameters |
| 1113 | 22012 | Division by zero |
| 1134 | 23000 | Column does not allow NULL |
| 1136 | 42S01 | Table exists |
| 1203 | HYC00 | Not implemented by 4D |
| 1214 | 22003 | Out of range |
| 1248 | 23000 | Duplicate value |
| 1301 | 42000 | Syntax error, often a reserved word that needs brackets |
| none (library −1) | 08001 / 08S01 | Cannot connect / connection lost. After 08S01 the connection is unusable |

## A.4 Tests

- **Replay.** The suite runs without 4D: recorded conversations with a real 4D are played back byte for byte, and the client must send exactly what it sent then. `tests/server.php` and `tests/recordings/` in PDO_4D define the format; port the player to the project's own language. Recording is a documented switch.
- **Live.** A 4D fixture (project, headless server) is copied from PDO_4D's `tests/fixture/`, with this project's own port (see the front page). tool4d has no SQL server; the full application is at `/Applications/4D 21.2/`. Live tests run one at a time.
- Every type both ways, NULL, empty and zero values, non-BMP text, 1 MB BLOBs, results over several pages, several open results, errors of each class, a server that hangs up or never answers, TLS in every mode with a good, a wrong and an expired certificate.
- Native code also runs under ASan and UBSan, and a loop of some thousand queries shows stable memory.

## A.5 Repository, CI and release

- Public repository `miyako/fourd-duckdb`, default branch `main`, MIT. Files: `README.md`, `CHANGELOG.md`, `LICENSE`, `THIRD_PARTY_NOTICES.md`, `SPEC.md` (this file, kept true as decisions change), `.github/workflows/`.
- README: what it is in two sentences, a complete example, install, settings, types, what differs in 4D's SQL, errors, limits, developing. Plain words, no claims that a test does not back.
- GitHub Actions pinned by commit SHA, `permissions: contents: read` by default, checkouts without persisted credentials. Pull requests run the replay suite on macOS arm64 and x86_64 (which DuckDB builds only on request, `opt_in_archs`, and does not test itself), Windows x64, Linux x86_64 and arm64.
- macOS arm64 runners are scarce: one job per architecture that builds everything in turn, and older runs of a pull request are cancelled.
- macOS deployment target 13.0 (DuckDB's own build sets 11.0); Linux binaries built against glibc 2.28 where the toolchain allows (manylinux_2_28), otherwise the floor is stated.
- **Signing.** (Does not apply here, see section 9: this project publishes no binaries itself.) Published binaries are signed: macOS with Developer ID, hardened runtime and notarisation; Windows through `miyako/4d-windows-signing`. This needs Apple secrets in the new repository (the same six names as in PDO_4D) and an entry in the signing policy, both of which only the owner can grant. The release workflow is manual, checks for them, and fails before it publishes anything unsigned.
- The version lives in one place. 0.x until the owner calls it 1.0.0.
- Registries (PyPI, NuGet, npm, Maven Central, the DuckDB community repository) need the owner's accounts. The workflow is prepared; publishing there is the owner's step.
