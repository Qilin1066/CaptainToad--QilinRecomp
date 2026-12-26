"""tools/check/names.py finds one planted fault of each kind and is content with its repaired twin."""

import importlib.util
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("names", ROOT / "tools/check/names.py")
names = importlib.util.module_from_spec(spec)
spec.loader.exec_module(names)

FLOW = ".github/workflows/x.yml"
JOB = "on: push\njobs:\n  a:\n    steps:\n      - name: one\n        run: %s\n"
APP = names.APP
CMAKE = "add_executable(tool a.cpp)\nadd_test(NAME tool_test COMMAND tool)\n"

# kind, the files with the fault, the files repaired, a word of what is said
CASES = {
    "a switch nothing sets": ("switches", {"a.cpp": "#ifdef QILIN_X\n#endif\n"},
                              {"a.cpp": "#ifdef QILIN_X\n#endif\n", "CMakeLists.txt": "add_definitions(-DQILIN_X=1)"}, "QILIN_X"),
    "a setting nothing reads": ("settings", {"a.sh": "TOAD_SIZE=3 ./tool\n", "a.cpp": 'getenv("TOAD_SIZES");'},
                                {"a.sh": "TOAD_SIZE=3 ./tool\n", "a.cpp": 'getenv("TOAD_SIZE");'}, "TOAD_SIZE"),
    "an option not known": ("options", {"a.sh": "python3 tools/t.py --fast x\n", "tools/t.py": '"--faster"'},
                            {"a.sh": "python3 tools/t.py --faster x\n", "tools/t.py": '"--faster"'}, "--fast"),
    "a file not there": ("files", {"tools/a.sh": "sh tools/b.sh\n"}, {"tools/a.sh": "sh tools/b.sh\n", "tools/b.sh": ""}, "tools/b.sh"),
    "a target not there": ("targets", {"a.sh": "cmake --build b --target tol\n", "CMakeLists.txt": CMAKE},
                           {"a.sh": "cmake --build b --target tool\n", "CMakeLists.txt": CMAKE}, "tol"),
    "one test of a list not there": ("targets", {"a.sh": "ctest -R '^(tool_test|old_test)$'\n", "CMakeLists.txt": CMAKE},
                                     {"a.sh": "ctest -R '^(tool_test)$'\n", "CMakeLists.txt": CMAKE}, "old_test"),
    "a failure before a pipe": ("workflows", {FLOW: JOB % "sh make.sh | tee log"}, {FLOW: JOB % "sh make.sh > log"}, "pipe"),
    "a job not there": ("workflows", {FLOW: "jobs:\n  a:\n    needs: [b]\n    steps:\n"},
                        {FLOW: "jobs:\n  a:\n    needs: [b]\n    steps:\n  b:\n    steps:\n"}, "needs b"),
    "an artifact nothing uploads": (
        "workflows", {FLOW: JOB % "true" + "      - uses: actions/download-artifact@v5\n        with:\n          name: app\n"},
        {FLOW: JOB % "true" + "      - uses: actions/upload-artifact@v5\n        with:\n          name: app\n"
         "      - uses: actions/download-artifact@v5\n        with:\n          name: app\n"}, "downloads app"),
    "a resource not there": ("resources", {APP + "java/A.java": "R.string.hello"},
                             {APP + "java/A.java": "R.string.hello", APP + "res/values/s.xml": '<string name="hello">x</string>'}, "string/hello"),
    "a class not there": ("resources", {APP + "AndroidManifest.xml": '<service android:name=".Work"/>'},
                          {APP + "AndroidManifest.xml": '<service android:name=".Work"/>', APP + "java/Work.java": ""}, "Work"),
    "a native function no source has": ("resources", {APP + "java/A.java": "static native void tell(int a);"},
                                        {APP + "java/A.java": "static native void tell(int a);", "a.cpp": "void Java_a_b_A_tell("}, "tell"),
    "a message the app doesn't know": ("resources", {"a.cpp": "SDL_SendAndroidMessage(0x8001, 1)"},
                                       {"a.cpp": "SDL_SendAndroidMessage(0x8001, 1)", APP + "java/A.java": "int RATE = 0x8001;"}, "0x8001"),
    "a test nothing runs": ("tests", {"a_test.cpp": "return failed;"}, {"a_test.cpp": "return failed;", "CMakeLists.txt": "a_test.cpp"}, "run by nothing"),
    "a test that can't fail": ("tests", {"a_test.py": "def test_a():\n    look()\n", "b.sh": "a_test.py"},
                               {"a_test.py": "def look():\n    assert 0\ndef test_a():\n    look()\n", "b.sh": "a_test.py"}, "can't fail"),
}


class NamesTest(unittest.TestCase):
    def test_planted_faults(self) -> None:
        for what, (kind, faulty, repaired, word) in CASES.items():
            with self.subTest(what):
                found = list(getattr(names.Check(faulty), kind)())
                self.assertEqual(len(found), 1, found)
                self.assertIn(word, found[0])
                self.assertEqual(list(getattr(names.Check(repaired), kind)()), [])

    def test_every_switch_is_set_somewhere(self) -> None:
        """A switch that sources test but nothing sets leaves their code out without a word: the whole Android side of the
        window did not exist, as CMake never set QILIN_ANDROID. (The other kinds: a step of ci.yml.)"""
        check = names.Check(names.load(ROOT))
        self.assertEqual(list(check.switches()), [])
        self.assertGreater(check.looked["switch"], 20)


if __name__ == "__main__":
    unittest.main()
