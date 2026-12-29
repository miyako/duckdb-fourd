#!/usr/bin/env python3
"""Thousands of queries against a real 4D, watching memory, connections and open statements.

  test/live/stress.py [--count N] [--port 19836] [--duckdb PATH] [--extension PATH]

Copyright (c) 2026 Keisuke Miyako
SPDX-License-Identifier: MIT
"""

import argparse
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import cli  # noqa: E402
import export  # noqa: E402

QUERIES = [
    'SELECT sum(octet_length(data)), count(body) FROM erp."Values";',
    "SELECT count(*) FROM erp.Orders JOIN erp.Customers USING (customer_id);",
    "SELECT * FROM fourd_query('erp', 'SELECT name FROM Customers') LIMIT 1;",
    "SELECT id FROM erp.Numbers LIMIT 3;",
    "SELECT count(*) FROM erp.Numbers;",
]


class Shell:
    def __init__(self, options, limit):
        self.process = subprocess.Popen(cli.command(options), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, bufsize=0)
        self.marks = 0
        self.ask("ATTACH 'host=127.0.0.1 port=%d user=Designer' AS erp (TYPE fourd, READ_ONLY); "
                 "SET fourd_connection_limit=%d;" % (options.port, limit))

    def ask(self, sql, wait=True):
        self.marks += 1
        self.process.stdin.write(("%s\nSELECT 'mark%d';\n" % (sql, self.marks)).encode())
        return self.wait() if wait else None

    def wait(self):
        lines = []
        while True:
            line = self.process.stdout.readline().decode(errors="replace").rstrip()
            if line == "mark%d" % self.marks:
                return "\n".join(lines)
            if not line and self.process.poll() is not None:
                sys.exit("the shell ended: " + "\n".join(lines[-5:]))
            lines.append(line)

    def memory(self):
        return int(subprocess.check_output(["ps", "-o", "rss=", "-p", str(self.process.pid)])) // 1024

    def sockets(self, port):
        output = subprocess.run(["lsof", "-a", "-nP", "-p", str(self.process.pid), "-iTCP:%d" % port],
                                capture_output=True).stdout.decode()
        return [line.split()[-2] for line in output.splitlines() if "ESTABLISHED" in line]

    def connections(self, port):
        return len(self.sockets(port))


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--count", type=int, default=3000)
    parser.add_argument("--port", type=int, default=19836)
    cli.add_options(parser)
    options = parser.parse_args()
    good = True

    def report(ok, text):
        nonlocal good
        good = good and ok
        print("%-6s %s" % ("ok" if ok else "FAILED", text), flush=True)

    # many tables at once, on fewer connections
    for limit in (1, 2, 4):
        shell = Shell(options, limit)
        start = time.time()
        output = shell.ask("SELECT " + ", ".join(
            "(SELECT sum(id) FROM erp.Numbers WHERE id > %d)" % i for i in range(12)) + ";")
        expected = "|".join(str(12517506 - i * (i + 1) // 2) for i in range(12))
        count = shell.connections(options.port)
        report(output == expected and count <= limit,
               "12 scans at once, limit %d: %d connections, %.2f s" % (limit, count, time.time() - start))
        if output != expected:
            print(output[:1000])
        shell.process.communicate()

    # results that are given up early while other scans use the same connection
    shell = Shell(options, 1)
    shell.ask("SET fourd_page_size=100;")
    sql = "SELECT " + ", ".join(
        "(SELECT count(*) FROM (SELECT id FROM erp.Numbers WHERE c <> 'x%d' LIMIT 3))" % i if i % 2 else
        "(SELECT sum(id) FROM erp.Numbers WHERE id > %d)" % i for i in range(8)) + ";"
    expected = "|".join("3" if i % 2 else str(12517506 - i * (i + 1) // 2) for i in range(8))
    start = time.time()
    output = shell.ask(sql * 60)
    report(output == "\n".join([expected] * 60) and shell.connections(options.port) == 1,
           "240 scans given up on a shared connection, %.1f s" % (time.time() - start))
    if output != "\n".join([expected] * 60):
        print(output[:1000])
    shell.process.communicate()

    shell = Shell(options, 4)
    memory = []
    first = None
    for block in range(10):
        start = time.time()
        output = shell.ask("\n".join(QUERIES * (options.count // 10 // len(QUERIES))))
        first = first or output
        memory.append(shell.memory())
        if output != first or "rror" in output:
            report(False, "block %d differs: %s" % (block, output[:500]))
    print("       memory after each tenth, MB:", memory)
    report(memory[-1] - memory[4] < 30, "%d queries, memory grows by %d MB in the second half" % (
        options.count, memory[-1] - memory[4]))
    report(shell.connections(options.port) <= 4, "%d connections" % shell.connections(options.port))

    shell.process.communicate()

    # fourd_query opens its result when it is prepared: 100 rows, the others when it is executed
    server = export.Server(options.port)
    for change, undo, expected in (
        ("UPDATE [Orders] SET [total] = 777777 WHERE [order_id] = 195",
         "UPDATE [Orders] SET [total] = 243.75 WHERE [order_id] = 195", "200|777777.0"),
        ("DELETE FROM [Orders] WHERE [order_id] = 195",
         "INSERT INTO [Orders] ([order_id], [customer_id], [order date], [total]) VALUES (195, 1, '2024-07-14', 243.75)",
         "4D error 1220"),
    ):
        shell = Shell(options, 1)
        shell.ask("PREPARE p AS SELECT count(*), max(\"TOTAL\") FROM "
                  "fourd_query('erp', 'SELECT order_id, total FROM Orders');")
        before = shell.sockets(options.port)
        server.change(change)
        output = shell.ask("EXECUTE p;")
        after = shell.ask("SELECT count(*) > 198 FROM erp.Orders;")
        same = before == shell.sockets(options.port) and len(before) == 1
        server.change(undo)
        shell.process.communicate()
        report(expected in output and after == "true" and same, "%s while a result is open: %s" % (change.split()[0], output))
    sys.exit(0 if good else 1)


if __name__ == "__main__":
    main()
