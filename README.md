# fourd-duckdb

A [DuckDB](https://duckdb.org) extension that attaches [4D](https://www.4d.com) databases, through the SQL server
built into 4D. DuckDB then queries 4D's tables like its own, joins them with anything else it reads, and exports them;
it never writes to 4D.

```sql
LOAD fourd;
ATTACH 'host=db.example.com user=reports password=secret sslmode=verify_full' AS erp (TYPE fourd, READ_ONLY);

SELECT city, sum(total), rank() OVER (ORDER BY sum(total) DESC)
FROM erp.Orders JOIN erp.Customers USING (customer_id)
GROUP BY city;

COPY (FROM erp.Orders) TO 'orders.parquet';
```

4D's own SQL has no window functions, no derived tables and no Parquet. Here DuckDB does that work, and 4D only sends
rows.

## Installing

The extension is for DuckDB 2.0.1 on macOS (Apple silicon and Intel), Windows x64 and Linux (x86_64 and arm64, glibc
2.28 or later). **It is not in DuckDB's community repository yet.** Once it is, this installs it:

```sql
INSTALL fourd FROM community;
```

Until then, [build it](#developing). DuckDB loads only extensions that DuckDB or the community repository signed. For
your own build start DuckDB with `duckdb -unsigned`, which switches that check off for *every* extension, so do it only
where you know what you load.

On the 4D side, start the SQL server (*Run > Start SQL Server*, or at startup in the database settings) and allow the
user to connect. A user who may only read is enough.

## Connecting

The text after `ATTACH` holds `key=value` pairs separated by spaces, as in PostgreSQL's libpq. Values with spaces go in
single quotes, doubled because they are inside a SQL string: `password=''two words''`. A backslash makes the next
character ordinary.

| Key | Default | |
| --- | --- | --- |
| `host` | `localhost` | |
| `port` | `19812` | |
| `user`, `password` | | |
| `connect_timeout` | `30` | Seconds, for TCP, TLS and login together; TCP alone may take as long for each address of the host |
| `read_timeout` | `0` | Seconds to wait for an answer; 0 waits forever |
| `page_size` | | Rows fetched at a time; `fourd_page_size` if not given |
| `image_types` | | Formats wanted for pictures, such as `'png jpg'`. 4D returns NULL for a picture stored in none of them. By default pictures come as they are stored |
| `sslmode` | `disabled` | `disabled`, `preferred`, `required`, `verify_ca` or `verify_full`; libpq's spellings work too |
| `ssl_ca`, `ssl_cert`, `ssl_key` | | PEM files |
| `ssl_hostname` | the host | Name expected in the certificate |

**Unless `sslmode` says otherwise, the password and all data travel unencrypted.** `preferred` falls back to an
unencrypted connection, `required` encrypts but accepts any certificate, and `verify_ca` accepts any certificate of the
authority. Only `verify_full` proves that you are talking to the right server.

`READ_ONLY` is optional. Without it the database is read only all the same, and a warning says so.

### Secrets

```sql
CREATE SECRET erp_login (TYPE fourd, HOST 'db.example.com', USER 'reports', PASSWORD 'secret', SSLMODE 'verify_full');
ATTACH '' AS erp (TYPE fourd, READ_ONLY, SECRET erp_login);
```

All keys above exist. What the connection string says wins over the secret. A secret without a name is used when none
is given. `duckdb_secrets()` shows the password as `redacted`; it does not appear in error messages or
`duckdb_databases()` either.

## Functions and settings

| | |
| --- | --- |
| `fourd_scan('host=… user=…', 'Table')` | One table without attaching. Takes `secret := 'name'` |
| `fourd_query('erp', 'SELECT … ')` | Sends the text to 4D unchanged, for what only 4D can do. One statement, and only SELECT |
| `CALL fourd_clear_cache()` | Forgets the tables and columns, after somebody changed them in 4D |

| Setting | Default | |
| --- | --- | --- |
| `fourd_page_size` | `2048` | Rows to ask for at a time. Large rows are fetched in smaller pages |
| `fourd_pushdown` | `true` | Send filters and `LIMIT` to 4D |
| `fourd_connection_limit` | `4` | Connections to one server. More scans than that share them |
| `fourd_debug_show_queries` | `false` | Print the SQL that is sent to 4D |

`fourd_query` runs its text when DuckDB plans the query, to learn the columns. The names are those that 4D returns:
capitals, unless you write `*` or an alias, as in `SELECT name AS [name]`.

## Types

| 4D | DuckDB |
| --- | --- |
| Boolean | `BOOLEAN` |
| Integer, Long Integer, Integer 64 bits | `SMALLINT`, `INTEGER`, `BIGINT` |
| SQL `BYTE` | `TINYINT` |
| Real | `DOUBLE` |
| Alpha, Text | `VARCHAR` |
| Alpha in UUID format | `UUID` |
| Date | `DATE` |
| Time | `INTERVAL`, as it can exceed 24 hours |
| BLOB, Picture | `BLOB` |
| Object | `JSON` |

- **4D's empty date is `NULL`.** A time part, which only SQL can put into a date, is dropped.
- 4D stores an empty Text, BLOB, Picture or Object as `NULL`, and sends it like that. An empty Alpha stays empty. An
  empty time is 0.
- 4D stores a Real that is not a number as `NULL`; infinities arrive as such.
- Halves of surrogate pairs, which DuckDB does not allow in text, become `U+FFFD`.
- `fourd_query` returns objects in 4D's own binary format, and UUIDs as text. Write `CAST(extra AS VARCHAR)` for JSON.

## Exporting and migrating

A whole table, or part of it, to Parquet or CSV:

```sql
COPY (FROM erp.Orders) TO 'orders.parquet';
COPY (SELECT *, year("order date") AS year FROM erp.Orders) TO 'orders' (FORMAT parquet, PARTITION_BY (year));
COPY (FROM erp.Customers) TO 'customers.csv';
```

Every table and view into a DuckDB file:

```sql
ATTACH 'erp.duckdb' AS copy;
COPY FROM DATABASE erp TO copy;
```

Views become tables; keys, indexes and other constraints of 4D are not copied.

A nightly export is one line in cron or the Task Scheduler. Keep the password out of it with a persistent secret, which
DuckDB stores unencrypted in the user's home directory:

```sh
duckdb -c "LOAD fourd; ATTACH '' AS erp (TYPE fourd, READ_ONLY); COPY (FROM erp.Orders) TO 'orders.parquet'"
```

## What 4D does and what DuckDB does

`EXPLAIN` shows the statement that goes to 4D.

- Only the columns a query needs are read. `count(*)` alone reads one small column's first row and 4D's row count.
- `=`, `<>`, `<`, `<=`, `>`, `>=`, `BETWEEN`, `IN`, `IS NULL` and `IS NOT NULL`, joined with `AND` and `OR`, are sent
  for integers, booleans and dates.
- 4D compares Reals with a tolerance, and text by the rules of the database, where `@` can be a wildcard. DuckDB
  compares exactly. So for Reals the filter that is sent is a little wider, and DuckDB filters again; for text only `=`
  is sent, never with a value that contains `@`, and DuckDB filters again. If a database has rules by which 4D finds
  *less* than an exact comparison, `SET fourd_pushdown = false`.
- `LIMIT` is sent when DuckDB has nothing left to filter. Everything else, such as joins, sorting and aggregates,
  happens in DuckDB.

The tests compare thousands of random filters with and without `fourd_pushdown`.

## Consistency

**4D knows nothing of DuckDB's transactions. Every scan sees what is committed at its own time, so two tables of one
query, or the same table twice, can show different states.** It goes further: 4D picks the records when the query
starts, but reads each one when its page is fetched. A record that is changed meanwhile arrives with the new values. One
that is deleted meanwhile stops the query with 4D's error 1220; run it again, or export while nobody deletes. A transaction of
4D's SQL does not help: other sessions' changes are visible in it.

## Errors

Errors of 4D come with its number, an SQLSTATE and the statement:

```
Invalid Input Error: 4D error 1101, SQLSTATE 42S02: Failed to execute statement. (the table does not exist)
```

Trouble with the connection is an `IO Error`. A connection that broke is replaced by the next query.

## Limits

- Read only. `INSERT`, `UPDATE`, `DELETE` and DDL are refused.
- Interrupting a query (Ctrl-C) stops it between pages, or closes the connection if 4D does not answer. Only looking up
  the host's name and opening the TCP connection cannot be interrupted; `connect_timeout` limits the latter.
- One table is read over one connection.
- A table or column whose name contains `]` cannot be read, as 4D has no way to write it.
- In 4D 21.2, an error in the *calculation* of a later row, such as a division by zero after the first page, can crash
  the 4D server. Table scans calculate nothing. With `fourd_query`, prefer to calculate in DuckDB.
- No WebAssembly, and no versions of DuckDB other than the one named above.

## Developing

```sh
git clone --recurse-submodules https://github.com/miyako/fourd-duckdb
cd fourd-duckdb
GEN=ninja make            # DuckDB with the extension: build/release/duckdb
make test                 # all tests that need no 4D
```

This needs CMake, Ninja, a C++17 compiler, OpenSSL 3 and Python 3, and builds DuckDB as well, which takes a while.
`build/release/duckdb -unsigned` loads `build/release/extension/fourd/fourd.duckdb_extension`.

- `test/run.py` runs `test/sql` against recorded conversations with a real 4D (`test/recordings`). The client has to
  send exactly what it sent then. After a change of the SQL, start `test/fixture/serve.sh`, which needs 4D 21.2, and
  record again: `test/run.py --record`, `test/connections.py --record 127.0.0.1:19836`.
- `test/connections.py` tries TLS in every mode with good, wrong and expired certificates, servers that hang up or
  never answer, and interrupts.
- `test/unit` tests filters, text conversion and connection strings. With a port as argument it also interrupts queries
  on the live server.
- `test/live`, with the live server: `property.py` (random filters), `export.py` (every type to Parquet and back,
  compared with what 4D sends), `stress.py` (memory and connections over thousands of queries).
- `make relassert` builds with ASan, UBSan and DuckDB's assertions into `build/relassert`.

The extension stands on [SQLlib_4D](https://github.com/miyako/SQLlib_4D). `src/fourd_connection.cpp` is the only file
that uses its internals (`fourd_int.h`): the connection's options and socket, to log in with chosen picture types and
to time out and interrupt; the page fetch, to change the page size; and the statement number.

DuckDB's C++ interface changes with each version. The version is pinned by the submodules `duckdb` and
`extension-ci-tools` and in `.github/workflows/build.yml`. [SPEC.md](SPEC.md) has the reasons behind the design.

## Licence

MIT, see [LICENSE](LICENSE). The notices of the libraries inside are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). 4D is a trademark of 4D SAS; this project is not a product of 4D SAS
or of DuckDB Labs.
