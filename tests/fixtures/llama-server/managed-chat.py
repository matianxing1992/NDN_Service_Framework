#!/usr/bin/env python3
"""Toy llama-server transport peer for native child ownership checks."""

import argparse
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import signal
import time


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("-m", type=Path, required=True)
    parser.add_argument("--host", required=True, choices=["127.0.0.1"])
    parser.add_argument("--port", required=True, type=int)
    parser.add_argument("--alias", required=True)
    parser.add_argument("--n-gpu-layers", required=True, choices=["0"])
    parser.add_argument("--ctx-size", type=int)
    parser.add_argument("--threads", choices=["1"])
    parser.add_argument("--threads-batch", choices=["1"])
    parser.add_argument("--parallel", choices=["1"])
    args = parser.parse_args()
    delay_file = Path(__file__).with_suffix(".delay-ms")
    reply_delay = float(delay_file.read_text()) / 1000 if delay_file.is_file() else 0
    material = args.m.read_bytes()
    answer = args.alias if material.startswith(b"GGUF") else material.decode()
    secret = "Bearer " + os.environ["LLAMA_API_KEY"]

    class Handler(BaseHTTPRequestHandler):
        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            if self.headers.get("Authorization") != secret:
                self.reply(401, {"error": "unauthorized"})
            elif self.path == "/tokenize" and body == {"content": ""}:
                self.reply(200, {"tokens": []})
            elif self.path == "/v1/chat/completions" and body["model"] == args.alias:
                prompt = next(message["content"] for message in body["messages"]
                              if message["role"] == "user")
                with args.m.with_suffix(".requests").open("a") as stream:
                    stream.write(prompt + "\n")
                gate = args.m.with_suffix(".release-gate")
                if gate.is_file():
                    release = Path(gate.read_text())
                    deadline = time.monotonic() + 20
                    while not release.exists() and time.monotonic() < deadline:
                        time.sleep(0.01)
                    if not release.exists():
                        self.reply(504, {"error": "fixture release gate expired"})
                        return
                if prompt == "hold response":
                    time.sleep(30)
                if reply_delay:
                    time.sleep(reply_delay)
                content = answer
                if body.get("user") == "ndnsf-semantic-cache-test":
                    system = next((message["content"] for message in body["messages"]
                                   if message["role"] == "system"), "")
                    content = f"{answer}|{prompt}|{body['max_tokens']}|{system}"
                self.reply(200, {"choices": [{"message": {"content": content}}]})
            else:
                self.reply(400, {"error": "fixture request invalid"})

        def reply(self, status, response):
            data = json.dumps(response).encode()
            self.send_response(status)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def log_message(self, *_args):
            pass

    def stop(_signal, _frame):
        raise SystemExit(0)

    signal.signal(signal.SIGTERM, stop)
    with HTTPServer((args.host, args.port), Handler) as server:
        args.m.with_suffix(".pid").write_text(str(os.getpid()))
        with args.m.with_suffix(".pids").open("a") as stream:
            stream.write(f"{os.getpid()}\n")
        server.serve_forever()


if __name__ == "__main__":
    main()
