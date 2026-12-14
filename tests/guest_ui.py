"""Run against a disposable TileOS server with seven free job slots."""
import io
import sys
import threading
from pathlib import Path
from http.client import HTTPConnection
from PIL import Image
from playwright.sync_api import sync_playwright
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'scripts'))
from lan_guest import Demo

with Demo(('127.0.0.1',0),int(sys.argv[1])) as d:
    threading.Thread(target=d.serve_forever,daemon=True).start()
    def check(path,token,expected):
        c=HTTPConnection(d.host,timeout=5)
        c.request('GET',path,headers={'X-Invitation':token})
        assert c.getresponse().status==expected
        c.close()
    check('/job/1','invalid',403)
    for path in ['/api/admin/state','/api/login','/job/1','/api/jobs']:
        check(path,d.token,404)
    with sync_playwright() as p:
        browser=p.chromium.launch(channel='msedge',headless=True,args=['--no-proxy-server'])
        page=browser.new_page(viewport={'width':390,'height':844},is_mobile=True,has_touch=True)
        page.goto('http://'+d.host+'/#'+d.token)
        assert page.evaluate('document.body.scrollWidth<=innerWidth')
        buf=io.BytesIO()
        sample=Image.new('RGB',(257,129),(30,55,100))
        sample.putpixel((0,128),(190,12,75))
        sample.save(buf,'PNG')
        page.set_input_files('#file',dict(name='test.png',mimeType='image/png',buffer=buf.getvalue()))
        for op in ['invert','sobel','grayscale','sharpen','emboss','rotate90','blur']:
            if op=='blur':
                page.select_option('#priority','normal')
                buf=io.BytesIO()
                Image.new('RGB',(768,512),(10,20,30)).save(buf,'JPEG')
                page.set_input_files('#file',dict(name='large.jpg',mimeType='image/jpeg',buffer=buf.getvalue()))
            page.select_option('#op',op)
            page.click('button')
            page.wait_for_selector('button:enabled',timeout=20000)
            assert page.is_visible('a'),page.inner_text('#msg')
            with page.expect_download() as dl:
                page.click('a')
            with Image.open(dl.value.path()) as im:
                if op=='rotate90':
                    expected=sample.transpose(Image.Transpose.ROTATE_270)
                    assert im.size==expected.size and im.convert('RGB').tobytes()==expected.tobytes()
                else:
                    assert im.size==((384,256) if op=="blur" else (257,129))
                if op=='invert':assert im.getpixel((0,0))==(225,200,155)
            print('PASS',op)
        browser.close()
    d.shutdown()
    d.request_local('/api/logout',b'')

with Demo(('127.0.0.1',0),int(sys.argv[1])) as new:
    assert new.token!=d.token and not new.jobs
    new.request_local('/api/logout',b'')
print('PASS fresh invitation')
