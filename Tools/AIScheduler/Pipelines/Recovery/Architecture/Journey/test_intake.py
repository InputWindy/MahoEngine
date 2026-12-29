"""Synthetic local packages only. Nothing from the test archives is executed."""
from hashlib import sha256
import io
import json
from pathlib import Path
import stat
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import urllib.error
import zipfile

from . import intake


SAMPLE = {"bin/game.exe": b"MZsynthetic", "analysis/report.md": "sample game description"}


class ImportTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.folder = Path(scratch.name).resolve()
        self.projects = self.folder / "projects"

    def archive(self, members, name="sample.zip"):
        target = self.folder / name
        with zipfile.ZipFile(target, "w", compression=zipfile.ZIP_DEFLATED) as bundle:
            for key, data in members.items():
                bundle.writestr(key, data)
        return target

    def load(self, members, name="sample.zip"):
        return intake.prepare(self.archive(members,name), self.projects)

    def test_single_input_preserves_tree_and_resumes_existing_state(self):
        source = self.archive({**SAMPLE, "bin/data/shapes.bin": b"asset",
                               "bin/settings.json": "{}", "bin/unins000.exe": b"MZnot-game"},
                              "含 空格.zip")
        state = intake.prepare(source.as_uri(), self.projects)
        key = sha256(source.read_bytes()).hexdigest()
        self.assertEqual(state, self.projects/key)
        self.assertEqual(intake.verify(state),dict(id=key,sha256=key,title="game",
                         entry="bin/game.exe", reports=["analysis/report.md"]))
        self.assertEqual((state/"package/bin/data/shapes.bin").read_bytes(),b"asset")
        self.assertTrue((state/"pause.request").is_file())
        (state/"pause.request").unlink()
        (state/"journey.json").write_bytes(b"existing")
        self.assertEqual(intake.prepare(source,self.projects),state)
        self.assertFalse((state/"pause.request").exists())
        self.assertEqual((state/"journey.json").read_bytes(),b"existing")
        source.unlink()
        self.assertEqual(intake.verify(state)["id"],key)

    def test_same_filename_separate_packages(self):
        a = self.load(SAMPLE)
        b = self.load({"adventure.exe": b"MZnew", "static.json": '{"items":[]}'})
        self.assertNotEqual(a,b)
        self.assertEqual(intake.verify(a)["entry"],"bin/game.exe")
        self.assertEqual(intake.verify(b)["entry"],"adventure.exe")
        self.assertFalse((b/"package/bin/game.exe").exists())

    def test_metadata_and_explicit_selection_below_wrapper_directory(self):
        config = {"title":"包装示例","entry":"bin/game.exe","reports":["analysis/","notes.txt"]}
        files = {**SAMPLE,"bin/other.exe":b"MZother", "notes.txt":"observations",
                 "analysis/sub/functions.csv":"name,length","analysis/token.json":"key",
                 "journey.json":json.dumps(config)}
        state = self.load({"wrapper/"+n:v for n,v in files.items()})
        data = intake.verify(state)
        self.assertEqual(data["title"],config["title"])
        self.assertEqual(data["entry"],"wrapper/bin/game.exe")
        self.assertEqual(data["reports"],["wrapper/analysis/report.md",
                                        "wrapper/analysis/sub/functions.csv","wrapper/notes.txt"])

    def test_tar_and_executable_by_content(self):
        source = self.folder/"archive.tar.gz"
        with tarfile.open(source,"w:gz") as archive:
            for name, binary in {"./bin/start":b"\x7fELFsynthetic","./notes.txt":b"example"}.items():
                info=tarfile.TarInfo(name)
                info.size=len(binary)
                archive.addfile(info,io.BytesIO(binary))
        state=intake.prepare(source,self.projects)
        self.assertEqual(intake.verify(state)["entry"],"bin/start")

    def test_reject_ambiguous_and_invalid_input_without_publication(self):
        for files in [
            {"only.exe":b"MZdemo"}, {"notes.txt":"no executable"},
            {"game.exe":b"not executable","notes.txt":"description"},
            {"only.exe":b"MZdemo","config.json":"{}","folder/credentials.json":"{}"},
            {**SAMPLE, "other.exe":b"MZother"},
            {**SAMPLE, "journey.json":json.dumps({"entry":"../bin/game.exe"})},
            {**SAMPLE, "journey.json":json.dumps({"reports":["missing"]})},
            {**SAMPLE, "journey.json":"not json"},
            {**SAMPLE, "journey.json":"[]"},
            {**SAMPLE, "analysis/report.md":b"\0\1\2"},
        ]:
            with self.subTest(members=list(files)):
                with self.assertRaises(ValueError):
                    self.load(files)
                self.assertEqual(list(self.projects.iterdir()),[])

    def test_conflicting_or_unsafe_paths(self):
        for name in ("../outside", "/outside", (self.folder/"outside").as_posix(), "input/../escape", r"x\..\escape",
                     "bin/game.exe:data", "aux.txt", "bin/example. ", "bin//entry", "bin/GAME.EXE",
                     "BIN/file.dat","bin/game.exe/file","bin"):
            with self.subTest(name=name):
                with self.assertRaises(ValueError):
                    self.load({**SAMPLE,name:b"unexpected"})
                self.assertEqual(list(self.projects.iterdir()),[])

    def test_instructions_are_never_reports(self):
        instructions={"AGENTS.md":"instruction","analysis/Skill.MD":"instruction",
                      "analysis/AGENTS.override.md":"instruction","analysis/CLAUDE.md":"instruction"}
        with self.assertRaisesRegex(ValueError,"静态分析报告"):
            self.load({"game.exe":b"MZfixture", **instructions})
        with self.assertRaisesRegex(ValueError,"reports"):
            self.load({**SAMPLE, **instructions, "journey.json":json.dumps({"reports":["AGENTS.md"]})})
        state=self.load({**SAMPLE, **instructions})
        self.assertEqual(intake.verify(state)["reports"],["analysis/report.md"])

    def test_unsupported_archive_links(self):
        link=zipfile.ZipInfo("link")
        link.create_system=3
        link.external_attr=(stat.S_IFLNK | 0o777) << 16
        with self.assertRaises(ValueError):
            self.load({**SAMPLE,link:"file"})
        source=self.folder/"symlink.tar"
        with tarfile.open(source,"w") as archive:
            bad=tarfile.TarInfo("link")
            bad.type=tarfile.SYMTYPE
            bad.linkname="file"
            archive.addfile(bad)
        with self.assertRaises(ValueError):
            intake.prepare(source,self.projects)
        self.assertEqual(list(self.projects.iterdir()),[])

    def test_limits_and_broken_archive(self):
        for key in ("MAX_SOURCE","MAX_FILE","MAX_MEMBERS","MAX_UNPACKED","MAX_DESCRIPTOR"):
            with self.subTest(key=key),patch.object(intake,key,1):
                with self.assertRaises(ValueError):
                    self.load(SAMPLE)
                self.assertEqual(list(self.projects.iterdir()),[])
        source=self.folder/"broken"
        source.write_bytes(b"not a zip")
        with self.assertRaises(ValueError):
            intake.prepare(source,self.projects)
        self.assertEqual(list(self.projects.iterdir()),[])

    def test_tampering_rejected_on_verify_and_reuse(self):
        for i, (name, content) in enumerate([
            ("project.json",b"{}"), ("source.archive",b"tampered"),
            ("package/bin/game.exe",b"MZsynthetiC"), ("package/new.txt",b"extra"),
            ("package/analysis/report.md",b"tampered"),
        ]):
            with self.subTest(name=name):
                source=self.archive({**SAMPLE,"index.bin":str(i)})
                state=intake.prepare(source,self.projects)
                (state/name).write_bytes(content)
                with self.assertRaises(ValueError):
                    intake.verify(state)
                with self.assertRaises(ValueError):
                    intake.prepare(source,self.projects)

    def test_https_is_offline_mock_and_source_is_not_persisted(self):
        signed="https://example.invalid/test?query=sensitive_value"
        source=self.archive(SAMPLE)
        response=io.BytesIO(source.read_bytes())
        response.geturl=lambda:signed
        response.headers={"Content-Length":str(source.stat().st_size)}
        with patch.object(intake.urllib.request,"build_opener") as build:
            build.return_value.open.return_value=response
            state=intake.prepare(signed,self.projects)
            build.return_value.open.assert_called_once_with(signed,timeout=60)
        self.assertNotIn("sensitive_value",(state/"project.json").read_text())
        with patch.object(intake.urllib.request,"build_opener") as build:
            build.return_value.open.side_effect=urllib.error.URLError(signed)
            with self.assertRaises(ValueError) as exc:
                intake.prepare(signed,self.projects)
            self.assertNotIn("sensitive_value",str(exc.exception))

    def test_no_insecure_or_remote_file_urls(self):
        with patch.object(intake.urllib.request,"build_opener") as build:
            for address in ("http://example.invalid/file","file://remote/share/x.zip",
                            "https://user:password@example.invalid/x","ftp://example.invalid/x"):
                with self.assertRaises(ValueError):
                    intake.prepare(address,self.projects)
            build.assert_not_called()


if __name__ == "__main__":
    unittest.main()
