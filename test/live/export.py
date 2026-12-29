#!/usr/bin/env python3
"""Every table of the fixture through DuckDB to Parquet and back, compared with what 4D sends.

  test/live/export.py [--port 19836] [--duckdb PATH] [--extension PATH]

The reference is read by the few lines of protocol below, which share nothing with the extension or SQLlib_4D.

Copyright (c) 2026 Keisuke Miyako
SPDX-License-Identifier: MIT
"""

import argparse
import base64
import hashlib
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import cli  # noqa: E402



class Server:
    def __init__(self, port):
        self.stream = socket.create_connection(("127.0.0.1", port)).makefile("rwb")
        self.ask("001 LOGIN\r\nUSER-NAME-BASE64:RGVzaWduZXI=\r\nUSER-PASSWORD-BASE64:\r\nPREFERRED-IMAGE-TYPES:\r\n"
                 "REPLY-WITH-BASE64-TEXT:Y\r\nPROTOCOL-VERSION:13.0\r\n\r\n")

    def ask(self, request):
        self.stream.write(request.encode())
        self.stream.flush()
        headers = {}
        status = self.stream.readline()
        while True:
            line = self.stream.readline().decode().strip()
            if not line:
                break
            key, _, value = line.partition(":")
            headers[key.lower()] = value.strip()
        if b"OK" not in status:
            raise RuntimeError(headers)
        return headers

    def cell(self, kind):
        read = self.stream.read
        flag = read(1)
        if flag == b"0":
            return None
        assert flag == b"1", flag
        if kind == "VK_BOOLEAN":
            return "true" if struct.unpack("<h", read(2))[0] else "false"
        if kind in ("VK_BYTE", "VK_WORD"):
            return str(struct.unpack("<h", read(2))[0])
        if kind == "VK_LONG":
            return str(struct.unpack("<i", read(4))[0])
        if kind == "VK_LONG8":
            return str(struct.unpack("<q", read(8))[0])
        if kind == "VK_DURATION":
            return str(struct.unpack("<q", read(8))[0] * 1000)
        if kind == "VK_REAL":
            return "%.17g" % struct.unpack("<d", read(8))[0]
        if kind == "VK_TIME":
            year, month, day, _ = struct.unpack("<hbbI", read(8))
            return "%04d-%02d-%02d" % (year, month, day) if (year, month, day) != (0, 0, 0) else None
        if kind in ("VK_STRING", "VK_TEXT"):
            length = struct.unpack("<i", read(4))[0]
            text = read(-2 * length).decode("utf-16-le", "surrogatepass")
            # unpaired surrogates become U+FFFD
            text = re.sub("[\ud800-\udfff]", "\ufffd", text)
            return hashlib.md5(text.encode()).hexdigest()
        if kind in ("VK_BLOB", "VK_IMAGE"):
            return hashlib.md5(read(struct.unpack("<i", read(4))[0])).hexdigest()
        raise RuntimeError(kind)

    def change(self, sql):
        """INSERT, UPDATE or DELETE; the number of records"""
        self.ask("002 EXECUTE-STATEMENT\r\nSTATEMENT-BASE64:%s\r\nOutput-Mode:release\r\n\r\n"
                 % base64.b64encode(sql.encode()).decode())
        return struct.unpack("<q", self.stream.read(8))[0]

    def rows(self, sql):
        headers = self.ask("002 EXECUTE-STATEMENT\r\nSTATEMENT-BASE64:%s\r\nOutput-Mode:release\r\n"
                           "FIRST-PAGE-SIZE:1000000\r\n\r\n" % base64.b64encode(sql.encode()).decode())
        assert headers["row-count"] == headers["row-count-sent"]
        kinds = headers["column-types"].split()
        updatable = "Y" in headers.get("column-updateability", "")
        for _ in range(int(headers["row-count"])):
            if updatable and self.stream.read(1) == b"1":
                self.stream.read(4)
            yield [self.cell(kind) for kind in kinds]


# How a value is written so that both sides can be compared
CANONICAL = {
    "DOUBLE": "printf('%.17g', {})", "VARCHAR": "md5({})", "JSON": "md5({}::VARCHAR)", "BLOB": "md5({})",
    "UUID": "md5(upper(replace({}::VARCHAR, '-', '')))", "INTERVAL": "epoch_us({})::VARCHAR",
    "DATE": "strftime({}, '%Y-%m-%d')",
}


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--port", type=int, default=19836)
    cli.add_options(parser)
    options = parser.parse_args()

    def duckdb(sql):
        run = subprocess.run(cli.command(options) + ["-c", sql],
                             capture_output=True)
        if run.returncode != 0 or run.stderr:
            sys.exit(run.stderr.decode())
        return [line.split("|") for line in run.stdout.decode().splitlines()]

    attach = "ATTACH 'host=127.0.0.1 port=%d user=Designer' AS erp (TYPE fourd, READ_ONLY);" % options.port
    columns = {}
    for table, name, kind in duckdb(attach + "SELECT table_name, column_name, data_type FROM duckdb_columns() "
                                    "WHERE database_name = 'erp' ORDER BY table_name, column_index"):
        columns.setdefault(table, []).append((name, kind))
    kinds = {kind for table in columns.values() for _, kind in table}
    print(len(columns), "tables,", len(kinds), "types:", ", ".join(sorted(kinds)))
    server = Server(options.port)
    failed = False
    with tempfile.TemporaryDirectory() as folder:
        for number, (table, names) in enumerate(columns.items()):
            quoted = '"%s"' % table.replace('"', '""')
            select = ", ".join(CANONICAL.get(kind, "{}::VARCHAR").format('"%s"' % name.replace('"', '""'))
                               for name, kind in names)
            path = os.path.join(folder, "%d.parquet" % number)
            actual = duckdb(attach + "COPY (FROM erp.%s) TO '%s'; SELECT %s FROM '%s';" % (quoted, path, select, path))
            actual = [row for row in actual if len(row) == len(names)]
            wanted = [[("<null>" if value is None else value) for value in row] for row in server.rows(
                "SELECT %s FROM [%s]" % (", ".join(
                    "CAST([%s] AS VARCHAR)" % name if kind == "JSON" else "[%s]" % name for name, kind in names), table))]
            same = sorted(actual) == sorted(wanted)
            failed = failed or not same
            print("%-6s %-12s %5d rows" % ("ok" if same else "FAILED", table, len(wanted)))
            if not same:
                for a, b in list(zip(sorted(actual), sorted(wanted)))[:3]:
                    print("  duckdb", a, "\n  4D    ", b)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
