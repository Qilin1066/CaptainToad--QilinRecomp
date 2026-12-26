"""check-java-api.py: calls newer than the app's oldest Android are found, inherited ones by their own level."""
import importlib.util
import struct
import tempfile
import unittest
from pathlib import Path

root = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("check_java_api", root / "tools/player-kit/check-java-api.py")
api = importlib.util.module_from_spec(spec)
spec.loader.exec_module(api)

SDK = """<?xml version="1.0"?><api version="3">
<class name="java/lang/Object" since="1"><method name="hashCode()I"/></class>
<class name="java/io/Reader" since="1"><extends name="java/lang/Object"/><method name="read()I"/>
  <method name="readAll()Ljava/lang/String;" since="35"/></class>
<class name="java/io/LineReader" since="26"><extends name="java/io/Reader"/>
  <method name="of(I)V" since="34"/><method name="of(J)V"/><field name="LIMIT" since="35"/></class>
</api>"""


def class_file(own, parent, uses):
    """A class file's head: its constant pool with `uses` (tag, class, name, descriptor), itself and its parent."""
    pool = []

    def add(data, places=1):
        pool.append(data)
        pool.extend([b""] * (places - 1))
        return len(pool) - places + 1

    def text(value):
        return add(b"\x01" + struct.pack(">H", len(value.encode())) + value.encode())

    def named(value):
        return add(b"\x07" + struct.pack(">H", text(value)))

    add(b"\x05" + bytes(8), 2)  # a long takes two places: what follows is still read right
    for tag, cls, name, descriptor in uses:
        owner = named(cls)
        member = add(b"\x0c" + struct.pack(">HH", text(name), text(descriptor)))
        add(bytes([tag]) + struct.pack(">HH", owner, member))
    this, above = named(own), named(parent)
    return b"\xca\xfe\xba\xbe" + struct.pack(">HHH", 0, 61, len(pool) + 1) + b"".join(pool) + struct.pack(">HHH", 0x20, this, above)


class JavaApi(unittest.TestCase):
    def check(self, *classes, oldest=33):
        with tempfile.TemporaryDirectory() as folder:
            top = Path(folder)
            (top / "api.xml").write_text(SDK, encoding="utf-8")
            (top / "app").mkdir()
            for index, data in enumerate(classes):
                (top / "app" / f"C{index}.class").write_bytes(data)
            return api.check(top / "app", api.Levels(top / "api.xml"), oldest)

    def test_new_overload_is_found_and_the_old_one_passes(self):
        looked, bad = self.check(class_file("app/A", "java/lang/Object", [(10, "java/io/LineReader", "of", "(I)V"),
                                                                       (10, "java/io/LineReader", "of", "(J)V")]))
        self.assertGreater(looked, 2)
        self.assertEqual(bad, ["app/A: java/io/LineReader.of needs Android API 34, the app runs from 33"])

    def test_inherited_members_and_fields(self):
        uses = [(10, "java/io/LineReader", "hashCode", "()I"), (10, "java/io/LineReader", "readAll", "()Ljava/lang/String;"),
                (9, "java/io/LineReader", "LIMIT", "I")]
        _, bad = self.check(class_file("app/A", "java/lang/Object", uses))
        self.assertEqual([line.split()[1] for line in bad], ["java/io/LineReader.LIMIT", "java/io/LineReader.readAll"])

    def test_a_call_through_the_apps_own_class(self):
        _, bad = self.check(class_file("app/Mine", "java/io/LineReader", []),
                            class_file("app/User", "java/lang/Object", [(10, "app/Mine", "readAll", "()Ljava/lang/String;")]))
        self.assertEqual(bad, ["app/User: java/io/LineReader.readAll needs Android API 35, the app runs from 33"])

    def test_a_class_that_came_later(self):
        _, bad = self.check(class_file("app/A", "java/io/LineReader", []), oldest=21)
        self.assertEqual(bad, ["app/A: java/io/LineReader needs Android API 26, the app runs from 21"])


if __name__ == "__main__":
    unittest.main()
