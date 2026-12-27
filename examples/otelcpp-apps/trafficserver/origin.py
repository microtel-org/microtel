#!/usr/bin/env python3
# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
"""The server behind Traffic Server: writes each request's path and headers to the
file named on the command line, and answers /status/<code>/... with that code."""

import http.server
import json
import sys
import threading


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    lock = threading.Lock()

    def do_GET(self):
        with self.lock, open(sys.argv[1], "a", encoding="utf-8") as log:
            log.write(json.dumps({"path": self.path, "headers": self.headers.items()}) + "\n")
        self.rfile.read(int(self.headers.get("Content-Length", 0)))
        parts = self.path.split("/")
        self.send_response(int(parts[2]) if parts[1] == "status" else 200)
        self.send_header("Content-Length", "0")
        self.end_headers()

    do_POST = do_GET


http.server.ThreadingHTTPServer(("", 8000), Handler).serve_forever()
