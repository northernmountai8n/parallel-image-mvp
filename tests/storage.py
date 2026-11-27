import fcntl
import subprocess
import sys
import tempfile
from pathlib import Path

from smoke import ppm, require


def run(binary, *args, error=None, trace=None):
    result = subprocess.run([binary, *map(str, args)], capture_output=True, text=True, timeout=10)
    if trace is not None:
        trace.write_text(result.stdout + result.stderr, encoding="utf-8")
    if error is None:
        require(result.returncode == 0, f"{args}: {result.stderr}")
    else:
        require(result.returncode == 1 and error in result.stderr,
                f"{args}: expected {error!r}, got {result.stderr!r}")
    return result.stdout


def test_jobs(binary, work, log):
    image = work / "jobs.img"
    run(binary, "--fs-init", image, 2)
    width, height = 257, 193
    pixels = bytes((index * 31 + 5) % 256 for index in range(width * height * 3))
    source = work / "color.ppm"
    original = ppm(width, height, pixels).replace(b"P6\n", b"P6\n# original\n", 1)
    source.write_bytes(original)
    trace = run(binary, "--store", image, source)
    require("job_saved job=1" in trace, "no persisted completion")
    log.write_text(trace, encoding="utf-8")

    target = work / "export.ppm"
    run(binary, "--export", image, 1, target)
    require(target.read_bytes() == ppm(width, height, bytes(255 - byte for byte in pixels)),
            "reopened image export differs from independent serial reference")
    run(binary, "--fs-get", image, "/jobs/1/input.ppm", target)
    require(target.read_bytes() == original, "input file was not retained verbatim")
    run(binary, "--fs-get", image, "/jobs/1/meta.txt", target)
    require("job=1\n" in target.read_text() and "state=completed\n" in target.read_text(),
            "completed job metadata is missing")
    require(len(run(binary, "--fs-ls", image, "/jobs/1/tiles").splitlines()) == 20,
            "completed tile count differs after remount")
    run(binary, "--fs-get", image, "/jobs/1/tiles/19.rgb", target)
    require(target.read_bytes() == bytes(255 - byte for byte in pixels[-3:]),
            "saved corner tile differs from requirement")

    gray = work / "gray.ppm"
    gray.write_bytes(ppm(1, 1, bytes([255, 0, 0])))
    require("job_saved job=2" in run(binary, "--store", image, gray, "--gray"),
            "job ID did not advance across mounts")
    run(binary, "--export", image, 2, target)
    require(target.read_bytes() == ppm(1, 1, bytes([76, 76, 76])), "bad persisted grayscale")
    run(binary, "--export", image, 1, image, error="points at the disk image")
    run(binary, "--fs-init", image, 2, error="File exists")
    require(image.stat().st_size == 2 * 1024 * 1024, "image size changed")
    require(run(binary, "--fs-ls", image, "/jobs").splitlines() == ["1", "2"],
            "existing image was damaged")
    with image.open("rb+") as handle:
        fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        run(binary, "--fs-ls", image, "/", error="lock disk image")


def test_space(binary, work, trace_path):
    image = work / "small.img"
    sample = work / "payload.bin"
    extracted = work / "readback.bin"
    payload = bytes(range(256)) * 39
    sample.write_bytes(payload)
    run(binary, "--fs-init", image, 1)
    run(binary, "--fs-mkdir", image, "/data")
    run(binary, "--fs-mkdir", image, "/data/nested")
    run(binary, "--fs-put", image, sample, "/data/nested/keep")
    run(binary, "--fs-get", image, "/data/nested/keep", extracted)
    require(extracted.read_bytes() == payload, "cross-block readback mismatch")
    run(binary, "--fs-rm", image, "/data/nested", error="not empty")
    run(binary, "--fs-mkdir", image, "/data/../bad", error="invalid image path")

    tiny = work / "tiny.ppm"
    tiny.write_bytes(ppm(1, 1, bytes([9, 8, 7])))
    run(binary, "--store", image, tiny)
    big = work / "big.bin"
    big.write_bytes(bytes(range(256)) * 720)
    run(binary, "--fs-put", image, big, "/data/fill")
    run(binary, "--fs-put", image, big, "/data/partial", error="No space left")
    run(binary, "--fs-put", image, big, "/data/nested/keep", error="No space left")
    require(run(binary, "--fs-ls", image, "/data").splitlines() == ["fill", "nested"],
            "failed write published a directory entry")
    run(binary, "--fs-get", image, "/data/nested/keep", extracted)
    require(extracted.read_bytes() == payload, "failed replacement changed the published file")

    second = work / "big-job.ppm"
    second.write_bytes(ppm(129, 65, bytes([2, 4, 6]) * (129 * 65)))
    failing_job = run(binary, "--store", image, second, error="No space left", trace=trace_path)
    require("commit " in failing_job and "job_saved" not in failing_job,
            "test should reach tile processing before capacity failure")
    require(run(binary, "--fs-ls", image, "/jobs").splitlines() == ["1"],
            "failed job was visible after reopening disk")
    run(binary, "--export", image, 1, extracted)
    require(extracted.read_bytes() == ppm(1, 1, bytes([246, 247, 248])),
            "failed transaction changed a previous result")

    run(binary, "--fs-rm", image, "/data/fill")
    run(binary, "--fs-put", image, big, "/data/reused")
    run(binary, "--fs-get", image, "/data/reused", extracted)
    require(extracted.read_bytes() == big.read_bytes(), "deletion did not make space reusable")
    run(binary, "--fs-rm", image, "/data/nested/keep")
    run(binary, "--fs-rm", image, "/data/nested")
    require(run(binary, "--fs-ls", image, "/data").splitlines() == ["reused"],
            "deleted directory remained visible")
    require(image.stat().st_size == 1024 * 1024, "small image size changed")


if __name__ == "__main__":
    executable = str(Path(sys.argv[1]).resolve())
    work = Path(sys.argv[2])
    work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=work) as temporary:
        test_jobs(executable, Path(temporary), work / "storage-events.log")
        test_space(executable, Path(temporary), work / "disk-full-events.log")
    print("PASS: inode layout, nested paths, block reuse, exclusive mount, ENOSPC rollback, reopened export")
