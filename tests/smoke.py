import re
import subprocess
import sys
from pathlib import Path


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def run(binary, source, target):
    return subprocess.run(
        [binary, str(source), str(target)], capture_output=True, text=True, timeout=8
    )


def ppm(width, height, pixels):
    return f"P6\n{width} {height}\n255\n".encode("ascii") + pixels


def exercise(binary, work):
    width, height = 257, 193
    pixels = bytes((index * 17 + index // 13 + 10) % 256 for index in range(width * height * 3))
    source = work / "input.ppm"
    target = work / "parallel.ppm"
    reference = work / "serial.ppm"
    source.write_bytes(ppm(width, height, pixels))
    reference.write_bytes(ppm(width, height, bytes(255 - byte for byte in pixels)))
    result = run(binary, source, target)
    (work / "events.log").write_text(result.stdout, encoding="utf-8")
    require(result.returncode == 0, result.stderr)
    require(target.read_bytes() == reference.read_bytes(), "serial and parallel outputs differ")

    pids = {int(pid) for pid in re.findall(r"^worker_ready pid=(\d+)\b", result.stdout, re.M)}
    require(len(pids) == 4, "expected four distinct worker PIDs")
    busy = {}
    dispatched = set()
    committed = set()
    first_commits = []
    corners = []
    for line in result.stdout.splitlines():
        event, *fields = line.split()
        if event not in {"dispatch", "commit"}:
            continue
        state = {key: int(value) for key, value in (part.split("=") for part in fields)}
        state.pop("seq")
        state.pop("time_ms")
        pid, tile = state["pid"], state["tile"]
        require(pid in pids, f"unknown PID: {line}")
        if event == "dispatch":
            require(pid not in busy and tile not in dispatched, f"invalid dispatch: {line}")
            require(tile == len(dispatched), f"tiles dispatched out of FIFO order: {line}")
            busy[pid] = state
            dispatched.add(tile)
            if not committed:
                first_commits.append(pid)
        else:
            require(busy.pop(pid, None) == state, f"commit does not match dispatch: {line}")
            require(tile not in committed, f"duplicate commit: {line}")
            committed.add(tile)
            if state["x"] == 256 and state["y"] == 192:
                corners.append((state["width"], state["height"]))
    require(len(first_commits) == 4 and set(first_commits) == pids,
            "all four workers must receive an initial tile before the first commit")
    require(committed == dispatched == set(range(20)) and not busy,
            "expected all 20 tiles to be dispatched and committed once")
    require(corners == [(1, 1)], "expected a 1x1 bottom-right tile")

    small = work / "tiny.ppm"
    small_target = work / "tiny-out.ppm"
    small.write_bytes(b"P6\n# retain whitespace as the first pixel byte\n1 1\n255\n\n\x00\xff")
    result = run(binary, small, small_target)
    require(result.returncode == 0, result.stderr)
    require(small_target.read_bytes() == ppm(1, 1, b"\xf5\xff\x00"), "incorrect 1x1 output")

    invalid = work / "truncated.ppm"
    invalid.write_bytes(ppm(1, 1, b"\x01\x02"))
    result = run(binary, invalid, work / "invalid-out.ppm")
    require(result.returncode == 1 and "pixel data" in result.stderr,
            "truncated pixel data should be rejected")
    print("PASS: 4 worker PIDs, 20 tiles, 1x1 corner, exact serial match, tiny and truncated input")


if __name__ == "__main__":
    executable = str(Path(sys.argv[1]).resolve())
    work_dir = Path(sys.argv[2])
    work_dir.mkdir(parents=True, exist_ok=True)
    exercise(executable, work_dir)
