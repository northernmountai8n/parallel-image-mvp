"""Run on an empty one-click demo with Edge installed. Rotates the test invitation."""
from playwright.sync_api import sync_playwright
from PIL import Image
import io
with sync_playwright() as p:
 b=p.chromium.launch(channel='msedge',headless=True,args=['--no-proxy-server'])
 a=b.new_page(viewport={'width':1366,'height':768})
 a.on('pageerror',lambda x:print(str(x)))
 a.set_default_timeout(7000)
 a.goto('http://127.0.0.1:18766/')
 a.click('[onclick="doManualLogin()"]')
 a.click('#inviteOpen')
 a.wait_for_selector('#inviteQR')
 box=a.locator('#invitePanel').bounding_box()
 assert abs(box['x']+box['width']/2-683)<2 and abs(box['y']+box['height']/2-384)<2

 a.click('#inviteFull')
 a.wait_for_function('!!document.fullscreenElement')
 a.wait_for_function("document.querySelector('#invitePanel').offsetWidth>=innerWidth-2")
 a.click('#inviteFull')
 def info():
  return a.evaluate("async()=>await (await fetch('/invite',{headers:{'X-TileOS':'invite'}})).json()")
 url=info()['url']
 g=b.new_page(viewport={'width':390,'height':844})
 g.goto(url)
 a.wait_for_function("document.querySelector('#inviteState').innerText.includes('已连接')")
 buf=io.BytesIO()
 Image.new('RGB',(120,120),'blue').save(buf,'PNG')
 g.set_input_files('#file',dict(name='sample.png',mimeType='image/png',buffer=buf.getvalue()))
 g.click('button')
 g.wait_for_selector('a',timeout=10000)
 a.wait_for_function("document.querySelector('#inviteDetail').innerText.includes('最近作业')")
 a.on('dialog',lambda d:d.accept())
 a.click('#inviteRenew')
 a.wait_for_function("document.querySelector('#inviteDetail').innerText.includes('0 / 10')")
 assert info()['url']!=url
 assert g.evaluate("async()=> (await fetch('/presence',{headers:{'X-Invitation':location.hash.slice(1)}})).status")==403
 a.click('#inviteClose')
 a.evaluate("switchAccount('alice')")
 assert a.evaluate("async()=> (await fetch('/invite',{headers:{'X-TileOS':'invite'}})).status")==403
 print('PASS full screen, presence, upload, completion, rotation, revoked invitation, non-admin denial')
 b.close()
