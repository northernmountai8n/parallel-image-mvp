import concurrent.futures
from hashlib import sha256
import http.cookiejar
import json
import re
import selectors
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from contextlib import contextmanager
from pathlib import Path

from smoke import ppm, require


class Client:
    def __init__(self, port):
        self.base = f"http://127.0.0.1:{port}"
        self.opener = urllib.request.build_opener(
            urllib.request.ProxyHandler({}),
            urllib.request.HTTPCookieProcessor(http.cookiejar.CookieJar()),
        )

    def request(self, path, status=200, data=None, content=None):
        headers = {} if content is None else {"Content-Type": content}
        req = urllib.request.Request(self.base + path, data=data, headers=headers)
        try:
            response = self.opener.open(req, timeout=3)
        except urllib.error.HTTPError as error:
            response = error
        with response:
            body = response.read()
            require(response.code == status, f"{path}: expected {status}, got {response.code} {body[:120]}")
            return body

    def json(self, path, status=200, data=None, content=None):
        return json.loads(self.request(path, status, data, content))

    def login(self, name):
        data = urllib.parse.urlencode({"user": name, "password": name + "-demo"}).encode()
        return self.json("/api/login", data=data)

    def submit(self, image, priority="normal", operation="invert"):
        return self.json(f"/api/jobs?operation={operation}&priority={priority}", 202,
                         image, "application/octet-stream")["id"]


@contextmanager
def server(binary, image, stderr_path, delay=0):
    command = [binary, "--serve", str(image), "0", "--delay-ms", str(delay)]
    with stderr_path.open("w", encoding="utf-8") as log, subprocess.Popen(
        command, stdout=subprocess.PIPE, stderr=log, text=True
    ) as process:
        try:
            with selectors.DefaultSelector() as selector:
                selector.register(process.stdout, selectors.EVENT_READ)
                require(selector.select(8), "server readiness timed out")
            line = process.stdout.readline()
            ready = re.fullmatch(r"server_ready port=(\d+)\n", line)
            require(ready, f"server did not start: {line!r}; see {stderr_path}")
            yield int(ready[1])
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
                    raise RuntimeError("graceful server stop timed out")
            require(process.returncode == 0, f"server failed, see {stderr_path}")


def eventually(callback):
    end = time.monotonic() + 10
    while time.monotonic() < end:
        value = callback()
        if value:
            return value
        time.sleep(0.012)
    raise RuntimeError("timed out polling for the expected state")


def wait_done(client, job):
    def completed():
        state = client.json(f"/api/jobs/{job}")["job"]
        require(state["status"] != "failed", f"job {job} failed")
        return state if state["status"] == "completed" else None
    return eventually(completed)


def test_network(binary, disk, logs):
    normal_pixels = bytes((index * 17 + 15) % 256 for index in range(257 * 129 * 3))
    high_pixels = bytes((index * 31 + 72) % 256 for index in range(129 * 65 * 3))
    normal = ppm(257, 129, normal_pixels)
    high = ppm(129, 65, high_pixels)
    normal_result = ppm(257, 129, bytes(255 - byte for byte in normal_pixels))
    high_result = ppm(129, 65, bytes(255 - byte for byte in high_pixels))
    with server(binary, disk, logs / "server-stderr.log", 550) as port:
        alice, bob, admin, visitor = (Client(port) for _ in range(4))
        visitor.json("/api/jobs", 401)
        visitor.json("/api/login", 401, b"user=alice&password=bad")
        require(alice.login("alice")["admin"] is False, "bad Alice role")
        bob.login("bob")
        require(admin.login("admin")["admin"] is True, "bad administrator role")
        alice.json("/api/jobs?operation=invert&priority=normal", 422, b"garbage",
                   "application/octet-stream")
        job1 = alice.submit(normal)

        def saturated():
            state = admin.json("/api/admin/state")
            return state if len(state["workers"]) == 4 and state["normal"] and all(
                worker["current"] and worker["current"]["job"] == job1 for worker in state["workers"]
            ) else None

        initial = eventually(saturated)
        job2 = bob.submit(high, "high")
        require(job2 != job1, "job IDs collided")
        require([job["id"] for job in alice.json("/api/jobs")] == [job1], "Alice sees another user's job")
        require([job["id"] for job in bob.json("/api/jobs")] == [job2], "Bob sees another user's job")
        for suffix in ("", "/events", "/result", "/tiles/0"):
            alice.json(f"/api/jobs/{job2}{suffix}", 404)
        alice.json("/api/admin/state", 403)
        alice.json("/api/admin/terminate", 403, b"")
        alice.json(f"/api/jobs/{job1}/result", 409)

        def busy_high():
            state = admin.json("/api/admin/state")
            return next((worker for worker in state["workers"] if worker["current"] and
                         worker["current"]["job"] == job2), None)

        target = eventually(busy_high)
        tile = target["current"]
        args = {"pid": target["pid"], "job": job2, "tile": tile["tile"], "attempt": tile["attempt"]}
        stale = {**args, "attempt": tile["attempt"] + 1}
        admin.json("/api/admin/terminate", 409, urllib.parse.urlencode(stale).encode())
        admin.json("/api/admin/terminate", 202, urllib.parse.urlencode(args).encode())
        view1, view2 = wait_done(alice, job1), wait_done(bob, job2)
        require(view1["completed"] == 15 and view2["completed"] == 6, "bad completion count")
        before_restart = alice.request(f"/api/jobs/{job1}/result")
        require(before_restart == normal_result, "normal output wrong")
        require(bob.request(f"/api/jobs/{job2}/result") == high_result, "high output wrong")
        require(bob.request(f"/api/jobs/{job2}/tiles/5") == bytes(255 - b for b in high_pixels[-3:]),
                "completed tile pixel endpoint returned incorrect data")

        snapshot = admin.json("/api/admin/events")
        events = snapshot["events"]
        (logs / "http-events.json").write_text(json.dumps(snapshot, indent=2), encoding="utf-8")
        after = admin.json(f"/api/admin/events?after={snapshot['cursor']}")
        require(not after["events"], "event cursor returned duplicate events")
        arrived = next(e for e in events if e["type"] == "job_queued" and e["job"] == job2)
        first = next(e for e in events if e["seq"] > arrived["seq"] and e["type"] == "dispatch")
        require(first["job"] == job2 and first["pid"] in {w["pid"] for w in initial["workers"]},
                "a high-priority request did not get the next idle worker")
        record = [e for e in events if e["job"] == job2 and e.get("tile") == tile["tile"]]
        require([(e["type"], e["attempt"]) for e in record] ==
                [("dispatch", 1), ("worker_exit", 1), ("requeue", 2), ("dispatch", 2), ("commit", 2)],
                "fault attempts missing or out of order")
        for job, total in ((job1, 15), (job2, 6)):
            commits = [e["tile"] for e in events if e["job"] == job and e["type"] == "commit"]
            require(sorted(commits) == list(range(total)), "tile committed more than once or missing")
        bob.json("/api/logout", data=b"")
        bob.json("/api/jobs", 401)

    with server(binary, disk, logs / "restart-stderr.log") as port:
        alice, bob = Client(port), Client(port)
        alice.login("alice")
        bob.login("bob")
        after_restart = alice.request(f"/api/jobs/{job1}/result")
        require(after_restart == before_restart == normal_result, "restart lost result")
        print(f"RESTART job={job1} image={disk.name} before_sha256={sha256(before_restart).hexdigest()} "
              f"after_sha256={sha256(after_restart).hexdigest()}")
        require(bob.request(f"/api/jobs/{job2}/result") == high_result, "restart lost high result")
        bob.json(f"/api/jobs/{job1}/result", 404)
        small = ppm(1, 1, bytes([255, 0, 0]))
        with concurrent.futures.ThreadPoolExecutor() as pool:
            a = pool.submit(alice.submit, small, "normal", "grayscale")
            b = pool.submit(bob.submit, small, "high", "grayscale")
            ids = [a.result(), b.result()]
        require(min(ids) > max(job1, job2) and ids[0] != ids[1], "concurrent IDs reused")
        for user, job in zip((alice, bob), ids):
            wait_done(user, job)
            require(user.request(f"/api/jobs/{job}/result") == ppm(1, 1, bytes([76] * 3)),
                    "concurrent grayscale result differs")


def test_failed_job(binary, directory, logs):
    disk = directory / "constrained.img"
    filler = directory / "filler.bin"
    filler.write_bytes(bytes(180 * 1024))
    subprocess.run([binary, "--fs-init", str(disk), "1"], check=True, timeout=6)
    subprocess.run([binary, "--fs-put", str(disk), str(filler), "/fill"], check=True, timeout=6)
    with server(binary, disk, logs / "disk-full-server-stderr.log") as port:
        owner = Client(port)
        owner.login("alice")
        good = owner.submit(ppm(1, 1, bytes([9, 8, 7])))
        wait_done(owner, good)
        before_full = owner.request(f"/api/jobs/{good}/result")
        large = owner.submit(ppm(193, 65, bytes([2, 4, 6]) * (193 * 65)))

        def failed_state():
            view = owner.json(f"/api/jobs/{large}")
            return view if view["job"]["status"] == "failed" else None

        failed = eventually(failed_state)
        require(all(t["status"] in {"completed", "failed"} for t in failed["tiles"]),
                "failed job contains active tiles")
        owner.json(f"/api/jobs/{large}/result", 409)
        after_full = owner.request(f"/api/jobs/{good}/result")
        require(before_full == after_full == ppm(1, 1, bytes([246, 247, 248])),
                "disk exhaustion affected a previously completed job")
        print(f"ENOSPC image={disk.name} failed_job={large} result_http=409 preserved_job={good} "
              f"before_sha256={sha256(before_full).hexdigest()} after_sha256={sha256(after_full).hexdigest()}")


if __name__ == "__main__":
    binary = str(Path(sys.argv[1]).resolve())
    logs = Path(sys.argv[2])
    logs.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=logs) as temporary:
        disk = Path(temporary) / "server.img"
        subprocess.run([binary, "--fs-init", str(disk), "4"], check=True, timeout=6)
        test_network(binary, disk, logs)
        test_failed_job(binary, Path(temporary), logs)
    print("PASS: independent sessions, concurrent uploads, live priority, admin recovery, permission checks, exact restart downloads, disk exhaustion")
