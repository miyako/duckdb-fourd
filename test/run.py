#!/usr/bin/env python3
"""Runs the sqllogictest files of test/sql against recorded conversations with 4D.

  test/run.py [--unittest PATH] [NAME ...]           play back test/recordings/NAME.txt (no 4D needed)
  test/run.py --record [--address HOST:PORT] [NAME ...]        ask a real 4D and write the recordings (default 127.0.0.1:19836)
  test/run.py --live [--address HOST:PORT] [NAME ...]          ask a real 4D without writing anything down

With --extension FILE, the extension file is tested in the DuckDB of Python instead of the unittest program. That needs
  pip install duckdb==2.0.1 git+https://github.com/duckdb/duckdb-sqllogictest-python

The server for --record and --live is test/fixture/serve.sh. The tests read its port from FOURD_TEST_PORT.

Copyright (c) 2026 Keisuke Miyako
SPDX-License-Identifier: MIT
"""

import argparse
import glob
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def find_unittest():
    names = ["unittest", "unittest.exe"]
    for config in ("release", "reldebug", "debug"):
        for folder in ("test", "test/Release"):
            for name in names:
                path = os.path.join(ROOT, "build", config, folder, name)
                if os.path.exists(path):
                    return path
    sys.exit("test/run.py: no unittest program; build first or pass --unittest")


def run(program, name, mode, address):
    environment = dict(os.environ)
    server = None
    with open(os.path.join(HERE, "sql", name + ".test"), encoding="utf-8") as file:
        needs_server = "FOURD_TEST_PORT" in file.read()
    if not needs_server:
        port = ""
    elif mode == "live":
        port = address.rsplit(":", 1)[1]
    else:
        recording = os.path.join(HERE, "recordings", name + ".txt")
        command = [sys.executable, os.path.join(HERE, "server.py")]
        command += ["record", recording, *address.rsplit(":", 1)] if mode == "record" else [mode, recording]
        server = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        port = server.stdout.readline().decode().strip()
    environment["FOURD_TEST_PORT"] = port
    # not in the system's folder for temporary files: the Python runner wants it on the drive it is started from
    os.makedirs(os.path.join(ROOT, "build"), exist_ok=True)
    folder = tempfile.TemporaryDirectory(dir=os.path.join(ROOT, "build"))
    environment["PYTHONUTF8"] = "1"
    test_file = "test/sql/%s.test" % name
    if program[-1] == "--test-dir":
        # the Python runner takes a folder, and does not know {FOURD_TEST_PORT}
        with open(os.path.join(ROOT, test_file), encoding="utf-8") as file:
            text = file.read().replace("{FOURD_TEST_PORT}", port)
        with open(os.path.join(folder.name, name + ".test"), "w", encoding="utf-8", newline="\n") as file:
            file.write(text)
        test_file = folder.name
    test = subprocess.run(
        [*program, test_file], cwd=ROOT, env=environment, capture_output=True, timeout=300
    )
    folder.cleanup()
    output = test.stdout.decode(errors="replace") + test.stderr.decode(errors="replace")
    failed = test.returncode != 0 or ("All tests passed" not in output and "[1/1]" not in output)
    complaints = ""
    if server:
        complaints = server.communicate()[0].decode(errors="replace")
        failed = failed or server.returncode != 0
    print("%-6s %s" % ("FAILED" if failed else "ok", name), flush=True)
    if failed:
        print(output[-6000:] + complaints[-4000:], flush=True)
    return not failed


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--unittest")
    parser.add_argument("--extension")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--record", action="store_true")
    group.add_argument("--live", action="store_true")
    parser.add_argument("--address", default="127.0.0.1:19836")
    parser.add_argument("names", nargs="*")
    options = parser.parse_args()
    names = options.names or sorted(
        os.path.splitext(os.path.basename(path))[0] for path in glob.glob(os.path.join(HERE, "sql", "*.test"))
    )
    # DuckDB's Python plans some queries twice, so what it sends is not what was recorded one to one
    mode = "record" if options.record else "live" if options.live else "answer" if options.extension else "replay"
    if options.extension:
        program = [sys.executable, "-m", "duckdb_sqllogictest", "--external-extension",
                   os.path.abspath(options.extension).replace("\\", "/"), "--test-dir"]
    else:
        program = [os.path.abspath(options.unittest) if options.unittest else find_unittest()]
    results = [run(program, name, mode, options.address) for name in names]
    sys.exit(0 if all(results) else 1)


if __name__ == "__main__":
    main()
