"""Run with Playwright, Pillow and a Chromium browser (BROWSER_EXE is optional)."""

import asyncio
import io
import os
import sys
from pathlib import Path
from urllib.parse import urlsplit, parse_qs

from PIL import Image
from playwright.async_api import async_playwright


async def check(browser, html, name):
    context = await browser.new_context(accept_downloads=True)
    page = await context.new_page()
    pixels = bytes([13, 10, 32, 240, 80, 11])
    ppm = b"P6\n2 1\n255\n" + pixels
    release = asyncio.Event()
    arrived = asyncio.Event()
    fail_result = False

    async def serve(route):
        url = urlsplit(route.request.url)
        path = url.path
        if path == "/":
            return await route.fulfill(
                body=html, content_type="text/html; charset=utf-8"
            )
        if path == "/api/me":
            return await route.fulfill(
                json={
                    "user": "admin" if name == "admin" else "alice",
                    "admin": name == "admin",
                }
            )
        if path == "/api/admin/state":
            return await route.fulfill(
                json=dict(
                    workers=[],
                    high=[],
                    normal=[],
                    delay_ms=0,
                    policy="strict_priority",
                    worker_count=4,
                )
            )
        if path == "/api/admin/events":
            recent = [
                dict(seq=i, time_ms=i, job=1, tile=0, pid=41, attempt=1, type="commit")
                for i in range(3, 405)
            ]
            return await route.fulfill(
                json=dict(events=recent if url.query == "after=0" else [], cursor=404)
            )
        if path.startswith("/api/admin/"):
            return await route.fulfill(status=503)
        jobs = [
            dict(
                id=i,
                width=2,
                height=1,
                total=1,
                completed=1,
                status="completed",
                owner="alice",
                operation="invert",
                priority="normal",
            )
            for i in (1, 2)
        ]
        if path == "/api/jobs":
            return await route.fulfill(json=jobs)
        if not path.startswith("/api/jobs/"):
            return await route.fulfill(status=404)
        job = int(path.split("/")[3])
        if path.endswith("/events"):
            seq = job
            event = dict(
                seq=seq,
                time_ms=100,
                job=job,
                tile=0,
                pid=40 + job,
                attempt=1,
                type="commit",
            )
            after = int(parse_qs(url.query).get("after", ["0"])[0])
            return await route.fulfill(
                json={"cursor": 2, "events": [event] if seq > after else []}
            )
        if path.endswith("/input") or path.endswith("/result"):
            if fail_result and path.endswith("/result"):
                return await route.fulfill(status=503)
            return await route.fulfill(
                body=ppm, content_type="application/octet-stream"
            )
        if "/tiles/" in path:
            if name == "png":
                await release.wait()
            return await route.fulfill(
                body=pixels, content_type="application/octet-stream"
            )
        if name == "late" and job == 1 and not release.is_set():
            arrived.set()
            await release.wait()
        tile = dict(
            tile=0,
            x=0,
            y=0,
            width=2,
            height=1,
            status="completed",
            attempt=1,
            pid=40 + job,
            job=job,
        )
        return await route.fulfill(json={"job": jobs[job - 1], "tiles": [tile]})

    await context.route("**/*", serve)
    # Trigger UI updates explicitly, so response order is deterministic.
    await page.add_init_script("window.setInterval = () => 0")
    try:
        await page.goto("http://tileos.test/")
        await page.wait_for_function("state.events.length > 0")
        if name in ("history", "admin"):
            for job in (2,) if name == "admin" else (1, 2, 1):
                await page.evaluate("(id)=>selectJob(id)", job)
                await page.evaluate("openTileDrawer()")
                chain = await page.locator("#tdChain").inner_text()
                assert chain.count("PID " + str(40 + job)) == 1, chain
        elif name == "late":
            await page.evaluate("window.stale = selectJob(1); void 0")
            await asyncio.wait_for(arrived.wait(), 5)
            await page.evaluate("selectJob(2)")
            release.set()
            await page.evaluate("window.stale")
            assert await page.evaluate("state.activeTiles[0].job") == 2
        else:
            async with page.expect_download(timeout=5000) as pending:
                await page.get_by_role("button", name="↓ PNG").click()
            download = await pending.value
            with Image.open(io.BytesIO((await download.path()).read_bytes())) as img:
                assert (
                    img.size == (2, 1) and img.convert("RGB").tobytes() == pixels
                ), "PNG pixel mismatch"
            fail_result = True
            downloads = []
            page.on("download", lambda download: downloads.append(download))
            await page.evaluate("downloadActive('png')")
            assert (
                not downloads and "503" in await page.locator("#toastBox").inner_text()
            )
    finally:
        release.set()
        await context.close()


async def main():
    html = (Path(__file__).resolve().parents[1] / "web/index.html").read_text(
        encoding="utf-8"
    )
    async with async_playwright() as pw:
        browser = await pw.chromium.launch(executable_path=os.getenv("BROWSER_EXE"))
        failures = []
        for name in ("history", "late", "png", "admin"):
            try:
                await check(browser, html, name)
                print("PASS", name)
            except Exception as exc:
                failures.append(name)
                print("FAIL", name, str(exc))
        await browser.close()
        return int(bool(failures))


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
