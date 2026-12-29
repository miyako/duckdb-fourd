#!/usr/bin/env python3
"""Random filters against a real 4D: fourd_pushdown must not change any result.

  test/live/property.py [--count N] [--seed N] [--port 19836] [--duckdb PATH] [--extension PATH]

Every filter runs with pushdown on, and in DuckDB alone on a copy that was read without filters. One in 50 also
runs on 4D with fourd_pushdown off, and one in 5 with a LIMIT and OFFSET. Start test/fixture/serve.sh first.

Copyright (c) 2026 Keisuke Miyako
SPDX-License-Identifier: MIT
"""

import argparse
import os
import random
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import cli  # noqa: E402


INTEGERS = ["-20", "-1", "0", "1", "5", "7", "8", "9", "10", "11", "20", "21", "100"]
VALUES = {
    "id": ["0", "1", "2500", "4999", "5001", "5003", "6000", "-1"],
    "i": INTEGERS + ["2147483647", "-2147483648", "3000000000"],
    "s": INTEGERS + ["32767", "-32768", "40000"],
    "h": ["0", "1", "-1", "77", "9007199254740991", "9007199254740992", "9007199254740993", "-9007199254740991",
          "4294967296", "4294967295", "9223372036854775807", "9223372036854775806", "-9223372036854775807",
          "-9223372036854775808"],
    "r": ["0.0", "0.1", "0.10000000000000002", "0.09999999999999999", "0.2", "-0.5", "1e-7", "2e-7", "1.5e-7",
          "1000000.5", "1000000.5000001", "123456789012.5", "123456789012.50002", "1e300", "1.0000001e300", "2.5",
          "2.5000001", "-1e-300", "1e-300", "3.0", "'infinity'::DOUBLE", "'-infinity'::DOUBLE", "'nan'::DOUBLE", "1e308",
          "-1e308", "5e-324"],
    "b": ["true", "false"],
    "d": ["DATE '%s'" % day for day in (
        "2024-02-19", "2024-02-20", "2024-02-28", "2024-02-29", "2024-03-01", "2024-03-10", "2024-03-11", "0001-01-01",
        "0001-01-02", "1900-01-01", "9998-12-31", "9999-12-31", "2100-06-15")]
        + ["DATE 'infinity'", "DATE '-infinity'", "DATE '0044-03-15 (BC)'", "TIMESTAMP '2024-02-29 10:00:00'"],
    "c": ["'abc'", "'ABC'", "'àbc'", "'a@c'", "'@'", "''", "'abc '", "'z''z'", "'日本'", "'straße'", "'strasse'",
          "'STRASSE'", "'a'", "'ａｂｃ'", "'a\u0300bc'", "'😀'"],
    "t": ["INTERVAL '10 hours'", "INTERVAL '1 second'", "INTERVAL '0 seconds'"],
}
COMPARISONS = ["=", "<>", "<", "<=", ">", ">="]


def literal(rng, column):
    if rng.random() < 0.03:
        return "NULL"
    if column == "r" and rng.random() < 0.3:
        return repr(rng.choice([0.1, 2.5, 3.0, 1000000.5, 123456789012.5]) * (1 + rng.uniform(-1, 1) * 10 ** -rng.randint(5, 17)))
    if column in ("i", "s") and rng.random() < 0.3:
        return str(rng.randint(-25, 25))
    if column == "id" and rng.random() < 0.5:
        return str(rng.randint(1, 5003))
    return rng.choice(VALUES[column])


def condition(rng, depth=0):
    kind = rng.random()
    if depth < 3 and kind < 0.4:
        return "(%s %s %s)" % (condition(rng, depth + 1), rng.choice(["AND", "OR"]), condition(rng, depth + 1))
    if depth < 3 and kind < 0.47:
        return "(NOT %s)" % condition(rng, depth + 1)
    column = rng.choice(list(VALUES))
    kind = rng.random()
    if kind < 0.12:
        return "%s IS %sNULL" % (column, rng.choice(["", "NOT "]))
    if kind < 0.27:
        values = [literal(rng, column) for _ in range(rng.choice([1, 2, 3, 8, 30]))]
        return "%s %sIN (%s)" % (column, rng.choice(["", "", "NOT "]), ", ".join(values))
    if kind < 0.35:
        return "%s BETWEEN %s AND %s" % (column, literal(rng, column), literal(rng, column))
    if kind < 0.40:
        return rng.choice(["b", "(NOT b)", "b IS TRUE", "b IS NOT TRUE", "b IS DISTINCT FROM true", "i = s", "h > i",
                           "c LIKE 'a%'", "c LIKE '%c'", "lower(c) = 'abc'", "i + 1 = 5", "i % 2 = 0", "year(d) = 2024",
                           "h = i", "r = i", "s < r", "coalesce(i, 3) = 3", "d = d", "i <> i"])
    if kind < 0.45:
        return "%s %s %s" % (literal(rng, column), rng.choice(COMPARISONS), column)
    return "%s %s %s" % (column, rng.choice(COMPARISONS), literal(rng, column))


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--count", type=int, default=3000)
    parser.add_argument("--seed", type=int, default=random.randrange(10**9))
    parser.add_argument("--port", type=int, default=19836)
    cli.add_options(parser)
    options = parser.parse_args()
    print("seed", options.seed)
    rng = random.Random(options.seed)
    filters = [condition(rng) for _ in range(options.count)]

    script = [
        ".bail on",
        "ATTACH 'host=127.0.0.1 port=%d user=Designer' AS erp (TYPE fourd, READ_ONLY);" % options.port,
        "SET fourd_pushdown=false;",
        "CREATE TABLE copy AS FROM erp.Numbers;",
    ]
    query = ("SELECT %d, count(*), coalesce(sum(hash(id)), 0) = (SELECT coalesce(sum(hash(id)), 0) FROM copy WHERE %s), "
             "count(*) = (SELECT count(*) FROM copy WHERE %s) FROM erp.Numbers WHERE %s;")
    for number, text in enumerate(filters):
        if number % 50 == 0:
            script.append(query % (number, text, text, text))
        script.append("SET fourd_pushdown=true;")
        script.append(query % (number, text, text, text))
        if number % 5 == 0:
            rows, offset = rng.choice([0, 1, 7, 2048, 5000]), rng.choice([0, 0, 1, 700, 6000])
            script.append("SELECT %d, count(*), true, count(*) = greatest(0, least(%d, (SELECT count(*) FROM copy WHERE %s)"
                          " - %d)) FROM (SELECT * FROM erp.Numbers WHERE %s LIMIT %d OFFSET %d);" % (
                              number, rows, text, offset, text, rows, offset))
        script.append("SET fourd_pushdown=false;")
    run = subprocess.run(cli.command(options), input="\n".join(script).encode(), capture_output=True)
    errors = run.stderr.decode(errors="replace").strip()
    lines = [line.split("|") for line in run.stdout.decode().splitlines() if line.count("|") == 3]
    wrong = [line for line in lines if line[2:] != ["true", "true"]]
    some = sum(1 for line in lines if line[1] not in ("0", "5003"))
    print("%d filters, %d results, %d of them neither nothing nor everything, %d wrong" % (
        options.count, len(lines), some, len(wrong)))
    for line in wrong[:20]:
        print("WRONG", line, filters[int(line[0])])
    if errors:
        print(errors[:4000])
        if lines:
            print("after filter", filters[int(lines[-1][0])][:2000])
    complete = len(lines) == options.count + (options.count + 49) // 50 + (options.count + 4) // 5
    sys.exit(0 if run.returncode == 0 and not wrong and not errors and complete else 1)


if __name__ == "__main__":
    main()
