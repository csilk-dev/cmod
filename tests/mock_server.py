#!/usr/bin/env python3
"""Mock LLM API server for cmod end-to-end tests.

Endpoints (OpenAI-compatible + Anthropic + Gemini + embeddings + rerank):
  POST /v1/chat/completions      -> sync or SSE stream based on body "stream"
  POST /v1/embeddings            -> embeddings response
  POST /v1/rerank                -> Cohere-style rerank response
  POST /v1/messages              -> Anthropic-style response
  POST /v1beta/models/*:generateContent -> Gemini-style response
  GET  /headers                  -> echoes received headers as JSON (for auth test)
  POST /slow                     -> sleeps (for timeout test)
  POST /big                      -> returns 2MB body (for size-cap test)

Usage: mock_server.py <port>   (prints "READY" on stdout when listening)
"""
import json
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SSE_CHUNKS = [
    {"id": "chatcmpl-mock", "object": "chat.completion.chunk",
     "choices": [{"index": 0, "delta": {"role": "assistant", "content": "Hello"},
                  "finish_reason": None}]},
    {"id": "chatcmpl-mock", "object": "chat.completion.chunk",
     "choices": [{"index": 0, "delta": {"content": " world"}, "finish_reason": None}]},
    {"id": "chatcmpl-mock", "object": "chat.completion.chunk",
     "choices": [{"index": 0, "delta": {"tool_calls": [
         {"index": 0, "id": "call_1", "type": "function",
          "function": {"name": "get_weather", "arguments": ""}}]}, "finish_reason": None}]},
    {"id": "chatcmpl-mock", "object": "chat.completion.chunk",
     "choices": [{"index": 0, "delta": {"tool_calls": [
         {"index": 0, "function": {"arguments": "{\"city\":\"Paris\"}"}}]},
         "finish_reason": None}]},
    {"id": "chatcmpl-mock", "object": "chat.completion.chunk",
     "choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}],
     "usage": {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15}},
]

SYNC_RESPONSE = {
    "id": "chatcmpl-mock", "object": "chat.completion", "created": 1700000000,
    "model": "mock-model",
    "choices": [{"index": 0, "message": {"role": "assistant", "content": "Hello world"},
                 "finish_reason": "stop"}],
    "usage": {"prompt_tokens": 9, "completion_tokens": 2, "total_tokens": 11},
}

TOOL_SYNC_RESPONSE = {
    "id": "chatcmpl-mock", "object": "chat.completion", "created": 1700000000,
    "model": "mock-model",
    "choices": [{"index": 0, "message": {"role": "assistant", "content": None,
                 "tool_calls": [{"id": "call_1", "type": "function",
                                 "function": {"name": "get_weather",
                                              "arguments": "{\"city\":\"Paris\"}"}}]},
                 "finish_reason": "tool_calls"}],
    "usage": {"prompt_tokens": 9, "completion_tokens": 8, "total_tokens": 17},
}

ERROR_429 = {"error": {"message": "Rate limited", "type": "rate_limit_error", "code": "rate_limit_exceeded"}}

EMBED_RESPONSE = {
    "object": "list",
    "data": [{"object": "embedding", "index": 0, "embedding": [0.1, 0.2, 0.3]},
             {"object": "embedding", "index": 1, "embedding": [0.4, 0.5, 0.6]}],
    "model": "text-embedding-3-small",
    "usage": {"prompt_tokens": 5, "total_tokens": 5},
}

RERANK_RESPONSE = {
    "id": "rerank-mock",
    "results": [{"index": 1, "relevance_score": 0.99},
                {"index": 0, "relevance_score": 0.42}],
    "meta": {"billed_units": {"search_units": 1}},
}

ANTHROPIC_RESPONSE = {
    "id": "msg_mock", "type": "message", "role": "assistant",
    "content": [{"type": "text", "text": "Bonjour"}],
    "model": "claude-mock", "stop_reason": "end_turn",
    "usage": {"input_tokens": 12, "output_tokens": 3},
}

ANTHROPIC_SSE = (
    "event: message_start\n"
    'data: {"type":"message_start","message":{"id":"msg_mock","usage":{"input_tokens":12,"output_tokens":1}}}\n\n'
    "event: content_block_start\n"
    'data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}\n\n'
    "event: content_block_delta\n"
    'data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Bon"}}\n\n'
    "event: content_block_delta\n"
    'data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"jour"}}\n\n'
    "event: content_block_stop\n"
    'data: {"type":"content_block_stop","index":0}\n\n'
    "event: message_delta\n"
    'data: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":3}}\n\n'
    "event: message_stop\n"
    'data: {"type":"message_stop"}\n\n'
)

GEMINI_RESPONSE = {
    "candidates": [{"content": {"role": "model", "parts": [{"text": "Hi from Gemini"}]},
                    "finishReason": "STOP", "index": 0}],
    "usageMetadata": {"promptTokenCount": 4, "candidatesTokenCount": 4, "totalTokenCount": 8},
    "modelVersion": "gemini-mock",
}

GEMINI_SSE = (
    'data: {"candidates":[{"content":{"parts":[{"text":"Hi from "}]},"index":0}]}\n\n'
    'data: {"candidates":[{"content":{"parts":[{"text":"Gemini"}]},"index":0}]}\n\n'
    'data: {"candidates":[{"content":{"parts":[]},"finishReason":"STOP","index":0}],'
    '"usageMetadata":{"promptTokenCount":4,"candidatesTokenCount":4,"totalTokenCount":8}}\n\n'
)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def setup(self):
        super().setup()
        # disable Nagle: small JSON responses must not wait 40ms on delayed ACK
        import socket as _s
        self.connection.setsockopt(_s.IPPROTO_TCP, _s.TCP_NODELAY, 1)

    def log_message(self, *a):
        pass

    def _read_body(self):
        n = int(self.headers.get("Content-Length", 0))
        return self.rfile.read(n) if n else b""

    def _send_json(self, obj, status=200, extra_headers=None):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        for k, v in (extra_headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def _send_sse(self, text):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()
        for line in text.split("\n\n"):
            if not line.strip():
                continue
            payload = (line + "\n\n").encode()
            self.wfile.write(("%x\r\n" % len(payload)).encode() + payload + b"\r\n")
        self.wfile.write(b"0\r\n\r\n")

    def do_GET(self):
        if self.path == "/headers":
            hdrs = {k: v for k, v in self.headers.items()}
            self._send_json({"headers": hdrs})
        elif self.path == "/ready":
            self._send_json({"ok": True})
        else:
            self._send_json({"error": {"message": "not found"}}, status=404)

    def do_POST(self):
        body = self._read_body()
        try:
            req = json.loads(body) if body else {}
        except Exception:
            req = {}

        path = self.path.split("?", 1)[0]  # strip query string (e.g. ?alt=sse)
        if path.endswith("/chat/completions"):
            if req.get("stream"):
                chunks = "\n\n".join("data: " + json.dumps(c) for c in SSE_CHUNKS) + "\n\ndata: [DONE]\n\n"
                self._send_sse(chunks)
            elif req.get("messages") and any(
                    m.get("role") == "tool" for m in req.get("messages", [])):
                self._send_json(SYNC_RESPONSE)
            elif req.get("tools"):
                self._send_json(TOOL_SYNC_RESPONSE)
            else:
                self._send_json(SYNC_RESPONSE)
        elif path.endswith("/embeddings"):
            self._send_json(EMBED_RESPONSE)
        elif path.endswith("/rerank"):
            self._send_json(RERANK_RESPONSE)
        elif path.endswith("/messages"):
            if req.get("stream"):
                self._send_sse(ANTHROPIC_SSE)
            else:
                self._send_json(ANTHROPIC_RESPONSE)
        elif "/models/" in self.path.split("?")[0] and self.path.split("?")[0].endswith(":generateContent"):
            self._send_json(GEMINI_RESPONSE)
        elif "/models/" in self.path.split("?")[0] and self.path.split("?")[0].endswith(":streamGenerateContent"):
            self._send_sse(GEMINI_SSE)
        elif self.path.split("?")[0] == "/limited":
            self._send_json(ERROR_429, status=429, extra_headers={"Retry-After": "1"})
        elif self.path.split("?")[0] == "/slow":
            time.sleep(5)
            self._send_json({"ok": True})
        elif self.path.split("?")[0] == "/big":
            body = b"x" * (2 * 1024 * 1024)
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path == "/echo":
            self._send_json({"received": req,
                             "auth": self.headers.get("Authorization"),
                             "x_api_key": self.headers.get("x-api-key"),
                             "x_goog": self.headers.get("x-goog-api-key"),
                             "anthropic_version": self.headers.get("anthropic-version")})
        else:
            self._send_json({"error": {"message": "not found"}}, status=404)


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 18080
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print("READY", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
