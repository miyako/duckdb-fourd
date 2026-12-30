#!/usr/bin/env python3
"""Connections that go well or wrong, without 4D: TLS in every mode with good and bad certificates, servers that
hang up or never answer, timeouts and interrupts.

  test/connections.py [--duckdb PATH] [--extension PATH]

Needs the openssl program, to make certificates.

Copyright (c) 2026 Keisuke Miyako
SPDX-License-Identifier: MIT
"""

import argparse
import os
import re
import signal
import subprocess
import sys
import tempfile
import time

import cli

HERE = os.path.dirname(os.path.abspath(__file__))
failures = 0


class Server:
    def __init__(self, *args):
        self.process = subprocess.Popen(
            [sys.executable, os.path.join(HERE, "server.py"), *args],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.port = self.process.stdout.readline().decode().strip()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.complaints = self.process.communicate()[1].decode()


def script(port, settings, query):
    return ("SET threads=1; SET fourd_connection_limit=1;\n"
            "ATTACH 'host=127.0.0.1 port=%s user=Designer %s' AS erp (TYPE fourd, READ_ONLY);\n%s\n") % (
                port, settings, query)


PASSWORD = "password=hunter2 "


def check(name, output, seconds, expected, longest):
    global failures
    ok = expected in output and seconds <= longest and "hunter2" not in output
    failures += not ok
    print("%-6s %-60s %.1f s" % ("ok" if ok else "FAILED", name, seconds), flush=True)
    if not ok:
        print("  expected %r within %s s, got %r" % (expected, longest, output[-1500:]))


def run(name, duckdb, port, settings, query, expected, longest=8.0, interrupt_after=None, password=PASSWORD,
        open_files=()):
    start = time.time()
    process = subprocess.Popen(duckdb + ["-c", script(port, password + settings, query)],
                               stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               pass_fds=open_files)
    if interrupt_after:
        time.sleep(interrupt_after)
        start = time.time()
        process.send_signal(signal.SIGINT)
    try:
        output = process.communicate(timeout=40)[0].decode(errors="replace")
    except subprocess.TimeoutExpired:
        process.kill()
        output = "still running after 40 s"
    if interrupt_after:
        # the shell prints nothing after an interrupt
        output += "stopped" if process.returncode not in (None, 0) else "exit code 0"
    check(name, output, time.time() - start, expected, longest)


def openssl(folder, *args):
    subprocess.run(["openssl", *args], cwd=folder, check=True, capture_output=True)


def make_certificates(folder):
    def write(name, text):
        with open(os.path.join(folder, name), "w") as file:
            file.write(text)

    write("openssl.cnf", "[req]\ndistinguished_name=dn\n[dn]\n[ca]\nbasicConstraints=critical,CA:TRUE\n"
                         "keyUsage=critical,keyCertSign\nsubjectKeyIdentifier=hash\n"
                         "[server]\nsubjectAltName=DNS:sql.example.test\nbasicConstraints=CA:FALSE\n"
                         "[sign]\ndefault_ca=ca_default\n[ca_default]\ndatabase=index.txt\nserial=serial\n"
                         "new_certs_dir=.\ndefault_md=sha256\npolicy=any\n[any]\ncommonName=supplied\n")
    write("index.txt", "")
    write("serial", "1000\n")
    for ca in ("ca", "otherca"):
        openssl(folder, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", ca + ".key", "-out", ca + ".pem",
                "-days", "3650", "-subj", "/CN=fourd-duckdb test " + ca, "-config", "openssl.cnf", "-extensions", "ca")
    openssl(folder, "req", "-newkey", "rsa:2048", "-nodes", "-keyout", "server.key", "-out", "server.csr", "-subj",
            "/CN=sql.example.test", "-config", "openssl.cnf")
    for name, start, end in (("good", "20200101000000Z", "20490101000000Z"),
                             ("expired", "20200101000000Z", "20210101000000Z")):
        openssl(folder, "ca", "-batch", "-name", "ca_default", "-config", "openssl.cnf", "-in", "server.csr", "-out",
                name + ".pem", "-cert", "ca.pem", "-keyfile", "ca.key", "-startdate", start, "-enddate", end,
                "-extensions", "server", "-notext")
        write("index.txt", "")


def main():
    global failures
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    cli.add_options(parser)
    parser.add_argument("--record", metavar="HOST:PORT", help="write recordings/connections.txt again")
    options = parser.parse_args()
    duckdb = cli.command(options)
    recording = os.path.join(HERE, "recordings", "connections.txt")
    query = "SELECT label FROM erp.Types;"
    if options.record:
        with Server("record", recording, *options.record.rsplit(":", 1)) as server:
            run("record", duckdb, server.port, "", query, "seed", password="")
        # the fixture has no password; the tests use one to see that it is never repeated
        with open(recording) as file:
            text = file.read()
        with open(recording, "w", newline="\n") as file:
            file.write(text.replace("USER-PASSWORD-BASE64:", "USER-PASSWORD-BASE64:aHVudGVyMg=="))
        return

    with tempfile.TemporaryDirectory() as folder:
        make_certificates(folder)
        path = lambda name: os.path.join(folder, name).replace("\\", "/")
        full = "sslmode=verify_full ssl_ca=%s ssl_hostname=" % path("ca.pem")
        cases = [
            ("required", "good", "sslmode=required", "seed"),
            ("required, expired certificate", "expired", "sslmode=required", "seed"),
            ("preferred", "good", "sslmode=preferred", "seed"),
            ("verify_ca", "good", "sslmode=verify_ca ssl_ca=" + path("ca.pem"), "seed"),
            ("verify_ca, expired certificate", "expired", "sslmode=verify_ca ssl_ca=" + path("ca.pem"), "certificate"),
            ("verify_ca, other authority", "good", "sslmode=verify_ca ssl_ca=" + path("otherca.pem"), "certificate"),
            ("verify_full", "good", full + "sql.example.test", "seed"),
            ("verify_full, other name", "good", full + "other.example.test", "certificate"),
            ("verify_full, expired certificate", "expired", full + "sql.example.test", "certificate"),
            ("verify_full, no authority", "good", "sslmode=verify_full ssl_ca=/missing.pem", "cannot load TLS CA file"),
            ("disabled, server wants TLS", "good", "sslmode=disabled connect_timeout=3", "Cannot connect to 4D"),
        ]
        for name, certificate, settings, expected in cases:
            with Server("replay-tls", recording, path(certificate + ".pem"), path("server.key")) as server:
                run("TLS " + name, duckdb, server.port, settings, query, expected)

        def write(name, text):
            with open(path(name), "w", newline="\n") as file:
                file.write(text)
            return path(name)

        with open(recording) as file:
            lines = file.read().splitlines(keepends=True)
        write("twice.txt", "X\n--\n" + "".join(lines))
        with Server("replay", path("twice.txt")) as server:
            run("preferred, server without TLS", duckdb, server.port, "sslmode=preferred", query, "seed")
        with Server("replay", recording) as server:
            run("required, server without TLS", duckdb, server.port, "sslmode=required", query, "TLS handshake failed")

        # up to and including the statement, then nothing, or the end
        position = max(i for i, line in enumerate(lines) if "EXECUTE-STATEMENT" in line)
        silence = write("silence.txt", "".join(lines[: position + 1]) + "Z\n")
        hang_up = write("hangup.txt", "".join(lines[: position + 1]) + "X\n")
        part = write("part.txt", "".join(lines[: position + 1]) + lines[position + 1][:60] + "\nX\n")
        # a connection that was idle may have been dropped, so the statement is sent once more on a new one
        lost = "".join(lines[: position + 1])
        login = "".join(lines[:2])
        statement = re.sub("^C [0-9]+", "C 002", lines[position])
        rest = re.sub("(?m)^([CS]) 0*([0-9]+)", lambda m: "%s %03d" % (m.group(1), int(m.group(2)) - 6),
                      "".join(lines[position + 1 :]))
        again = write("again.txt", lost + "X\n--\n" + login + statement + rest)
        twice = write("both.txt", lost + "X\n--\n" + login + statement + "X\n")
        with Server("replay", again) as server:
            run("server dropped an idle connection", duckdb, server.port, "", query, "seed")
        with Server("replay", twice) as server:
            run("server hangs up on a new connection", duckdb, server.port, "", query, "was lost")
        with Server("replay", hang_up) as server:
            run("server is gone", duckdb, server.port, "", query, "Cannot connect to 4D")
        with Server("replay", part) as server:
            run("server is gone within an answer", duckdb, server.port, "", query, "Cannot connect to 4D")
        # 4D puts 0xFF and an error in place of a record that is gone, and the connection goes on
        header, end, _ = lines[position + 1].rpartition(r"\r\n\r\n")
        gone = write("gone.txt", lost + header + end + r"\377\304\004\000\000" + "\n" + "".join(lines[position + 2 :]))
        with Server("replay", gone) as server:
            run("record deleted meanwhile", duckdb, server.port, "", query, "4D error 1220")
        failures += server.process.returncode
        with Server("replay", silence) as server:
            run("no answer, read_timeout=2", duckdb, server.port, "read_timeout=2", query, "did not answer within 2")
        with Server("silent") as server:
            run("no answer to the login", duckdb, server.port, "connect_timeout=2", query, "no answer within 2 seconds")
        with Server("silent") as server:
            run("no answer to the TLS handshake", duckdb, server.port, "connect_timeout=2 sslmode=required", query,
                "no answer within 2 seconds")
        # a refusal is reported at once, not after the timeout
        run("nobody listens", duckdb, "1", "connect_timeout=20", query, "Cannot connect to 4D at 127.0.0.1:1")
        if os.name != "nt":
            # select() has no room for descriptors from 1024
            import resource

            soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
            if soft != resource.RLIM_INFINITY and soft < 4096:
                resource.setrlimit(resource.RLIMIT_NOFILE, (4096, hard))
            files = [os.open(os.devnull, os.O_RDONLY) for _ in range(1100)]
            with Server("replay", recording) as server:
                run("1100 open files", duckdb, server.port, "", query, "seed", open_files=files)
            for file in files:
                os.close(file)
            with Server("replay", silence) as server:
                run("interrupt while 4D is silent", duckdb, server.port, "", query, "stopped", 3.0, 2.0)
            with Server("silent") as server:
                run("interrupt during the login", duckdb, server.port, "", query, "stopped", 3.0, 2.0)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
