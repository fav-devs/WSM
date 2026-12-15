import os, sys, tempfile, time, unittest
sys.path.insert(0, os.path.dirname(__file__))
import wsm_sync as s

def w(root, rel, text, mtime=None):
    p = os.path.join(root, rel); os.makedirs(os.path.dirname(p), exist_ok=True)
    open(p, "w").write(text)
    if mtime: os.utime(p, (mtime, mtime))

def bump(root, rel, text):   # an edit: new content and a clearly newer mtime
    p = os.path.join(root, rel); w(root, rel, text, time.time() + bump.n); bump.n += 5
bump.n = 5

class Base:
    def mk(self): raise NotImplementedError
    def setUp(self):
        self.t = tempfile.TemporaryDirectory(); self.win_dir = os.path.join(self.t.name, "win"); self.mac_dir = os.path.join(self.t.name, "mac")
        os.makedirs(self.win_dir); os.makedirs(self.mac_dir)
        self.win = s.LocalSide(self.win_dir); self.mac = self.mk()
    def tearDown(self): self.t.cleanup()
    def rd(self, root, rel): return open(os.path.join(root, rel)).read()
    def sync(self, **k): return s.sync(self.win, self.mac, **k)

    def test_both_directions_and_ignore(self):
        w(self.win_dir, "src/a.swift", "a"); w(self.mac_dir, "src/b.swift", "b"); w(self.win_dir, "node_modules/x/i.js", "x"); w(self.mac_dir, "DerivedData/o", "o")
        self.sync()
        self.assertEqual(self.rd(self.mac_dir, "src/a.swift"), "a"); self.assertEqual(self.rd(self.win_dir, "src/b.swift"), "b")
        self.assertFalse(os.path.exists(os.path.join(self.mac_dir, "node_modules"))); self.assertFalse(os.path.exists(os.path.join(self.win_dir, "DerivedData")))
        self.assertEqual(self.sync(), [])   # nothing to do: no churn, mtimes survive the copy
    def test_edits_both_ways(self):
        w(self.win_dir, "f.txt", "v1"); self.sync()
        bump(self.mac_dir, "f.txt", "mac edit"); self.sync(); self.assertEqual(self.rd(self.win_dir, "f.txt"), "mac edit")
        bump(self.win_dir, "f.txt", "win edit"); self.sync(); self.assertEqual(self.rd(self.mac_dir, "f.txt"), "win edit")
        self.assertEqual(self.sync(), [])
    def test_conflict_windows_wins(self):
        w(self.win_dir, "f.txt", "v1"); self.sync()
        bump(self.win_dir, "f.txt", "win edit"); bump(self.mac_dir, "f.txt", "mac edit"); self.sync()
        self.assertEqual(self.rd(self.mac_dir, "f.txt"), "win edit"); self.assertEqual(self.rd(self.win_dir, "f.txt"), "win edit")
        self.assertEqual(self.rd(self.mac_dir, "f.txt.mac-conflict"), "mac edit")
        self.assertFalse(os.path.exists(os.path.join(self.win_dir, "f.txt.mac-conflict")))
    def test_deletes_propagate(self):
        w(self.win_dir, "d.txt", "x"); w(self.win_dir, "e.txt", "y"); self.sync()
        os.remove(os.path.join(self.win_dir, "d.txt")); os.remove(os.path.join(self.mac_dir, "e.txt")); self.sync()
        self.assertFalse(os.path.exists(os.path.join(self.mac_dir, "d.txt"))); self.assertFalse(os.path.exists(os.path.join(self.win_dir, "e.txt")))
    def test_delete_vs_edit_keeps_edit(self):
        w(self.win_dir, "k.txt", "1"); self.sync()
        os.remove(os.path.join(self.win_dir, "k.txt")); bump(self.mac_dir, "k.txt", "2"); self.sync()
        self.assertEqual(self.rd(self.win_dir, "k.txt"), "2")
    def test_git_is_one_way(self):
        w(self.win_dir, ".git/HEAD", "ref: main"); w(self.win_dir, "a.c", "c"); self.sync()
        self.assertEqual(self.rd(self.mac_dir, ".git/HEAD"), "ref: main")
        bump(self.mac_dir, ".git/HEAD", "mac scribbled"); bump(self.mac_dir, "a.c", "mac edit"); self.sync()
        self.assertEqual(self.rd(self.mac_dir, ".git/HEAD"), "ref: main")   # reverted
        self.assertEqual(self.rd(self.win_dir, "a.c"), "mac edit")          # normal files go both ways
    def test_dry_run_and_project_ignore(self):
        w(self.win_dir, ".wsmignore", "# c\n*.o\n"); w(self.win_dir, "m.o", "obj"); w(self.win_dir, "m.c", "c")
        self.assertEqual([r for _, r in self.sync(dry=True)], [".wsmignore", "m.c"])
        self.assertFalse(os.path.exists(os.path.join(self.mac_dir, "m.c")))
        self.sync(); self.assertFalse(os.path.exists(os.path.join(self.mac_dir, "m.o")))
    def test_mtime_preserved(self):
        w(self.win_dir, "t.txt", "x", mtime=1700000000); self.sync()
        self.assertAlmostEqual(os.stat(os.path.join(self.mac_dir, "t.txt")).st_mtime, 1700000000, delta=1)

class LocalTests(Base, unittest.TestCase):
    def mk(self): return s.LocalSide(self.mac_dir)

class FakeSshTests(Base, unittest.TestCase):
    """Same behaviour through SshSide, with a fake `ssh` that runs the remote command locally."""
    def mk(self):
        fake = os.path.join(self.t.name, "fakessh.py")
        open(fake, "w").write("import subprocess,sys\nsys.exit(subprocess.run(['bash','-c',sys.argv[2]], stdin=sys.stdin.buffer).returncode)\n")
        return s.SshSide("fake", self.mac_dir.replace("\\", "/"), ssh=[sys.executable, fake], python='"%s"' % sys.executable.replace("\\", "/"))

if __name__ == "__main__": unittest.main()
