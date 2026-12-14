"""Real browser click audit. Run against a dedicated empty Linux server."""
import asyncio
import json
import os
import io
from pathlib import Path
from PIL import Image
from playwright.async_api import async_playwright

OUT = Path(os.getenv('UI_OUTPUT', 'build/ui-audit'))


async def main():
    OUT.mkdir(parents=True, exist_ok=True)
    async with async_playwright() as pw:
        browser = await pw.chromium.launch(executable_path=os.getenv('BROWSER_EXE'))
        context = await browser.new_context(accept_downloads=True, viewport={'width': 1440, 'height': 1000})
        page = await context.new_page()
        errors, checks, requests = [], [], []
        page.on('pageerror', lambda e: errors.append(str(e)))
        page.on('response', lambda r: requests.append({'url':r.url,'status':r.status}) if '/api/' in r.url else None)
        await page.add_init_script("""window.clicked=[]; document.addEventListener('click',e=>{
          const b=e.target.closest('button,[onclick]');if(b)clicked.push({text:b.textContent.trim(),handler:b.getAttribute('onclick')});},true);""")
        await page.goto(os.getenv('TILEOS_URL', 'http://127.0.0.1:8080'))
        await page.wait_for_function('state.live')

        async def click(handler):
            if handler == 'closeOverlays()' and not await page.locator('.drawer.open,.modal.open').count():
                return
            candidates = page.locator('button[onclick=' + json.dumps(handler) + ']:visible')
            loc = candidates.first
            for candidate in await candidates.all():
                if await candidate.evaluate("e=>!e.closest('.drawer,.modal') || e.closest('.drawer,.modal').classList.contains('open')"):
                    loc = candidate
                    break
            await loc.click(timeout=5000)
            await page.wait_for_timeout(120)

        async def wait(expression):
            await page.wait_for_function(expression, timeout=45000)

        async def check(name, expression):
            await wait(expression)
            checks.append(name)
            print('PASS', name, flush=True)

        async def view(name):
            await click("switchView('"+name+"')")

        async def sub(group, name):
            await click("switchSub('"+group+"', '"+name+"')")

        async def idle():
            await wait("!state.jobs.some(j=>['queued','running'].includes(j.status)) && !state.workers.some(w=>w.current)")

        async def download(handler, filename):
            async with page.expect_download(timeout=10000) as event:
                await click(handler)
            d=await event.value
            await d.save_as(OUT/filename)
            assert (OUT/filename).stat().st_size>0
            checks.append('download '+filename)

        try:
            if os.getenv('UI_PHASE') == 'remaining':
                await click("fillLogin('admin')");await click('doManualLogin()')
            else:
                for user in ['alice','bob','admin']:
                    await click("fillLogin('"+user+"')")
                await page.locator('#loginPass').fill('bad')
                await click('doManualLogin()')
                await check('invalid login rejected', "!state.user")
                await page.locator('#loginPass').fill('admin-demo')
                await click('doManualLogin()')
                await check('manual admin login', 'state.isAdmin')
                await click('toggleTheme()'); await click('toggleTheme()')
                await click('openShortcutModal()'); await click('closeOverlays()')
                await click('openSubmitDrawer(false)')
                for sample in ['sunset','circuit','arch']:
                    await click("pickSample('"+sample+"', this)")
                for op in ['invert','grayscale','blur','sobel','sharpen','rotate90','emboss']:
                    await click("pickOp('"+op+"', this)")
                await click("pickPrio('high')"); await click("pickPrio('normal')")
                previous = await page.evaluate('state.jobs.length')
                await click('confirmSubmitJob()')
                await check('submitted from drawer', 'state.jobs.length==='+str(previous+1))
                await click('togglePauseJob()')
                await check('pause', 'getActiveJob().paused')
                await click('boostActiveJob()')
                await check('boost', "getActiveJob().priority==='high'")
                await click('togglePauseJob()'); await idle()
                for op in ['invert','grayscale','blur','sobel','sharpen','rotate90','emboss']:
                    await click('openSubmitDrawer(false)')
                    await click("pickOp('"+op+"', this)")
                    await click('confirmSubmitJob()');await idle()
                    await click('verifyActiveJob()')
                    await check('operator '+op,"document.getElementById('verifyBadge').textContent.includes('0 byte diff')")
                    if op == 'rotate90':
                        await check('rotated output dimensions','getActiveJob().width===129 && getActiveJob().height===193')
                for mode in ['tiles','original','compare']:
                    await click("setCanvasMode('"+mode+"')")
                    await check('canvas '+mode, 'state.canvasMode==='+json.dumps(mode))
                await page.locator('#showGridCheck').uncheck();await page.locator('#showGridCheck').check()
                await click('verifyActiveJob()')
                await check('serial verification', "document.getElementById('verifyBadge').textContent.includes('0 byte diff')")
                await download("downloadActive('ppm')",'result.ppm')
                await download("downloadActive('png')",'result.png')
                with Image.open(OUT/'result.ppm') as a, Image.open(OUT/'result.png') as b:
                    assert a.size == b.size and a.convert('RGB').tobytes() == b.convert('RGB').tobytes()
                checks.append('downloaded PPM/PNG RGB identical')
                await click('openTileDrawer()')
                await check('tile history', "document.getElementById('tdChain').textContent.includes('PID')")
                await click("closeOverlays(); switchView('scheduler');")
                for count in [2,4,6,8,4]:
                    await click('scaleWorkers('+str(count)+')')
                    await check('workers '+str(count),'state.workers.length==='+str(count))
                for policy in ['fifo','aging','sjf','predictable_wfq','strict_priority']:
                    await page.locator('#policySelect').select_option(policy)
                    await check('policy '+policy,'state.policy==='+json.dumps(policy))
                for handler in ["toggleResearch('checks')","toggleResearch('checks')","toggleResearch('spec')","toggleResearch('spec')"]:
                    await click(handler)
                await page.locator('#researchThreshold').fill('100');await page.locator('#researchWeight').fill('4')
                await click('applyResearch()')
                await check('research parameters', 'state.research.threshold_ms===100 && state.research.high_weight===4')
                await page.locator('#researchThreshold').fill('0');await click('applyResearch()')
                await check('invalid threshold rejected','state.research.threshold_ms===100')
                await page.locator('#researchThreshold').fill('100')
                await page.locator('#delaySlider').focus()
                await page.keyboard.press('Home')
                for _ in range(7):await page.keyboard.press('ArrowRight')
                await check('delay slider','state.delayMs===700')
                await view('workspace');await click('stepSubmitNormal()');await idle();await view('scheduler')
                await click("runResearchDemo('slow')");await idle()
                await check('speculation real', 'state.events.some(e=>e.type==="duplicate_discarded")')
                await click("runResearchDemo('corrupt')");await idle()
                await check('semantic rejection real', 'state.events.some(e=>e.type==="semantic_violation")')
                await click('stepDecision(-1)');await click('stepDecision(1)')
                await click("jumpDecision('high')");await click("jumpDecision('retry')")
                await download('exportResearchEvidence()','research.json')
                await download('event.stopPropagation(); exportEvents();','events.json')
                await view('storage'); await click('refreshStorageData()')
                for limit in [64,256,0]:
                    await click("setUserQuota('alice', "+str(limit)+')')
                await click('toggleEnospc()');await click('toggleEnospc()')
                await check('no fake ENOSPC success','!state.enospcSim')
                await page.locator('.fs-item').first.click()
                txt=page.locator('.fs-item').filter(has_text='meta.txt').first
                if await txt.count():await txt.click()
                await sub('storage','fs-lru');await click('runLruBench()')
                await check('LRU real results','state.lruBench.points.length===5')
                for cap in [16,32,64,128,256]:await click('setLruCap('+str(cap)+')')
                await sub('storage','fs-backup');await click('createBackup()')
                await check('snapshot created','state.backups.length>0')
                await page.get_by_role('button',name='恢复并校验',exact=True).first.click()
                await check('snapshot restored',"document.getElementById('backupStatusMsg').textContent.includes('已恢复')")
                await view('labs');await click('runPolicyBench()')
                await check('real policies','state.policyBench?.policies.length===5')
                await download('exportResearchEvidence()','policies.json')
                await sub('labs','lab-speedup')
                for op in ['sobel','blur','sharpen','emboss','invert','grayscale']:
                    if await page.locator('#speedupOpSel option[value='+op+']').count():await page.locator('#speedupOpSel').select_option(op)
                await click('runRealSpeedupBench()')
                await check('speedup measured','state.speedupBench?.points.length===4')
                await download('exportSpeedupJson()','speedup.json')
                await sub('labs','lab-halo')
                for op in ['sobel','blur']:await click("renderHaloLab('"+op+"')")
                await view('faults');await sub('faults','flt-fsck')
                await click('runLiveFsck()')
                for stage in ['before_block_write','after_block_write','before_meta_publish']:
                    await click("runCrashConsistency('"+stage+"')")
                    await check('storage '+stage,'state.storageCrashEvidence?.stage==='+json.dumps(stage)+' && state.storageCrashEvidence.fsck.ok')
                await sub('faults','flt-crash')
                for phase in ['zero','partial','final']:
                    await click("doServerCrash('"+phase+"')")
                    await check('recovery '+phase,'state.crashEvidence?.phase==='+json.dumps(phase)+' && state.crashEvidence.serial_match')
                await click('resetCrash()')
                await sub('faults','flt-inject')
                for kind in ['sigkill','hang','corrupt']:
                    await view('workspace');await click('stepSubmitNormal()')
                    await view('faults');await click("injectFault('"+kind+"')");await idle()
            await view('scheduler')
            await click('stepSubmitNormal()');await click('stepSubmitHigh()')
            await click("injectFault('sigkill', false)");await idle()
            await click('stepSubmitNormal()');await click("injectFault('hang', false)");await idle()
            for mode, selector in [('workspace','button.w-kill-x:visible'),('scheduler','button[onclick^="killWorker"]:not(.w-kill-x):enabled:visible')]:
                await view(mode)
                await click('stepSubmitNormal()')
                await page.locator(selector).first.click();await idle()
            await view('workspace');await click('stepSubmitNormal()');await click('openTileDrawer()')
            await click('killSelectedTile()');await click('closeOverlays()');await idle()
            await view('scheduler');await click('stepDecision(-1)')
            await page.locator('button[onclick^="selectJob"]:visible').first.click();await click('closeOverlays()')
            await view('storage');await sub('storage','fs-disk')
            await view('labs');await sub('labs','lab-policy')
            await view('faults');await sub('faults','flt-script')
            await click('openLoginModal()');await click('closeOverlays()')
            await click("switchAccount('alice'); switchView('workspace');")
            await check('script switches role','state.user==="alice"')
            await click("switchAccount('admin')");await view('faults');await sub('faults','flt-script')
            await click("switchAccount('admin').then(() => { switchView('scheduler'); runPriorityDemo(); })");await idle()
            await view('faults');await sub('faults','flt-script')
            await click("switchView('labs'); switchSub('labs','lab-halo');")
            await view('faults');await sub('faults','flt-script');await click("switchView('storage');")
            await view('faults');await sub('faults','flt-script');await click("switchView('labs');")
            await view('workspace');await click('openSubmitDrawer(true)');await click('confirmSubmitJob()');await idle()
            await click('openSubmitDrawer(false)')
            ppm=b'P6\n16 16\n255\n'+bytes([10,20,30])*256
            await page.locator('#fileInput').set_input_files({'name':'test.ppm','mimeType':'image/x-portable-pixmap','buffer':ppm})
            await click('confirmSubmitJob()');await idle()
            for format, extension in [('PNG','png'),('JPEG','jpg'),('WEBP','webp')]:
                data=io.BytesIO();Image.new('RGB',(64,64),(10,90,200)).save(data,format=format)
                await click('openSubmitDrawer(false)')
                await page.locator('#fileInput').set_input_files({'name':'test.'+extension,'mimeType':'image/'+extension,'buffer':data.getvalue()})
                await click('confirmSubmitJob()');await idle();await click('verifyActiveJob()')
                await check('upload '+format,'state.verifiedJobId===state.activeJobId')
            await click('deleteActiveJob()')
            await click("switchAccount('alice')")
            await check('ordinary role','state.user==="alice" && !state.isAdmin')
            await check('admin state cleared','state.fsData===null && state.backups.length===0 && state.research===null')
            await view('storage');await check('admin page blocked','state.view==="workspace"')
            await click('openSubmitDrawer(false)');await click('confirmSubmitJob()');await idle()
            await click("switchAccount('bob')")
            await check('isolation','!state.jobs.some(j=>j.owner==="alice")')
            await click("switchAccount('admin')")
            await view('scheduler');await click('runPriorityDemo(false)');await idle()
            await click('toggleAutoShowcase()')
            await check('automatic starts','showcase.running')
            await click('toggleShowcasePause()');await check('automatic pauses','showcase.paused')
            await click('toggleShowcasePause()');await click('nextShowcaseStep()');await click('stopAutoShowcase()');await idle()
            await click('toggleAutoShowcase()')
            await wait('showcase.step>=5');await wait('!showcase.running');await idle()
            await page.screenshot(path=str(OUT/'scheduler.png'),full_page=True)
            await click('openLoginModal()');await click('doLogout()')
            await check('logout','!state.user')
            assert not errors, errors
        finally:
            (OUT/'results.json').write_text(json.dumps({'checks':checks,'errors':errors,'clicks':await page.evaluate('clicked'),'responses':requests},ensure_ascii=False,indent=2),encoding='utf-8')
            await page.screenshot(path=str(OUT/'last-page.png'),full_page=True)
            await browser.close()


if __name__=='__main__':asyncio.run(main())
