import json
import os
import re
import selectors
import signal
import subprocess
import sys
import tempfile
import time
import urllib.parse
from pathlib import Path

from network import Client, eventually, server, wait_done
from smoke import ppm, require


def test_extensions(binary, directory, logs):
    disk = directory / "ext.img"
    subprocess.run([binary, "--fs-init", str(disk), "8"], check=True, timeout=6)

    # 1. Verify Web UI, Halo convolution operators, Serial Verify, Dynamic Pool, LRU, Backups, Policies
    pixels = bytes((i * 29 + 13) % 256 for i in range(130 * 98 * 3))
    img = ppm(130, 98, pixels)

    with server(binary, disk, logs / "ext-server.log", 120) as port:
        admin = Client(port)
        html = admin.request("/")
        require(b"TileOS" in html and b"<canvas" in html, "GET / did not serve web/index.html")
        admin.login("admin")

        # Halo convolution operators byte-exact verification
        for op in ("blur", "sobel", "sharpen", "emboss"):
            jid = admin.submit(img, "high", op)
            wait_done(admin, jid)
            verify = admin.json(f"/api/jobs/{jid}/verify")
            require(verify["match"] is True and verify["diff_bytes"] == 0,
                    f"Halo op {op} mismatch vs serial: {verify}")

        # Dynamic worker pool scaling + policy benchmark
        scaled = admin.json("/api/admin/config", data=urllib.parse.urlencode({"workers": 6, "delay_ms": 0}).encode())
        require(scaled["worker_count"] == 6, f"expected 6 workers, got {scaled['worker_count']}")
        pbench = admin.json("/api/admin/policy-bench")
        require(len(pbench["policies"]) == 4, "policy benchmark did not return 4 policies")

        # FS overview & LRU block cache benchmark (§2.6)
        fs = admin.json("/api/admin/fs")
        require(fs["total_blocks"] > 0 and len(fs["bitmap"]) == 256, "bad fs overview")
        lru = admin.json("/api/admin/fs/lru-bench", data=b"")
        require(len(lru["points"]) == 5, "LRU benchmark missing points")
        require(lru["points"][-1]["hit_rate"] >= lru["points"][0]["hit_rate"],
                "LRU hit rate did not improve with capacity")

        # Full-disk consistent snapshot backup & restore (§2.6)
        snap = admin.json("/api/admin/backups", status=201, data=b"")
        restored = admin.json("/api/admin/backups/restore",
                              data=urllib.parse.urlencode({"name": snap["name"]}).encode())
        require(restored["restored"] is True and restored["verified_jobs"] >= 4,
                f"backup restore verification failed: {restored}")

        # Dynamic boost / pause / delete & inode reclamation
        admin.json("/api/admin/config", data=urllib.parse.urlencode({"delay_ms": 400, "workers": 4}).encode())
        j_ctrl = admin.submit(img, "normal", "invert")
        boost = admin.json(f"/api/jobs/{j_ctrl}/boost", data=b"")
        require(boost["boosted"] is True, "dynamic priority boost failed")
        wait_done(admin, j_ctrl)
        req_del = admin.opener.open(
            urllib.request.Request(f"{admin.base}/api/jobs/{j_ctrl}", method="DELETE"), timeout=3
        )
        require(req_del.code == 200, "DELETE job failed")

    # 2. Server Crash Recovery / Resume (§2.6)
    crash_disk = directory / "crash.img"
    subprocess.run([binary, "--fs-init", str(crash_disk), "8"], check=True, timeout=6)
    big_pixels = bytes((i * 19 + 5) % 256 for i in range(257 * 193 * 3))
    big_img = ppm(257, 193, big_pixels)

    cmd = [binary, "--serve", str(crash_disk), "0", "--delay-ms", "220"]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        with selectors.DefaultSelector() as sel:
            sel.register(proc.stdout, selectors.EVENT_READ)
            require(sel.select(8), "crash test server timed out")
        port = int(re.fullmatch(r"server_ready port=(\d+)\n", proc.stdout.readline())[1])
        c = Client(port)
        c.login("alice")
        jid = c.submit(big_img, "normal", "invert")

        def some_committed():
            st = c.json(f"/api/jobs/{jid}")["job"]
            return st if 2 <= st["completed"] < st["total"] else None

        mid = eventually(some_committed)
        require(mid["completed"] >= 2, "expected partial commit before crash")
        # Simulate sudden server crash with SIGKILL!
        proc.send_signal(signal.SIGKILL)
        proc.wait(timeout=5)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    # Restart server on same disk and confirm it resumes ONLY missing tiles!
    with server(binary, crash_disk, logs / "crash-resume-stderr.log", 20) as port:
        c = Client(port)
        c.login("alice")
        done = wait_done(c, jid)
        require(done["resumed_skipped"] >= 2, f"expected crash resume to skip committed tiles: {done}")
        verify = c.json(f"/api/jobs/{jid}/verify")
        require(verify["match"] is True and verify["diff_bytes"] == 0,
                f"resumed job failed serial verification: {verify}")


if __name__ == "__main__":
    import urllib.request
    binary = str(Path(sys.argv[1]).resolve())
    logs = Path(sys.argv[2])
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=logs) as tmp:
        test_extensions(binary, Path(tmp), logs)
    print("PASS: web UI, Halo convolutions, serial verify, dynamic scaling, LRU cache, backup/restore, policy bench, server crash resume")
