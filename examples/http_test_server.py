#!/usr/bin/env python3
"""hiredist_beast_http 示例/测试用 HTTP 服务端。

特性：
  - HTTP/1.1 keep-alive，可观察客户端连接池是否复用连接
  - 控制台日志：监听地址、accept 序号、每次请求与响应
  - /stats 返回累计 accept / 请求次数

接口：
  GET  /            200 "ok"
  POST /echo        200，原样返回请求体
  GET  /close       200，响应头 Connection: close
  GET  /stale       200（声称 keep-alive，响应后立即断开，模拟陈旧长连接）
  GET  /slow        延迟 0.5s 后响应（用于测试 timeout_ms）
  GET  /stats       200 "accepted=<N> requests=<M>"

用法：
  python3 http_test_server.py [port]     # 默认 8080
"""

import socketserver
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

LOCK = threading.Lock()
ACCEPTED = 0
REQUESTS = 0


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def setup(self):
        """每个 TCP 连接建立时调用一次，用于统计 accept 次数。"""
        global ACCEPTED
        super().setup()
        with LOCK:
            ACCEPTED += 1
            n = ACCEPTED
        print("[server] accept #%d from %s:%d" %
              (n, self.client_address[0], self.client_address[1]), flush=True)

    def log_message(self, fmt, *args):
        # 关闭默认日志，使用下面的结构化日志
        pass

    def handle(self):
        # 客户端超时/主动断开时 rfile.readline 会抛 ConnectionResetError，
        # 这里吞掉，避免服务端日志出现无意义的 traceback
        try:
            super().handle()
        except (ConnectionResetError, BrokenPipeError):
            pass

    def _send(self, code, body, extra_headers=None):
        data = body.encode("utf-8") if isinstance(body, str) else body
        try:
            self.send_response(code)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(data)))
            if extra_headers:
                for k, v in extra_headers.items():
                    self.send_header(k, v)
            self.end_headers()
            self.wfile.write(data)
            self.wfile.flush()
        except OSError:
            # 客户端可能已超时/主动断开（如 /slow 场景）
            self.close_connection = True

    def do_GET(self):
        global REQUESTS
        with LOCK:
            REQUESTS += 1
            rid = REQUESTS

        path = self.path.split("?")[0]
        keep = "keep-alive" if self.close_connection is False else "close"

        if path == "/stats":
            with LOCK:
                body = "accepted=%d requests=%d" % (ACCEPTED, REQUESTS)
            self._send(200, body)
            print("[server] #%d GET /stats -> 200 (%s) %s" %
                  (rid, keep, body), flush=True)
            return

        if path == "/slow":
            time.sleep(0.5)
            self._send(200, "slow-ok")
            print("[server] #%d GET /slow -> 200 (%s) after 500ms" %
                  (rid, keep), flush=True)
            return

        if path == "/close":
            self.close_connection = True
            self._send(200, "bye", {"Connection": "close"})
            print("[server] #%d GET /close -> 200 (close)" % rid, flush=True)
            return

        if path == "/stale":
            # 声称 keep-alive（不发送 Connection: close），响应后由服务端断开：
            # 客户端会把它放进连接池，下次复用时触发 stale 重试。
            self._send(200, "stale-body")
            self.close_connection = True
            print("[server] #%d GET /stale -> 200 (keep-alive claimed, "
                  "closing now)" % rid, flush=True)
            return

        if path == "/status/404":
            self._send(404, "not-found")
            print("[server] #%d GET /status/404 -> 404 (%s)" %
                  (rid, keep), flush=True)
            return

        self._send(200, "ok")
        print("[server] #%d GET / -> 200 (%s)" % (rid, keep), flush=True)

    def do_POST(self):
        global REQUESTS
        with LOCK:
            REQUESTS += 1
            rid = REQUESTS

        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length) if length else b""
        path = self.path.split("?")[0]

        if path == "/echo":
            self._send(200, body)
            print("[server] #%d POST /echo -> 200 (%d bytes)" %
                  (rid, len(body)), flush=True)
            return

        self._send(404, "not-found")
        print("[server] #%d POST %s -> 404" % (rid, path), flush=True)


class Server(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8080
    srv = Server(("127.0.0.1", port), Handler)
    print("[server] listening on http://127.0.0.1:%d" % srv.server_address[1],
          flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        with LOCK:
            print("[server] stopping (accepted=%d requests=%d)" %
                  (ACCEPTED, REQUESTS), flush=True)
        srv.server_close()


if __name__ == "__main__":
    main()
