"""Opt-in, single-invitation LAN client for a local TileOS demo."""
import argparse
import io
import ipaddress
import json
import re
import secrets
import threading
import tempfile
import time
from http.client import HTTPConnection, HTTPException
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from PIL import Image, ImageOps

PAGE = Path(__file__).with_name("guest.html").read_bytes()
NETWORKS = [ipaddress.ip_network(n) for n in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")]
SUBMIT = re.compile(r"/submit/(invert|grayscale|blur|sobel|sharpen|emboss|rotate90)/(normal|high)")


class Demo(ThreadingHTTPServer):
    def __init__(self, address, port):
        self.backend = port
        self.token = secrets.token_urlsafe(24)
        self.jobs = set()
        self.last_seen = 0
        self.latest = None
        self.lock = threading.Lock()
        self.cookie = ""
        self.login()
        super().__init__(address, Guest)
        self.host = "%s:%s" % self.server_address

    def rotate(self):
        with self.lock:
            self.token = secrets.token_urlsafe(24)
            self.jobs.clear()
            self.latest = None
            self.last_seen = 0

    def request_local(self, path, data=None):
        conn = HTTPConnection("127.0.0.1", self.backend, timeout=10)
        try:
            headers = {"Cookie": self.cookie, "Content-Type": "application/octet-stream"}
            if path == "/api/login":
                headers["Content-Type"] = "application/x-www-form-urlencoded"
            conn.request("GET" if data is None else "POST", path, data, headers)
            response = conn.getresponse()
            body = response.read()
            if path == "/api/login" and response.status == 200:
                self.cookie = response.getheader("Set-Cookie").split(";")[0]
            return response.status, body
        finally:
            conn.close()

    def login(self):
        status, data = self.request_local("/api/login", b"user=bob&password=bob-demo")
        if status != 200 or json.loads(data)["admin"] or not self.cookie:
            raise RuntimeError("TileOS Bob login failed")


class Guest(BaseHTTPRequestHandler):
    timeout = 15

    def log_request(self, code="-", size="-"):
        # Keep the invitation visible during polling.
        pass

    def reply(self, status, body=b"", mime="text/plain"):
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Frame-Options", "DENY")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        demo = self.server
        if self.headers.get("Host") != demo.host or self.headers.get("Origin", "http://" + demo.host) != "http://" + demo.host:
            return self.reply(403)
        if self.command == "GET" and self.path == "/":
            return self.reply(200, PAGE, "text/html; charset=utf-8")
        if not secrets.compare_digest(self.headers.get("X-Invitation", "").encode(), demo.token.encode()):
            return self.reply(403)
        demo.last_seen = time.monotonic()
        if self.path == "/presence" and self.command == "GET":
            return self.reply(200, b"{}", "application/json")
        try:
            if self.command == "POST":
                return self.submit()
            route = re.fullmatch(r"/job/([1-9][0-9]{0,9})(/result|/verify)?", self.path)
            if not route or int(route[1]) not in demo.jobs:
                return self.reply(404)
            status, body = demo.request_local("/api/jobs/" + route[1] + (route[2] or ""))
            if status != 200:
                return self.reply(status)
            if route[2] == "/result":
                png = io.BytesIO()
                with Image.open(io.BytesIO(body)) as image:
                    image.save(png, "PNG")
                return self.reply(200, png.getvalue(), "image/png")
            if not route[2]:
                job = json.loads(body)["job"]
                body = json.dumps({k: job[k] for k in ("status", "total", "completed")}).encode()
            return self.reply(200, body, "application/json")
        except (OSError, HTTPException, ValueError, KeyError):
            return self.reply(502)

    do_POST = do_GET

    def submit(self):
        match = SUBMIT.fullmatch(self.path)
        if not match:
            return self.reply(404)
        size = int(self.headers.get("Content-Length", "0"))
        if not 0 < size <= 8 * 1024 * 1024:
            return self.reply(413)
        data = self.rfile.read(size)
        try:
            with Image.open(io.BytesIO(data), formats=["PNG", "JPEG"]) as original:
                if original.width * original.height > 20000000:
                    return self.reply(413)
                image = ImageOps.exif_transpose(original).convert("RGB")
                image.thumbnail((384, 384))
                ppm = io.BytesIO()
                image.save(ppm, "PPM")
        except (OSError, ValueError, Image.DecompressionBombError):
            return self.reply(422)
        demo = self.server
        with demo.lock:
            if self.headers.get("X-Invitation") != demo.token:
                return self.reply(403)
            if len(demo.jobs) >= 10:
                return self.reply(429)
            path = f"/api/jobs?operation={match[1]}&priority={match[2]}"
            status, body = demo.request_local(path, ppm.getvalue())
            if status == 202:
                demo.latest = json.loads(body)["id"]
                demo.jobs.add(demo.latest)
        self.reply(status, body if status == 202 else b"", "application/json")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--bind", required=True, type=ipaddress.IPv4Address)
    parser.add_argument("--backend", type=int, default=8080)
    parser.add_argument("--port", type=int, default=8765)
    args = parser.parse_args()
    if not (args.bind.is_loopback or any(args.bind in net for net in NETWORKS)):
        parser.error("Use a single private IPv4 address")
    with Demo((str(args.bind), args.port), args.backend) as server:
        url = f"http://{server.host}/#{server.token}"
        print(url, flush=True)
        qr_dir = tempfile.TemporaryDirectory()
        try:
            import qrcode
            qr = qrcode.QRCode(border=3)
            qr.add_data(url)
            qr_file = Path(qr_dir.name) / "TileOS.png"
            qr.make_image().save(str(qr_file))
            print("QR image:", qr_file, flush=True)
            qr.print_ascii(invert=True)
        except (ImportError, UnicodeError):
            print("Use the link above or install qrcode.")
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            qr_dir.cleanup()
            try:
                server.request_local("/api/logout", b"")
            except (OSError, HTTPException):
                pass
