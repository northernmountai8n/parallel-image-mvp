"""Exercise the priority demo against a dedicated, idle TileOS server."""

import asyncio
import json
import os

from playwright.async_api import async_playwright


async def main():
    async with async_playwright() as playwright:
        browser = await playwright.chromium.launch(
            executable_path=os.getenv("BROWSER_EXE")
        )
        page = await browser.new_page()
        await page.goto(os.getenv("TILEOS_URL", "http://127.0.0.1:8080"))
        await page.wait_for_function("state.live")
        await page.evaluate("liveLogin('admin','admin-demo').then(closeOverlays)")
        for entry in ("P", "A"):
            await page.wait_for_function("!state.workers.some(w => w.current)")
            before = await page.evaluate("api('/api/admin/events').then(r => r.cursor)")
            if entry == "P":
                assert await page.evaluate("runPriorityDemo(true)")
            else:
                await page.evaluate("startAutoShowcase()")
                await page.wait_for_function("showcase.highJobId", timeout=15000)
                await page.evaluate("stopAutoShowcase()")
            await page.wait_for_function(
                "!state.jobs.some(j=>['queued','running'].includes(j.status))"
            )
            events = await page.evaluate(
                "c=>api('/api/admin/events?after='+c).then(r=>r.events)", before
            )
            ordinary, high = [e for e in events if e["type"] == "job_queued"]
            active = {}
            dispatched = set()
            for event in events:
                if event["seq"] >= high["seq"]:
                    break
                if event["type"] == "dispatch":
                    active[event["pid"]] = event["job"]
                    dispatched.add(event["tile"])
                elif event["type"] == "commit":
                    active.pop(event["pid"])
            total = await page.evaluate(
                "id=>api('/api/jobs/'+id).then(r=>r.job.total)", ordinary["job"]
            )
            assert len(active) >= 4 and set(active.values()) == {ordinary["job"]}
            assert len(dispatched) < total
            following = next(
                e for e in events if e["type"] == "dispatch" and e["seq"] > high["seq"]
            )
            assert following["job"] == high["job"]
            print(
                json.dumps(
                    dict(
                        entry=entry,
                        busy=active,
                        ordinary_backlog=total - len(dispatched),
                        high_arrival_seq=high["seq"],
                        next_dispatch=following,
                    )
                )
            )

        # The old timer sends a high job after 320 ms even with no qualifying snapshot.
        await page.route(
            "**/api/admin/state",
            lambda r: r.fulfill(
                json={
                    "policy": "strict_priority",
                    "workers": [{"pid": 1, "current": None}],
                    "normal": [],
                    "high": [],
                    "delay_ms": 600,
                    "worker_count": 1,
                }
            ),
        )
        before = await page.evaluate("api('/api/admin/events').then(r=>r.cursor)")
        assert await page.evaluate("runPriorityDemo()") is False
        new = await page.evaluate(
            "c=>api('/api/admin/events?after='+c).then(r=>r.events)", before
        )
        assert sum(e["type"] == "job_queued" for e in new) == 1
        print("PASS: no high job submitted when saturation cannot be observed")
        await browser.close()


if __name__ == "__main__":
    asyncio.run(main())
