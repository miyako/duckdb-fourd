#!/usr/bin/env python3
"""Stands between the tests and a 4D SQL server.

  server.py record FILE HOST PORT      forwards to a real server and writes the conversation down
  server.py replay FILE                plays the server's part from the file
  server.py replay-tls FILE CERT KEY   the same, inside TLS
  server.py answer FILE                gives each request its recorded answer, in any order and as often as it comes
  server.py silent                     accepts connections and never answers

A recording is text: C (client) and S (server) lines with C-style escapes, "--" between connections, "X" where
the server hangs up by itself, "Z" where it stops answering, and "#" for comments. When replayed, the client has
to send exactly what it sent when recorded. The format is the one of PDO_4D's tests/server.php.

Prints the port it listens on, runs until its standard input closes, and then exits with 1 if anything differed.

Copyright (c) 2026 Keisuke Miyako
SPDX-License-Identifier: MIT
"""

import re
import socket
import ssl
import sys
import threading

problems = []


def complain(message):
    problems.append(message)
    print("server.py: " + message, file=sys.stderr, flush=True)


def escape(data):
    out = []
    for byte in data:
        if byte == 0x5C:
            out.append("\\\\")
        elif byte in b"\n\r\t":
            out.append({10: "\\n", 13: "\\r", 9: "\\t"}[byte])
        elif 0x20 <= byte < 0x7F:
            out.append(chr(byte))
        else:
            out.append("\\%03o" % byte)
    return "".join(out)


NAMED = {b"n": b"\n", b"r": b"\r", b"t": b"\t", b"a": b"\a", b"b": b"\b", b"f": b"\f", b"v": b"\v"}


def unescape(text):
    def replace(match):
        code = match.group(1)
        return bytes([int(code, 8) & 255]) if code[0:1] in b"01234567" else NAMED.get(code, code)

    return re.sub(rb"\\([0-7]{1,3}|.)", replace, text)


def read_recording(name):
    connections = [[]]
    with open(name, "rb") as file:
        for line in file.read().split(b"\n"):
            line = line.rstrip(b"\r")
            if line == b"--":
                connections.append([])
            elif line and line[0:1] != b"#":
                connections[-1].append((chr(line[0]), unescape(line[2:])))
    return connections


def play(client, steps):
    seen = b""
    for number, (kind, data) in enumerate(steps):
        if kind == "S":
            client.sendall(data)
        elif kind == "X":
            return
        elif kind == "Z":
            while client.recv(65536):
                pass
            return
        else:
            while len(seen) < len(data) and data.startswith(seen):
                more = client.recv(65536)
                if not more:
                    complain("the client left in step %d instead of sending\n  %s" % (number, escape(data[:300])))
                    return
                seen += more
            if not seen.startswith(data):
                complain("the client sent\n  %s\ninstead of\n  %s" % (escape(seen[:600]), escape(data[:600])))
                return
            seen = seen[len(data) :]
    if seen or client.recv(1):
        complain("the client sent more than was recorded: " + escape(seen[:300]))


def replay(listener, name, tls):
    connections = read_recording(name)
    used = 0

    def serve(client, steps):
        try:
            if tls:
                client.settimeout(10)
                client = tls.wrap_socket(client, server_side=True)
                client.settimeout(None)
            play(client, steps)
        except OSError:
            pass  # a client that rejects the certificate, or was told to give up
        finally:
            client.close()

    while True:
        client, _ = listener.accept()
        if used >= len(connections):
            complain("one connection more than was recorded")
            client.close()
            continue
        threading.Thread(target=serve, args=(client, connections[used]), daemon=True).start()
        used += 1


def answer(listener, name):
    answers = {}
    for steps in read_recording(name):
        for (kind, request), (_, reply) in zip(steps[::2], steps[1::2]):
            # without the number of the command
            answers[request[4:]] = reply[4:]

    def serve(client):
        seen = b""
        while True:
            more = client.recv(65536)
            if not more:
                return
            seen += more
            while b"\r\n\r\n" in seen:
                request, _, seen = seen.partition(b"\r\n\r\n")
                reply = answers.get(request[4:] + b"\r\n\r\n")
                if reply is None and not request[4:].startswith((b"CLOSE-STATEMENT", b"LOGOUT")):
                    complain("this was not recorded\n  " + escape(request))
                    client.close()
                    return
                client.sendall(request[:4] + (reply or b"OK\r\n\r\n"))

    while True:
        client, _ = listener.accept()
        threading.Thread(target=serve, args=(client,), daemon=True).start()


def record(listener, logs, host, port):
    def pump(source, target, kind, log):
        try:
            while True:
                data = source.recv(65536)
                if not data:
                    break
                if log and log[-1][0] == kind:
                    log[-1][1] += data
                else:
                    log.append([kind, bytearray(data)])
                target.sendall(data)
        except OSError:
            pass
        for end in (source, target):
            try:
                end.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    while True:
        client, _ = listener.accept()
        server = socket.create_connection((host, port))
        log = []
        logs.append(log)
        threading.Thread(target=pump, args=(client, server, "C", log), daemon=True).start()
        threading.Thread(target=pump, args=(server, client, "S", log), daemon=True).start()


def silent(listener):
    clients = []
    while True:
        clients.append(listener.accept())


def main():
    mode, args = sys.argv[1], sys.argv[2:]
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen(16)
    logs = []
    if mode == "record":
        run = lambda: record(listener, logs, args[1], int(args[2]))
    elif mode == "answer":
        run = lambda: answer(listener, args[0])
    elif mode == "silent":
        run = lambda: silent(listener)
    else:
        tls = None
        if mode == "replay-tls":
            tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            tls.load_cert_chain(args[1], args[2])
        run = lambda: replay(listener, args[0], tls)
    threading.Thread(target=run, daemon=True).start()
    print(listener.getsockname()[1], flush=True)
    sys.stdin.read()
    if mode == "record":
        text = "--\n".join("".join("%s %s\n" % (kind, escape(data)) for kind, data in log) for log in logs)
        with open(args[0], "w", newline="\n") as file:
            file.write(text)
    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
