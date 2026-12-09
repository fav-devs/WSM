import os, tempfile, time, unittest, sys
sys.path.insert(0, os.path.dirname(__file__))
import wsm_sync as s

def w(root, rel, text):
    p = os.path.join(root, rel); os.makedirs(os.path.dirname(p), exist_ok=True)
    open(p, "w").write(text)

class T(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory(); self.win = os.path.join(self.t.name, "win"); self.mac = os.path.join(self.t.name, "mac")
        os.makedirs(self.win); os.makedirs(self.mac)
    def tearDown(self): self.t.cleanup()
    def rd(self, root, rel): return open(os.path.join(root, rel)).read()
    def test_both_directions_and_ignore(self):
        w(self.win, "src/a.swift", "a"); w(self.mac, "src/b.swift", "b"); w(self.win, "node_modules/x/i.js", "x"); w(self.mac, "DerivedData/o", "o")
        s.sync(self.win, self.mac)
        self.assertEqual(self.rd(self.mac, "src/a.swift"), "a"); self.assertEqual(self.rd(self.win, "src/b.swift"), "b")
        self.assertFalse(os.path.exists(os.path.join(self.mac, "node_modules"))); self.assertFalse(os.path.exists(os.path.join(self.win, "DerivedData")))
        self.assertEqual(s.sync(self.win, self.mac), [])
    def test_conflict_windows_wins(self):
        w(self.win, "f.txt", "v1"); s.sync(self.win, self.mac)
        w(self.win, "f.txt", "win edit"); w(self.mac, "f.txt", "mac edit"); s.sync(self.win, self.mac)
        self.assertEqual(self.rd(self.mac, "f.txt"), "win edit"); self.assertEqual(self.rd(self.win, "f.txt"), "win edit")
        self.assertEqual(self.rd(self.mac, "f.txt.mac-conflict"), "mac edit")
        self.assertFalse(os.path.exists(os.path.join(self.win, "f.txt.mac-conflict")))
    def test_deletes_propagate(self):
        w(self.win, "d.txt", "x"); w(self.win, "e.txt", "y"); s.sync(self.win, self.mac)
        os.remove(os.path.join(self.win, "d.txt")); os.remove(os.path.join(self.mac, "e.txt")); s.sync(self.win, self.mac)
        self.assertFalse(os.path.exists(os.path.join(self.mac, "d.txt"))); self.assertFalse(os.path.exists(os.path.join(self.win, "e.txt")))
    def test_delete_vs_edit_keeps_edit(self):
        w(self.win, "k.txt", "1"); s.sync(self.win, self.mac)
        os.remove(os.path.join(self.win, "k.txt")); w(self.mac, "k.txt", "2"); s.sync(self.win, self.mac)
        self.assertEqual(self.rd(self.win, "k.txt"), "2")
    def test_dry_run_and_project_ignore(self):
        w(self.win, ".wsmignore", "# c\n*.o\n"); w(self.win, "m.o", "obj"); w(self.win, "m.c", "c")
        self.assertEqual([r for _, r in s.sync(self.win, self.mac, dry=True)], [".wsmignore", "m.c"])
        self.assertFalse(os.path.exists(os.path.join(self.mac, "m.c")))
        s.sync(self.win, self.mac); self.assertFalse(os.path.exists(os.path.join(self.mac, "m.o")))
if __name__ == "__main__": unittest.main()
