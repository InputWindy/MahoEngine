"""Loopback-only preview checks using temporary publications and no live scheduler."""
from http.client import HTTPConnection
import json
import os
from pathlib import Path
import subprocess
import tempfile
import threading
import unittest
from unittest.mock import patch

from . import project as p, serve


class Preview(unittest.TestCase):
    def setUp(self):
        folder=tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        state=Path(folder.name).resolve()/("d"*64)
        p.put(state/"project.json",dict(id=state.name,sha256=state.name,title="Demo",entry="app.exe",reports=["notes.md"]))
        self.index=state/"journey.json"
        for name,value in dict(STATE=state,INDEX=self.index,PORT=0).items():
            replace=patch.object(serve,name,value)
            replace.start()
            self.addCleanup(replace.stop)
        self.server=serve.server()
        self.addCleanup(self.server.server_close)
        thread=threading.Thread(target=self.server.serve_forever,args=(0.02,),daemon=True)
        thread.start()
        self.addCleanup(self.server.shutdown)
        self.base="0"*64
        self.head="a"*64
        root=state/"trees"/self.head
        for name,body in {"web/index.html":"<h1>New</h1>","web/app.js":"void 0",
                          "web/style.css":"body{}","play/menu.html":"old",
                          "menu/menu.js":"old","Saved/recordings/menu-media.js":"old"}.items():
            p.put(root/name,body)

    def get(self,path,expect=200,*,host=None):
        conn=HTTPConnection(*self.server.server_address,timeout=3)
        try:
            conn.request("GET",path,headers={"Host":host} if host else {})
            reply=conn.getresponse()
            self.assertEqual(reply.status,expect,path)
            return reply.headers,reply.read()
        finally:
            conn.close()

    def test_preview_waits_for_release(self):
        _,board=self.get("/")
        self.assertNotIn(b"/play/menu.html",board)
        self.assertIsNone(json.loads(self.get("/state.json")[1])["preview"])
        self.get("/web/index.html",404)
        for state in [
            dict(entry=p.ENTRY,base=self.base),
            dict(entry=p.ENTRY,head=self.head,base=self.head),
            dict(entry=p.ENTRY,head="b"*64,base=self.base),
            dict(entry="play/menu.html",head=self.head,base=self.base),
        ]:
            p.put(self.index,dict(state,projectId=serve.STATE.name))
            self.assertIsNone(json.loads(self.get("/state.json")[1])["preview"])
            self.get("/web/index.html",404)
            self.get("/web/app.js",404)
            self.get("/play/menu.html",404)

    def test_observations_before_planning_must_belong_to_this_package(self):
        packet=dict(session="hid-12345-1000000000000",status="complete",frames=3,
                    observations={"o1":{}},actions=[])
        path=serve.STATE/"play/observations.json"
        p.put(path,dict(packet,projectId="f"*64))
        self.assertFalse(serve.status()["player"])
        p.put(path,dict(packet,projectId=serve.STATE.name))
        self.assertIn("等待规划",serve.status()["status"])

    @unittest.skipUnless(os.environ.get("JOURNEY_TEST_CHROME")=="1","requires headless Chrome")
    def test_preview_has_its_own_browser_storage(self):
        p.put(self.index,dict(projectId=serve.STATE.name,entry=p.ENTRY,head=self.head,base=self.base,
                              tickets=[],route=[]))
        code="""
        const {core,executablePath}=require(process.argv[1]).dependencies();
        const {chromium}=require(core);
        (async()=>{
          const browser=await chromium.launch({headless:true,chromiumSandbox:true,
            executablePath,
            args:['--disable-background-networking','--disable-extensions','--no-first-run']});
          try{
            const tab=await browser.newPage();
            await tab.goto(process.argv[2]);
            await tab.waitForSelector('#preview:visible',{timeout:5000});
            await tab.evaluate(()=>localStorage.setItem('marker','board only'));
            const next=tab.waitForEvent('popup',{timeout:5000});
            await tab.locator('#preview').click();
            const preview=await next;
            await preview.waitForSelector('h1',{timeout:5000});
            if((await preview.locator('h1').innerText())!=='New'||new URL(preview.url()).host!==process.argv[3]
                ||await preview.evaluate(()=>localStorage.getItem('marker')!==null))throw Error('wrong preview origin');
          }finally{await browser.close();}
        })().catch(e=>{console.error(e);process.exitCode=1;});
        """
        port=self.server.server_port
        result=subprocess.run(["node","-e",code,p.HERE/"browser.cjs",
            f"http://127.0.0.1:{port}",serve.preview_host(port)],timeout=35,capture_output=True,
            creationflags=getattr(subprocess,"CREATE_NO_WINDOW",0))
        self.assertEqual(result.returncode,0,result.stderr.decode("utf8","replace"))

    def test_only_published_web_files_are_visible(self):
        p.put(self.index,dict(projectId="e"*64,entry=p.ENTRY,head=self.head,base=self.base,architecture="wrong"))
        self.assertNotIn("architecture",json.loads(self.get("/state.json")[1]))
        self.get("/web/index.html",404)
        p.put(self.index,dict(projectId=serve.STATE.name,entry=p.ENTRY,head=self.head,base=self.base,architecture="proposal"))
        data=json.loads(self.get("/state.json")[1])
        self.assertEqual(data["project"]["title"],"Demo")
        self.assertEqual(data["preview"],"/web/index.html")
        self.assertEqual(data["architecture"],"proposal")
        host=serve.preview_host(self.server.server_port)
        self.assertEqual(self.get(data["preview"],302)[0]["Location"],"http://"+host+"/web/index.html")
        self.assertEqual(self.get(data["preview"],host=host)[1],b"<h1>New</h1>")
        self.get("/state.json",403,host=host)
        self.get("/web/index.html",403,host="other.localhost:"+str(self.server.server_port))
        for path,mime in [("/web/app.js","text/javascript"),("/web/style.css","text/css")]:
            self.get(path,404)
            headers,_=self.get(path,host=host)
            self.assertEqual(headers.get_content_type(),mime)
            self.assertEqual(headers["Content-Security-Policy"],serve.WEB_CSP)
        for path in ["/play/menu.html","/menu/menu.js","/Saved/recordings/menu-media.js",
                     "/web/../play/menu.html","/web/%2e%2e/menu/menu.js"]:
            self.get(path,404)


if __name__=="__main__":
    unittest.main()
