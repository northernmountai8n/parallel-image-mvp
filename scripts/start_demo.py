"""Local-only console for the Windows TileOS rehearsal launcher."""
import argparse
import base64
import io
import json
import os
import subprocess
import threading
import time
import webbrowser
from http.client import HTTPConnection, HTTPException
from http.server import ThreadingHTTPServer
from pathlib import Path

import qrcode
from lan_guest import Demo, Guest, NETWORKS
import ipaddress

ROOT = Path(__file__).resolve().parents[1]
PANEL = ROOT / "scripts/invite.html"


class Console(Guest):
    def do_GET(self):
        demo = self.server.demo
        host = "127.0.0.1:%d" % self.server.server_port
        if self.headers.get("Host") != host or self.headers.get("Origin", "http://"+host) != "http://"+host:
            return self.reply(403)
        if self.path == "/" and self.command == "GET":
            page = (ROOT / "web/index.html").read_bytes()
            return self.reply(200, page.replace(b"</body>", PANEL.read_bytes()+b"</body>"), "text/html; charset=utf-8")
        is_invite = self.path == "/invite"
        if not is_invite and not self.path.startswith("/api/"):
            return self.reply(404)
        if is_invite and self.headers.get("X-TileOS") != "invite":
            return self.reply(403)
        conn = HTTPConnection("127.0.0.1", demo.backend, timeout=90)
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 <= length <= 32*1024*1024:
                return self.reply(413)
            headers = {k:self.headers[k] for k in ("Cookie","Content-Type") if k in self.headers}
            if is_invite:
                conn.request("GET","/api/me",headers=headers)
                res = conn.getresponse()
                if res.status != 200 or not json.loads(res.read()).get("admin"):
                    return self.reply(403)
                if self.command == "POST":
                    demo.rotate()
                with demo.lock:
                    url = f"http://{demo.host}/#{demo.token}"
                    if getattr(demo, "qr_url", None) != url:
                        stream = io.BytesIO()
                        qrcode.make(url).save(stream,format="PNG")
                        demo.qr = "data:image/png;base64," + base64.b64encode(stream.getvalue()).decode()
                        demo.qr_url = url
                    info = dict(url=url,qr=demo.qr,host=demo.host,count=len(demo.jobs),
                                latest=demo.latest,present=time.monotonic()-demo.last_seen<12)
                return self.reply(200,json.dumps(info).encode(),"application/json")
            conn.request(self.command,self.path,self.rfile.read(length),headers)
            res = conn.getresponse()
            payload = res.read()
            self.send_response(res.status)
            for header in ("Set-Cookie","Content-Type","Content-Disposition"):
                if res.getheader(header):
                    self.send_header(header,res.getheader(header))
            self.send_header("Cache-Control","no-store")
            self.send_header("Content-Length",str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
        except (OSError,HTTPException,ValueError):
            self.reply(502)
        finally:
            conn.close()

    do_POST = do_GET


def get_address():
    script = """
    Get-NetIPConfiguration | Where-Object { $_.NetAdapter.HardwareInterface -and $_.IPv4DefaultGateway } |
      Sort-Object { $_.NetIPv4Interface.InterfaceMetric } |
      ForEach-Object { $_.IPv4Address.IPAddress }
    """
    addresses = subprocess.check_output(["powershell.exe","-NoProfile","-Command",script],text=True)
    for line in addresses.split():
        addr = ipaddress.IPv4Address(line)
        if any(addr in net for net in NETWORKS):
            return str(addr)
    raise SystemExit("No LAN detected. Connect to Wi-Fi or supply --bind.")


def start_backend(port):
    # Windows files are available under different prefixes in Docker Desktop and Ubuntu.
    cache = ROOT.parent / "verified-cache"
    distro = os.getenv("TILEOS_WSL", "docker-desktop" if cache.is_dir() else "Ubuntu")
    docker = distro == "docker-desktop"
    def mount(path):
        prefix = "/mnt/host/" if docker else "/mnt/"
        return prefix + path.drive[0].lower() + path.as_posix()[2:]
    cmd = ["wsl.exe","-d",distro,"--"]
    if docker:
        cmd += ["unshare","-m","--propagation","private"]
    cmd += ["sh",mount(ROOT/"scripts/start_backend.sh"),mount(ROOT),str(port),mount(cache) if docker else "-"]
    process = subprocess.Popen(cmd,stdin=subprocess.PIPE)
    try:
        for _ in range(240):
            if process.poll() is not None:
                raise RuntimeError("WSL startup failed. Check Linux tools and distribution.")
            try:
                with_socket = HTTPConnection("127.0.0.1",port,timeout=.5)
                with_socket.request("GET","/api/me")
                if with_socket.getresponse().status == 401:
                    return process
            except (HTTPException,OSError):
                pass
            finally:
                with_socket.close()
            time.sleep(.5)
        raise RuntimeError("Backend startup timed out")
    except BaseException:
        process.stdin.close()
        raise


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--bind")
    parser.add_argument("--backend",type=int,help="reuse an existing local TileOS port")
    parser.add_argument("--guest",type=int,default=8766)
    parser.add_argument("--console",type=int,default=18766)
    parser.add_argument("--no-browser",action="store_true")
    args=parser.parse_args()
    addr=ipaddress.IPv4Address(args.bind or get_address())
    if not (addr.is_loopback or any(addr in net for net in NETWORKS)):
        parser.error("Choose a private LAN address")
    import socket
    with socket.socket() as probe:
        if probe.connect_ex(("127.0.0.1",args.console)) == 0:
            print("Console port already in use. Close the previous demo before restarting.")
            return
    print("Guest network:",addr,flush=True)
    if not args.backend:
        with socket.socket() as sock:
            sock.bind(("127.0.0.1",0))
            port=sock.getsockname()[1]
        process=start_backend(port)
    else:
        port=args.backend
        process=None
    try:
        with ThreadingHTTPServer(("127.0.0.1",args.console),Console) as local, Demo((str(addr),args.guest),port) as guest:
            local.demo=guest
            threading.Thread(target=guest.serve_forever,daemon=True).start()
            url=f"http://127.0.0.1:{local.server_port}/"
            print("Open",url,"and sign in as admin. Ctrl+C stops the demo.",flush=True)
            if not args.no_browser:
                webbrowser.open(url)
            try:
                local.serve_forever()
            except KeyboardInterrupt:
                pass
            finally:
                guest.shutdown()
                guest.request_local("/api/logout",b"")
    finally:
        if process:
            process.stdin.close()
            process.wait(timeout=15)


if __name__=="__main__":
    main()
