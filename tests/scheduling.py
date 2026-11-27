import os
import selectors
import signal
import subprocess
import sys
import time
from pathlib import Path

from smoke import ppm, require


def rgb_fixture(width, height, offset):
    pixels = bytes((index * 19 + index // 7 + offset) % 256 for index in range(width * height * 3))
    return ppm(width, height, pixels), ppm(width, height, bytes(255 - byte for byte in pixels))


def event(line):
    kind, *fields = line.split()
    return kind, dict((key, int(value)) for key, value in (part.split("=") for part in fields))


def run_with_worker_kill(command, log_path):
    lines = []
    killed = None
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        try:
            deadline = time.monotonic() + 16
            pending = b""
            with selectors.DefaultSelector() as selector:
                selector.register(process.stdout, selectors.EVENT_READ)
                while True:
                    timeout = max(0, deadline - time.monotonic())
                    require(selector.select(timeout), "timed out waiting for worker events")
                    data = os.read(process.stdout.fileno(), 65536)
                    if not data:
                        break
                    pending += data
                    while b"\n" in pending:
                        raw, pending = pending.split(b"\n", 1)
                        line = raw.decode("ascii")
                        lines.append(line)
                        kind, values = event(line)
                        if kind == "dispatch" and values["job"] == 2 and killed is None:
                            killed = values["pid"]
                            os.kill(killed, signal.SIGKILL)
            require(not pending, "truncated event log")
            require(process.wait(timeout=2) == 0, process.stderr.read().decode())
            require(killed is not None, "no high-priority dispatch was observed")
        finally:
            log_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
            if process.poll() is None:
                process.kill()
    return lines, killed


def observe(lines, killed=None):
    busy = {}
    ready = set()
    dispatched = set()
    committed = set()
    lost = None
    retry = None
    high_admitted = False
    first_high = False
    initial_dispatches = {1: [], 2: []}
    survivors = set()
    last_time = 0
    for seq, line in enumerate((line for line in lines if not line.startswith("image_written")), 1):
        kind, values = event(line)
        require(values["seq"] == seq and values["time_ms"] >= last_time, "out-of-order event")
        last_time = values["time_ms"]
        pid = values["pid"]
        if kind == "worker_ready":
            require(pid not in ready, "duplicate live PID")
            ready.add(pid)
        elif kind == "job_queued" and values["job"] == 2:
            require(len(ready) == len(busy) == 4 and all(key[0] == 1 for key in busy.values()),
                    "high job must arrive with four normal attempts in flight")
            high_admitted = True
        elif kind in {"dispatch", "commit", "worker_exit", "requeue"}:
            key = (values["job"], values["tile"], values["attempt"])
            if kind == "dispatch":
                require(pid in ready and pid not in busy and key not in dispatched,
                        f"invalid dispatch: {line}")
                if key[2] == 1:
                    initial_dispatches[key[0]].append(key[1])
                if high_admitted and not first_high:
                    require(key[:2] == (2, 0) and any(job == 1 for job, _ in committed),
                            "an ordinary attempt must finish before high tile 0 is dispatched")
                    first_high = True
                if high_admitted and key[0] == 1:
                    require(all((2, tile, 1) in dispatched for tile in range(6)),
                            "normal tile dispatched while initial high tiles were waiting")
                    if retry:
                        require(retry in dispatched, "normal dispatched ahead of queued high retry")
                dispatched.add(key)
                busy[pid] = key
            elif kind == "commit":
                require(pid in ready and busy.pop(pid, None) == key and key[:2] not in committed,
                        f"invalid commit: {line}")
                committed.add(key[:2])
                if lost is not None and pid in survivors:
                    survivors.remove(pid)
            elif kind == "worker_exit":
                require(pid == killed and pid in ready and busy.pop(pid, None) == key and
                        values["signal"] == signal.SIGKILL and lost is None, f"unexpected exit: {line}")
                ready.remove(pid)
                survivors = set(ready)
                lost = key
            else:
                require(lost is not None and key[:2] == lost[:2] and key[2] == lost[2] + 1,
                        f"unexpected retry: {line}")
                retry = key
        elif kind != "job_queued":
            raise RuntimeError(f"unexpected event: {line}")
    require(high_admitted and first_high and not busy and len(ready) == 4, "incomplete run")
    require(committed == {(job, tile) for job, count in ((1, 10), (2, 6)) for tile in range(count)},
            "each tile must commit exactly once")
    require(initial_dispatches == {1: list(range(10)), 2: list(range(6))},
            "each priority queue must preserve FIFO order")
    if killed is None:
        require(lost is None and len(dispatched) == 16, "unexpected retry in healthy run")
    else:
        require(lost is not None and retry in dispatched and len(dispatched) == 17,
                "missing retry")
        require(len(survivors) < 3, "no original surviving worker committed after the exit")


def exercise(binary, work):
    work.mkdir(parents=True, exist_ok=True)
    normal, normal_ref = rgb_fixture(257, 65, 13)
    high, high_ref = rgb_fixture(129, 65, 51)
    normal_out, high_out = work / "normal-out.ppm", work / "high-out.ppm"
    (work / "normal.ppm").write_bytes(normal)
    (work / "high.ppm").write_bytes(high)
    cmd = [binary, "--priority-demo", str(work / "normal.ppm"), str(normal_out),
           str(work / "high.ppm"), str(high_out)]

    healthy = subprocess.run(cmd, capture_output=True, text=True, timeout=8, check=True)
    (work / "priority.log").write_text(healthy.stdout, encoding="utf-8")
    observe(healthy.stdout.splitlines())
    require(normal_out.read_bytes() == normal_ref and high_out.read_bytes() == high_ref,
            "healthy output differs from serial reference")

    normal_out.unlink()
    high_out.unlink()
    lines, killed = run_with_worker_kill(cmd + ["--delay-ms", "500"], work / "recovery.log")
    observe(lines, killed)
    require(normal_out.read_bytes() == normal_ref and high_out.read_bytes() == high_ref,
            "recovered output differs from serial reference")

    colors = bytes([255, 0, 0, 0, 255, 0, 0, 0, 255, 123, 123, 123])
    gray_reference = bytes([76] * 3 + [150] * 3 + [29] * 3 + [123] * 3)
    (work / "colors.ppm").write_bytes(ppm(4, 1, colors))
    subprocess.run([binary, "--gray", str(work / "colors.ppm"), str(work / "gray.ppm")],
                   capture_output=True, timeout=8, check=True)
    require((work / "gray.ppm").read_bytes() == ppm(4, 1, gray_reference), "bad grayscale output")
    print("PASS: non-preemptive priority, real SIGKILL recovery, unique commits, serial matches, grayscale")


if __name__ == "__main__":
    exercise(str(Path(sys.argv[1]).resolve()), Path(sys.argv[2]))
