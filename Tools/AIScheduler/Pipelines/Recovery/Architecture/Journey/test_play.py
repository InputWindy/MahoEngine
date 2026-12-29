"""No guest or model required."""
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import time
import tomllib
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zipfile

from Journey import guest_boot as boot, guest_image as image, guest_session as vm, intake, play, project as p

class TestGuestTurn(unittest.TestCase):
    def setUp(self):
        tmp=tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        base=Path(tmp.name).resolve()
        self.folder=base/"hid-12345-1234567890123"
        self.folder.mkdir()
        replace=patch.object(play,"BASE",base)
        replace.start()
        self.addCleanup(replace.stop)
        vm=play.vm
        raw=[bytes([i])*vm.FRAME for i in (1,2)]
        self.images=self.folder/"display.xwd"
        self.images.write_bytes(vm.HELLO+b"".join(raw))
        s,e=[hashlib.sha256(data).hexdigest() for data in raw]
        self.write("frames",[dict(index=1,sha256=s),dict(index=2,sha256=e)])
        actions=[["wait",200]]
        self.write("decisions",[dict(frame=1,goal="sample",actions=actions,sha256=s)])
        self.write("events",[dict(input=t) for t in ["z","s",play.hid_actions.encode(actions),"s"]])
        self.write("player-findings",[dict(frame=2,start=1,end=2,startSha256=s,endSha256=e,
                    observed="change",system="test",hypothesis="maybe",check="repeat")])

    def write(self,name,rows):
        (self.folder/(name+".jsonl")).write_text("".join(json.dumps(x)+"\n" for x in rows),encoding="utf8")

    def test_prefix(self):
        packet=play.snapshot(self.folder,"running")
        self.assertEqual(play.verify(packet)["inputs"],1)
        with (self.folder/"frames.jsonl").open("ab") as sink:
            sink.write(b'{"index":')
        self.assertEqual(play.verify(packet)["notes"],1)
        with self.images.open("r+b") as f:
            f.seek(-1,2)
            f.write(b"\0")
        self.assertRaises(ValueError,play.verify,packet)

    def test_reject_wrong_frame_or_input(self):
        packet=play.snapshot(self.folder,"running")
        packet["actions"][0]["goal"]="tampered"
        self.assertRaises(ValueError,play.verify,packet)
        packet=play.snapshot(self.folder,"running")
        self.write("events",[])
        self.assertRaises(ValueError,play.verify,packet)

    def test_budget(self):
        (self.folder/"objective.json").write_text('{"batches": 1}')
        with patch.object(play.hid_console,"exchange",return_value="ok") as exchange:
            result=play.exchange(self.folder.name,dict(frame=2,actions=[["wait",100]]))
            self.assertEqual(result["status"],"ended")
            exchange.assert_not_called()
            self.assertEqual(play.exchange(self.folder.name,dict(frame=2,finding={})),"ok")

    def test_guest_only(self):
        cmd=play.command(SimpleNamespace(exe="codex",model=None),play.BASE,self.folder.name)
        self.assertIn("read-only",cmd)
        self.assertIn("--no-subagents",cmd)
        config=next(a for a in cmd if a.startswith("mcp_servers="))
        self.assertIn("play.py",config)
        self.assertIn('enabled_tools=["play"]',config)
        guest=tomllib.loads(config)["mcp_servers"]["guest"]
        self.assertEqual(guest["env"],{"JOURNEY_STATE":str(p.STATE)})
        self.assertEqual(guest["args"][-2:],[str(play.HERE),self.folder.name])


def unpack(data):
    """Independent reader for the synthetic guest images. Never launch a program."""
    entries={}
    offset=0
    while data[offset:offset+6]==b"070701":
        fields=[int(data[offset+i:offset+i+8],16) for i in range(6,110,8)]
        start=offset+110
        end=start+fields[11]
        name=data[start:end-1].decode()
        body=(end+3)//4*4
        entries[name]=data[body:body+fields[6]]
        offset=(body+fields[6]+3)//4*4
    return entries


class TestPackageIsolation(unittest.TestCase):
    def setUp(self):
        tmp=tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root=Path(tmp.name).resolve()
        self.exe="app dir/程序 '$(false).exe"
        pe=bytearray(128)
        pe[:2]=b"MZ"
        pe[60:64]=struct.pack("<I",64)
        pe[64:70]=b"PE\0\0\x4c\x01"
        pe[88:90]=b"\x0b\x01"
        self.program=bytes(pe)
        path=self.root/"sample.zip"
        with zipfile.ZipFile(path,"w") as archive:
            archive.writestr(self.exe,self.program)
            archive.writestr("app dir/content/sub/file.bin",b"same-package-data")
            archive.writestr("analysis.txt","synthetic report")
        self.state=intake.prepare(path,self.root/"projects")
        self.info=intake.verify(self.state)
        self.base=self.state/"play"
        self.base.mkdir()
        runtime=self.root/"runtime.cpio"
        runtime.write_bytes(b"test")
        for obj,key,value in ((p,"STATE",self.state),(play,"BASE",self.base),
                              (play,"STOP",self.base/"pause.request"),(image,"RUNTIME",runtime),
                              (image,"RUNTIME_SHA",image.fingerprint(runtime))):
            replacement=patch.object(obj,key,value)
            replacement.start()
            self.addCleanup(replacement.stop)
        self.stop=self.root/"stopped"

    def test_init_only_gets_a_path_record_and_payload(self):
        out=self.root/"image"
        key,disk=boot.assemble(out,self.state,self.info,"wine32",self.stop)
        self.assertEqual(key,image.fingerprint(out))
        self.assertIsNone(disk)
        files=unpack(out.read_bytes()[4:])
        self.assertEqual(files["payload/"+self.exe],self.program)
        self.assertEqual(files["payload/app dir/content/sub/file.bin"],b"same-package-data")
        self.assertNotIn(self.exe.encode(),files["init"])
        self.assertNotIn(b"$(false)",files["init"])
        self.assertEqual(files["launch"].decode(),"wine32\napp dir\n程序 '$(false).exe\n")
        self.assertNotIn(b".exe",files["launch"][:8])
        args=boot.command_line(out)
        self.assertEqual(args[args.index("-initrd")+1],str(out))
        for flag in ("-display","-nic"):
            self.assertEqual(args[args.index(flag)+1],"none")
        self.assertFalse({"-net","-fsdev","-virtfs","-netdev","-vnc"} & set(args))
        self.assertNotIn(self.exe," ".join(args))
        self.assertNotIn(str(self.state/"package")," ".join(args))

    def test_data_disk_contains_only_payload(self):
        out=self.root/"image"
        with patch.object(boot,"storage",return_value=(10,True)), patch.object(image,"_modules"):
            _,disk=boot.assemble(out,self.state,self.info,"wine32",self.stop)
        boot_files=unpack(out.read_bytes()[4:])
        self.assertNotIn("payload/"+self.exe,boot_files)
        self.assertIn(b"/dev/sda",boot_files["init"])
        data=self.root/"payload.raw"
        self.assertEqual(data.stat().st_size%512,0)
        self.assertEqual(disk,image.fingerprint(data))
        entries=unpack(data.read_bytes())
        self.assertEqual(entries["payload/"+self.exe],self.program)
        self.assertNotIn("init",entries)
        cmd=boot.command_line(out,disk=True)
        self.assertTrue(any("driver=file,node-name=payload-file,read-only=on,filename=" in s for s in cmd))
        self.assertIn("driver=raw,node-name=payload,read-only=on,file=payload-file",cmd)
        self.assertTrue(any("blkreplay" in s and "read-only=on" in s for s in cmd))

    def test_preflight_does_not_run_or_resume(self):
        pause=self.state/"pause.request"
        self.assertTrue(pause.exists())
        with patch.object(image,"check_tools"), patch.object(boot,"os",SimpleNamespace(name="nt")), \
             patch.object(vm.subprocess,"Popen",side_effect=AssertionError("process spawned")):
            self.assertEqual(play.preflight(),"wine32")
            image.RUNTIME.write_bytes(b"mutated")
            with self.assertRaisesRegex(ValueError,"摘要"):
                play.preflight()
            with self.assertRaisesRegex(ValueError,"paused"):
                play.run(1800,60)
        self.assertTrue(pause.exists())
        self.assertFalse(list(self.base.iterdir()))

    def test_reject_unsupported_programs_and_paths(self):
        test=self.root/"entry"
        for bits,machine in ((1,3),(2,62)):
            elf=bytearray(64)
            elf[:6]=b"\x7fELF"+bytes([bits,1])
            elf[16:20]=struct.pack("<HH",2,machine)
            test.write_bytes(elf)
            self.assertEqual(boot.platform(test),f"linux{32*bits}")
        test.write_bytes(self.program.replace(b"\x4c\x01",b"\x64\x86"))
        with self.assertRaisesRegex(ValueError,"Wine64"):
            boot.platform(test)
        test.write_bytes(b"not a binary")
        self.assertRaises(ValueError,boot.platform,test)
        for name in ("../entry",(self.root/"game").as_posix(),"abc\ndef","/absolute","x\\y"):
            self.assertRaises(ValueError,boot.package_path,name)

    def test_tamper_blocked_before_dispatch(self):
        (self.state/"pause.request").unlink()
        (self.state/"package"/self.exe).write_bytes(b"tampered")
        with patch.object(vm,"run") as run:
            self.assertRaises(ValueError,play.run,1800,60)
            run.assert_not_called()

    def test_bound_session_roundtrip(self):
        # The in-memory QMP double accepts only focus, screen sampling and one explicit input.
        out=self.base/"hid-000000123-1700000001000"
        (self.state/"pause.request").unlink()
        ordered=[]
        frame=struct.pack(">20I",*vm.XWD)
        def send(g,token):
            ordered.append(token)
            if token=="s":
                with (out/"display.xwd").open("ab") as sink:
                    sink.write(frame+bytes([len(ordered)])*(vm.FRAME-len(frame)))
            with (out/"serial.txt").open("ab") as log:
                log.write(f"ACTION {token} 0.1\nDONE\n".encode())
        def until(predicate,seconds):
            end=time.monotonic()+min(seconds,5)
            while not predicate():
                if time.monotonic()>end:
                    raise TimeoutError("fake guest timed out")
                time.sleep(.005)
        def player(folder,stop,seconds):
            seen={}
            def exchange(order):
                resp=play.exchange(out.name,order,seen=seen,timeout=2)
                play.hid_mcp.answer(resp,folder,seen)
                return resp
            self.assertEqual(exchange(None)["frame"],1)
            self.assertEqual(exchange(dict(frame=1,goal="observe",actions=[["wait",150]]))["frame"],2)
            note=dict(start=1,end=2,observed="changed",system="test",hypothesis="unknown",check="repeat")
            self.assertEqual(exchange(dict(frame=2,finding=note))["finding"],"saved")
            p.put(out/"player-receipt.json",dict(status="completed"))
            (out/"independent.md").write_text("test")
        def record(cmd,folder,stop,seconds,player,batches):
            (folder/"serial.txt").write_bytes(b"CONTROL\n")
            (folder/"display.xwd").write_bytes(vm.HELLO)
            (folder/"input.rr").write_bytes(b"test")
            g=SimpleNamespace(call=lambda name:None,count=lambda:1,until=until,stop=stop,
                              deadline=time.monotonic()+seconds)
            vm.play(g,folder,player,batches)
        with patch.object(vm,"_send",send),patch.object(vm,"_record",record):
            vm.run(out,play.Stop(),self.info,"wine32",120,2,player)
        self.assertEqual(ordered,["z","s",play.hid_actions.encode([["wait",150]]),"s"])
        packet=play.snapshot(out,"complete")
        self.assertEqual(packet["projectId"],self.info["id"])
        self.assertEqual(play.verify(packet)["notes"],1)
        wrong=dict(packet,projectId="0"*64)
        wrong.pop("digest")
        wrong["digest"]=play.digest(wrong)
        self.assertRaises(ValueError,play.verify,wrong)
        self.assertFalse(list(out.rglob("*.initrd")))
        (out/"serial.txt").write_bytes(b"")
        self.assertRaises(ValueError,play.verify,packet)

if __name__=="__main__":
    unittest.main()
