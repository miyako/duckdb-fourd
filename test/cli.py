"""Runs the DuckDB shell of the build with the extension file that users would load.

Copyright (c) 2026 Keisuke Miyako
SPDX-License-Identifier: MIT
"""

import glob
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def add_options(parser):
    parser.add_argument("--duckdb", help="the shell; default: the one in build/release")
    parser.add_argument("--extension", help="fourd.duckdb_extension; default: the one in build/release")


def _find(given, *patterns):
    for pattern in [given] if given else [os.path.join(ROOT, "build", "release", p) for p in patterns]:
        for path in glob.glob(pattern):
            return os.path.abspath(path)
    raise SystemExit("not found: " + (given or patterns[0]) + "; build first")


def command(options):
    """The shell, ready for SQL on its standard input or after -c"""
    shell = _find(options.duckdb, "duckdb", "duckdb.exe", "Release/duckdb.exe")
    extension = _find(options.extension, "extension/fourd/fourd.duckdb_extension")
    return [shell, "-no-init", "-no-agent", "-unsigned", "-batch", "-list", "-noheader", "-nullvalue", "<null>", "-cmd",
            "LOAD '%s'" % extension.replace("\\", "/")]
