"""Check actual stop/continue, bounded concurrency, fault recovery and metrics."""
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile

from network import Client, server, eventually, wait_done
from smoke import ppm, require


def run(binary, root):
    disk = root / "disk.img"
    subprocess.run([binary, "--fs-init", str(disk), "8"], check=True)
    with server(binary, disk, root / "stderr.log", 450) as port:
        admin, alice, bob = [Client(port) for _ in range(3)]
        admin.login("admin")
        alice.login("alice")
        bob.login("bob")

        def state():
            return admin.json("/api/admin/state")

        require(state()["policy"] == "strict_priority", "default policy changed")
        for slots in (1, 4):
            admin.json("/api/admin/config", data=f"workers={slots}&policy=preemptive".encode())
            side = 64 if slots == 1 else 128
            image = ppm(side, side, bytes(range(256)) * (side * side * 3 // 256))
            normal = alice.submit(image)
            eventually(lambda: sum(bool(w["current"]) for w in state()["workers"]) == slots)
            high = bob.submit(image, "high")

            def stopped():
                s = state()
                paused = [w for w in s["workers"] if w["suspended"]]
                active = [w for w in s["workers"] if w["current"] and not w["suspended"]]
                require(len(active) <= slots and s["worker_count"] == slots, "oversubscription")
                if len(paused) == len(active) == slots:
                    require(all(w["current"]["job"] == high for w in active), "wrong high job")
                    require(all(w["proc_state"] == "T" and w["current"]["job"] == normal
                                for w in paused), "ordinary PID not stopped in Linux")
                    return paused

            paused = eventually(stopped)
            if slots == 4:
                os.kill(paused[0]["pid"], signal.SIGKILL)
            for client, jid in ((bob, high), (alice, normal)):
                job = wait_done(client, jid)
                require(0 <= job["response_ms"] <= job["elapsed_ms"], "response time invalid")
                require(client.json(f"/api/jobs/{jid}/verify")["match"], "serial mismatch")
            eventually(lambda: len(state()["workers"]) == slots)
            events = admin.json("/api/admin/events")["events"]
            metrics = state()["metrics"]
            if slots == 1:
                trace = [e for e in events if e["type"] in ("dispatch","preempt","resume","commit")]
                require([e["type"] for e in trace] ==
                        ["dispatch","preempt","dispatch","commit","resume","commit"], str(trace))
                require(len({(e["pid"], e["attempt"], e["tile"]) for e in trace
                             if e["job"] == normal}) == 1, "normal tile restarted")
                require(metrics["failure_count"] == 0 and metrics["preemptions"] ==
                        metrics["resumes"] == 1, "preemption counted as failure")
            else:
                require(metrics["failure_count"] == 1 and metrics["failed_jobs"] == 0,
                        "worker fault and failed job confused")
                require(metrics["response_samples"] == metrics["completed_in_window"] == 4,
                        "retry or resume counted twice")
                require(abs(metrics["jobs_per_sec"] * metrics["window_ms"] - 4000) < .1,
                        "wrong throughput")
            print(slots, metrics)
        admin.json("/api/admin/config", data=b"policy=strict_priority")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(sys.argv[1], Path(tmp))
