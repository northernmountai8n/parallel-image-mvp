import json
import subprocess
import sys
import tempfile
import urllib.parse
import urllib.request
from pathlib import Path
from network import Client, eventually, server, wait_done
from smoke import ppm, require

def post(c, path, **fields):
    return c.json(path, data=urllib.parse.urlencode(fields).encode())

def config(c, spec=False):
    return post(c, "/api/admin/research", semantic_checks=1, speculation=int(spec), threshold_ms=80, high_weight=3)

def target(c, jid):
    return eventually(lambda: next((w for w in c.json("/api/admin/state")["workers"]
                                    if w["current"] and w["current"]["job"] == jid), None))

def inject(c, w, kind):
    t = w["current"]
    data = urllib.parse.urlencode(dict(kind=kind, pid=w["pid"], job=t["job"], tile=t["tile"], attempt=t["attempt"])).encode()
    c.json("/api/admin/fault", 202, data)

def drain(c):
    eventually(lambda: not any(w["current"] for w in c.json("/api/admin/state")["workers"]))

def events(c, jid):
    return c.json(f"/api/jobs/{jid}/events")["events"]

def test(binary, logs):
    with tempfile.TemporaryDirectory(dir=logs) as temp:
        disk = Path(temp)/"research.img"
        subprocess.run([binary, "--fs-init", str(disk), "16"], check=True)
        with server(binary, disk, logs/"research-server.log", 140) as port:
            c, alice = Client(port), Client(port)
            c.login("admin")
            alice.login("alice")
            alice.json("/api/admin/research", 403, b"semantic_checks=1&speculation=1")
            c.json("/api/admin/research", 400, b"semantic_checks=1&speculation=1&threshold_ms=-1")
            recovery = []
            for phase, count in (("zero", 0), ("partial", 2), ("final", 20)):
                v = post(c, "/api/admin/recovery-demo", phase=phase)
                require(v["actual_process_crash"] and v["signal"] == 9, "no real process crash")
                require(v["before_committed"] == count and v["status"]["job"]["resumed_skipped"] == count, str(v))
                require(v["serial_match"] and v["status"]["job"]["completed"] == 20 and v["fsck"]["ok"], str(v))
                recovery.append(v)
            (logs/"recovery.json").write_text(json.dumps(recovery, indent=2))
            image = ppm(128, 128, bytes([10, 90, 200])*(128*128))
            post(c, "/api/admin/research", semantic_checks=0, speculation=0)
            unprotected = c.submit(image)
            inject(c, target(c, unprotected), "corrupt")
            wait_done(c, unprotected)
            baseline = c.json(f"/api/jobs/{unprotected}/verify")
            require(not baseline["match"] and baseline["diff_bytes"] == 1, "fault harness did not alter a real pixel")
            config(c)
            jid = c.submit(image)
            inject(c, target(c, jid), "corrupt")
            job = wait_done(c, jid)
            ev = events(c, jid)
            require(any(e["type"] == "semantic_violation" and e["rule"] == "pixel_matches_serial" for e in ev), "bad legal packet undetected")
            require(len([e for e in ev if e["type"] == "commit"]) == job["total"] == 4, "bad completion count")
            require(c.json(f"/api/jobs/{jid}/verify")["match"], "corruption leaked")
            (logs/"semantic-violation.json").write_text(json.dumps(ev, indent=2))
            (logs/"semantic-comparison.json").write_text(json.dumps(dict(unprotected=baseline, protected=c.json(f"/api/jobs/{jid}/verify")), indent=2))
            comparison = []
            post(c, "/api/admin/config", delay_ms=700)
            wait_done(c, c.submit(image))
            post(c, "/api/admin/config", delay_ms=140)
            require(c.json("/api/admin/state")["research"]["timing_samples"] == 0, "stale delay cost samples retained")
            for enabled in (False, True):
                for repeat in range(2):
                    config(c, enabled)
                    j = c.submit(image)
                    inject(c, target(c, j), "slow")
                    finished = wait_done(c, j)
                    drain(c)
                    trace = events(c, j)
                    comparison.append(dict(speculation=enabled, repeat=repeat, elapsed_ms=finished["elapsed_ms"],
                                           total=finished["total"], dispatches=sum(e["type"]=="dispatch" for e in trace), events=trace))
            (logs/"speculation-comparison.json").write_text(json.dumps(comparison, indent=2))
            for mode in ("backup_wins", "original_wins", "original_exits", "backup_exits", "cancel"):
                config(c, True)
                jid = c.submit(image)
                old = target(c, jid)
                inject(c, old, "slow")
                def find_backup():
                    return next((w for w in c.json("/api/admin/state")["workers"] if w["current"]
                                 and w["current"]["job"] == jid and w["current"]["tile"] == old["current"]["tile"]
                                 and w["pid"] != old["pid"]), None)
                extra = eventually(find_backup)
                if mode == "original_wins": inject(c, extra, "slow")
                if mode in ("original_exits", "backup_exits"):
                    w = old if mode == "original_exits" else extra
                    t = w["current"]
                    c.json("/api/admin/terminate", 202, urllib.parse.urlencode(dict(pid=w["pid"], job=jid, tile=t["tile"], attempt=t["attempt"])).encode())
                if mode == "cancel":
                    c.opener.open(urllib.request.Request(c.base+f"/api/jobs/{jid}", method="DELETE")).close()
                    drain(c)
                    (logs/"race-cancel.json").write_text(json.dumps(dict(deleted_job=jid, workers=c.json("/api/admin/state")["workers"]), indent=2))
                    continue
                done = wait_done(c, jid)
                drain(c)
                ev = events(c, jid)
                commits = [e for e in ev if e["type"] == "commit"]
                require(len(commits) == done["total"] == 4 and len({e["tile"] for e in commits}) == 4, mode)
                winner = next(e for e in commits if e["tile"] == old["current"]["tile"])
                require(winner["attempt"] == (1 if mode in ("original_wins", "backup_exits") else 2), "wrong winner "+mode)
                require(sum(e["type"] == "speculation_started" for e in ev) == 1, "unbounded backups")
                require(c.json(f"/api/jobs/{jid}/verify")["match"], "race output wrong")
                (logs/f"race-{mode}.json").write_text(json.dumps(ev, indent=2))
            config(c)
            post(c, "/api/admin/config", policy="predictable_wfq", delay_ms=140)
            jid = c.submit(ppm(256, 256, bytes([5, 6, 7])*(256*256)))
            initial = c.json(f"/api/jobs/{jid}")["job"]
            require(initial["eta_initial_ms"] > 0 and initial["eta_initial_samples"] > 0, "missing measured ETA")
            post(c, f"/api/jobs/{jid}/pause")
            require(c.json(f"/api/jobs/{jid}")["job"]["eta_remaining_ms"] == -1, "paused ETA")
            post(c, f"/api/jobs/{jid}/pause")
            done = wait_done(c, jid)
            require(abs(done["eta_error_ms"]-(done["elapsed_ms"]-done["eta_initial_ms"])) < .1, "ETA error not initial")
            (logs/"eta.json").write_text(json.dumps(dict(initial=initial, final=done, research=c.json("/api/admin/state")["research"]), indent=2))
            bench = c.json("/api/admin/policy-bench")
            require(bench["source"] == "real_linux_workers" and bench["delay_ms"] == 0 and len(bench["policies"]) == 5, "simulated benchmark")
            for policy in bench["policies"]:
                require(len(policy["runs"]) == 2, "missing repetitions")
                waits, turns = [], []
                for run in policy["runs"]:
                    require(run["serial_match"] and len({e["pid"] for e in run["events"]}) >= 4, "missing real workers")
                    commits = [e for e in run["events"] if e["type"] == "commit"]
                    require(len(commits) == len({(e["job"], e["tile"]) for e in commits}), "benchmark duplicates")
                    for j in run["jobs"]:
                        if j["job"] >= 3: waits.append(j["first_dispatch_ms"]-j["admitted_ms"])
                        else: turns.append(j["finish_ms"]-j["admitted_ms"])
                require(abs(sum(waits)/len(waits)-policy["high_wait_ms"]) < .3, "wait not reproducible")
                require(abs(sum(turns)/len(turns)-policy["normal_turnaround_ms"]) < .3, "turnaround not reproducible")
            (logs/"policy-benchmark.json").write_text(json.dumps(bench, indent=2))
    print("PASS: real zero/partial/final recovery, silent corruption, bounded racing, either exit, cancellation, ETA, five real policies")

if __name__ == "__main__":
    logs = Path(sys.argv[2])
    logs.mkdir(parents=True, exist_ok=True)
    test(str(Path(sys.argv[1]).resolve()), logs)
