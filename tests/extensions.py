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
import urllib.request
from pathlib import Path

from network import Client, eventually, server, wait_done
from smoke import ppm, require


def test_extensions(binary, directory, logs):
    disk = directory / "ext.img"
    subprocess.run([binary, "--fs-init", str(disk), "8"], check=True, timeout=6)

    pixels = bytes((i * 29 + 13) % 256 for i in range(130 * 98 * 3))
    img = ppm(130, 98, pixels)
    snap_name = None
    first_job_id = None

    # 1. Core extensions + busy backup restore guard + fsck + crash-stage lab + speedup + decision + quota
    with server(binary, disk, logs / "ext-server.log", 120) as port:
        admin = Client(port)
        alice = Client(port)
        html = admin.request("/")
        require(b"TileOS" in html and b"<canvas" in html, "GET / did not serve web/index.html")
        admin.login("admin")
        alice.login("alice")

        # Halo convolution operators byte-exact verification
        for op in ("blur", "sobel", "sharpen", "emboss"):
            jid = admin.submit(img, "high", op)
            if first_job_id is None:
                first_job_id = jid
            wait_done(admin, jid)
            verify = admin.json(f"/api/jobs/{jid}/verify")
            require(verify["match"] is True and verify["diff_bytes"] == 0,
                    f"Halo op {op} mismatch vs serial: {verify}")

        # Verify dispatch decision records exist in admin events
        ev_snap = admin.json("/api/admin/events")
        dispatches = [e for e in ev_snap["events"] if e["type"] == "dispatch"]
        require(dispatches and "decision" in dispatches[0], "dispatch decision snapshot missing")
        require(dispatches[0]["decision"]["reason"] and dispatches[0]["decision"]["idle_pids"],
                f"incomplete dispatch decision: {dispatches[0]['decision']}")

        # Dynamic worker pool scaling + policy benchmark
        scaled = admin.json("/api/admin/config", data=urllib.parse.urlencode({"workers": 6, "delay_ms": 0}).encode())
        require(scaled["worker_count"] == 6, f"expected 6 workers, got {scaled['worker_count']}")
        pbench = admin.json("/api/admin/policy-bench")
        require(len(pbench["policies"]) == 5 and pbench["source"] == "real_linux_workers",
                "policy benchmark did not run five real policies")

        # Real 1/2/4/8 multi-worker speedup benchmark
        sbench = admin.json("/api/admin/speedup-bench",
                            data=urllib.parse.urlencode({"operation": "sobel", "width": 128, "height": 128, "rounds": 1}).encode())
        require([p["workers"] for p in sbench["points"]] == [1, 2, 4, 8], f"bad speedup points: {sbench}")
        require(all(p["elapsed_ms"] > 0 and p["ipc_bytes"] > 0 and p["serial_match"] for p in sbench["points"]),
                f"invalid speedup benchmark data: {sbench}")

        # FS overview, live fsck, crash-stage consistency lab, & LRU benchmark
        fs = admin.json("/api/admin/fs")
        require(fs["total_blocks"] > 0 and len(fs["bitmap"]) == 256, "bad fs overview")
        fsck = admin.json("/api/admin/fs/fsck")
        require(fsck["ok"] is True and fsck["orphan_blocks"] == 0 and fsck["cross_linked_blocks"] == 0,
                f"live fsck failed: {fsck}")
        crash_results = []
        for stage in ("before_block_write", "after_block_write", "before_meta_publish"):
            cres = admin.json("/api/admin/fs/crash-test", data=urllib.parse.urlencode({"stage": stage}).encode())
            require(cres["actual_process_crash"] is True and cres["power_loss_test"] is False and
                    cres["crash_triggered"] is True and cres["half_written_leaked"] is False and
                    cres["fsck"]["ok"] is True and cres["byte_exact_ok"] is True and cres["verified_jobs"] >= 4,
                    f"crash consistency lab failed at {stage}: {cres}")
            crash_results.append(cres)
        (logs / "storage-crash.json").write_text(json.dumps(crash_results, indent=2))

        lru = admin.json("/api/admin/fs/lru-bench", data=b"")
        require(len(lru["points"]) == 5 and lru["points"][-1]["hit_rate"] >= lru["points"][0]["hit_rate"],
                f"LRU benchmark failed: {lru}")

        # Enforced per-user disk quota & rejection test
        admin.json("/api/admin/quota", data=urllib.parse.urlencode({"user": "alice", "limit_kb": 16}).encode())
        q_err = alice.json("/api/jobs?operation=invert&priority=normal", 507, img, "application/octet-stream")
        require(q_err.get("quota_exceeded") is True, f"expected quota rejection, got {q_err}")
        admin.json("/api/admin/quota", data=urllib.parse.urlencode({"user": "alice", "limit_kb": 0}).encode())

        # Create snapshot while idle
        snap = admin.json("/api/admin/backups", status=201, data=b"")
        snap_name = snap["name"]

        # Submit a slow job and verify backup restore is FORBIDDEN (409) while jobs/workers are busy!
        admin.json("/api/admin/config", data=urllib.parse.urlencode({"delay_ms": 450, "workers": 4}).encode())
        j_busy = admin.submit(img, "normal", "invert")
        admin.json("/api/admin/backups/restore", 409, urllib.parse.urlencode({"name": snap_name}).encode())
        boost = admin.json(f"/api/jobs/{j_busy}/boost", data=b"")
        require(boost["boosted"] is True, "dynamic priority boost failed")
        wait_done(admin, j_busy)

    # Verify CLI --fs-fsck on disk image
    subprocess.run([binary, "--fs-fsck", str(disk)], check=True, timeout=6)

    # 2. Cross-restart backup manifest persistence & restore verification
    with server(binary, disk, logs / "ext-restart-backup.log", 0) as port:
        admin = Client(port)
        admin.login("admin")
        backups = admin.json("/api/admin/backups")
        require(any(b["name"] == snap_name for b in backups), f"backup manifest lost after restart: {backups}")
        restored = admin.json("/api/admin/backups/restore",
                              data=urllib.parse.urlencode({"name": snap_name}).encode())
        require(restored["restored"] is True and restored["fsck_ok"] is True and restored["verified_jobs"] == 4,
                f"cross-restart restore failed: {restored}")
        # Verify post-snapshot job (j_busy) is gone and pre-snapshot job matches serial byte-for-byte
        jobs_after = admin.json("/api/jobs")
        require(len(jobs_after) == 4, f"expected 4 jobs after restoring snapshot, got {len(jobs_after)}")
        verify = admin.json(f"/api/jobs/{first_job_id}/verify")
        require(verify["match"] is True and verify["diff_bytes"] == 0, "post-restore serial verify failed")
        reused_id = admin.submit(img, "normal", "invert")
        require(reused_id == j_busy, "restored image should safely reuse post-snapshot job ID")
        wait_done(admin, reused_id)
        require(admin.json(f"/api/jobs/{reused_id}/verify")["match"], "observer ledger rejected restored job namespace")
        req_del = admin.opener.open(
            urllib.request.Request(f"{admin.base}/api/jobs/{first_job_id}", method="DELETE"), timeout=3
        )
        require(req_del.code == 200, "DELETE job failed")

    # Exercise unchanged and swapped output dimensions across partial recovery.
    width, height = 257, 193
    pixels = bytes((i * 19 + 5) % 256 for i in range(width * height * 3))
    image = ppm(width, height, pixels)
    rotated = bytearray()
    for x in range(width):
        for y in range(height - 1, -1, -1):
            offset = (y * width + x) * 3
            rotated.extend(pixels[offset:offset + 3])
    test_resume(binary, directory, logs, "invert", image, ppm(width, height, bytes(255 - value for value in pixels)))
    test_resume(binary, directory, logs, "rotate90", image, ppm(height, width, rotated))


def test_resume(binary, directory, logs, operation, image, expected):
    crash_disk = directory / f"crash-{operation}.img"
    subprocess.run([binary, "--fs-init", str(crash_disk), "8"], check=True, timeout=6)

    cmd = [binary, "--serve", str(crash_disk), "0", "--delay-ms", "220"]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        with selectors.DefaultSelector() as sel:
            sel.register(proc.stdout, selectors.EVENT_READ)
            require(sel.select(8), "crash test server timed out")
        port = int(re.fullmatch(r"server_ready port=(\d+)\n", proc.stdout.readline())[1])
        c = Client(port)
        c.login("alice")
        jid = c.submit(image, "normal", operation)

        def some_committed():
            st = c.json(f"/api/jobs/{jid}")["job"]
            return st if 2 <= st["completed"] < st["total"] else None

        mid = eventually(some_committed)
        proc.send_signal(signal.SIGKILL)
        proc.wait(timeout=5)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    with server(binary, crash_disk, logs / f"crash-resume-{operation}.log", 20) as port:
        c = Client(port)
        c.login("alice")
        done = wait_done(c, jid)
        require(done["resumed_skipped"] >= mid["completed"], f"expected crash resume to skip committed tiles: {done}")
        require((done["width"], done["height"]) == tuple(map(int, expected.split(b"\n", 2)[1].split())),
                f"wrong persisted output dimensions for {operation}: {done}")
        require(c.request(f"/api/jobs/{jid}/input") == image, f"{operation} changed the persisted original")
        require(c.request(f"/api/jobs/{jid}/result") == expected, f"wrong resumed {operation} result")
        verify = c.json(f"/api/jobs/{jid}/verify")
        require(verify["match"] is True and verify["diff_bytes"] == 0,
                f"resumed job failed serial verification: {verify}")


if __name__ == "__main__":
    binary = str(Path(sys.argv[1]).resolve())
    logs = Path(sys.argv[2])
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=logs) as tmp:
        test_extensions(binary, Path(tmp), logs)
    print("PASS: web UI, Halo convolutions, decision replay, real speedup bench, fsck & crash-stage lab, enforced quota, cross-restart backup restore, invert and rotation crash resume")
