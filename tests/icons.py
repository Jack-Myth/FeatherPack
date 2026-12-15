"""Windows smoke test for both stubs and their PE icon resources."""
import ctypes as win
from ctypes import wintypes as wt
from pathlib import Path
import struct
import subprocess
import tempfile

pack = Path(__file__).resolve().parents[1] / "out" / "featherpack.exe"
kernel = win.WinDLL("kernel32", use_last_error=True)


def api(name, result, *params):
    func = getattr(kernel, name)
    func.restype, func.argtypes = result, params
    return func


load = api("LoadLibraryExW", wt.HMODULE, wt.LPCWSTR, wt.HANDLE, wt.DWORD)
free = api("FreeLibrary", wt.BOOL, wt.HMODULE)
find = api("FindResourceW", wt.HANDLE, wt.HMODULE, wt.LPVOID, wt.LPVOID)
size = api("SizeofResource", wt.DWORD, wt.HMODULE, wt.HANDLE)
read = api("LoadResource", wt.HANDLE, wt.HMODULE, wt.HANDLE)
lock = api("LockResource", wt.LPVOID, wt.HANDLE)


def resource(module, kind, key):
    ref = find(module, key, kind)
    if not ref:
        raise win.WinError(win.get_last_error())
    return win.string_at(lock(read(module, ref)), size(module, ref))


def check_icon(exe, icon):
    module = load(str(exe), None, 2)  # LOAD_LIBRARY_AS_DATAFILE
    if not module:
        raise win.WinError(win.get_last_error())
    try:
        group = resource(module, 14, 1)
        assert group[:6] == icon[:6]
        count = struct.unpack_from("<H", icon, 4)[0]
        assert len(group) == 6 + 14 * count
        for i in range(count):
            entry = 6 + i * 16
            pos = 6 + i * 14
            assert group[pos:pos+12] == icon[entry:entry+12]
            length, offset = struct.unpack_from("<II", icon, entry+8)
            key = struct.unpack_from("<H", group, pos+12)[0]
            assert resource(module, 3, key) == icon[offset:offset+length]
    finally:
        free(module)


def fixture():
    # Two opaque 32-bit DIBs, each followed by a DWORD-aligned AND mask.
    data = bytearray(struct.pack("<HHH", 0, 1, 2))
    payload = bytearray()
    for n in (16, 32):
        image = struct.pack("<IiiHHIIiiII", 40, n, 2*n, 1, 32, 0, n*n*4, 0, 0, 0, 0)
        image += bytes((n, 120, 245, 255)) * (n*n) + bytes(n*4)
        data.extend(struct.pack("<BBBBHHII", n, n, 0, 0, 1, 32, len(image), 38+len(payload)))
        payload.extend(image)
    return data + payload


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="FeatherPack icons ") as folder:
        root = Path(folder)
        (root / "demo.fe").write_text("def main() {}\n", encoding="utf8")
        ico = root / "multi size.ico"
        app = root / "test.exe"
        args = [pack, "demo.fe", "-o", app, "--icon", ico]
        icon = fixture()
        ico.write_bytes(icon)
        for flags in ([], ["--gui"]):
            subprocess.run(args + flags, cwd=root, check=True)
            check_icon(app, icon)
            subprocess.run([app], cwd=root, check=True, timeout=10)
        previous = app.read_bytes()
        for bad in (b"", b"broken", icon[:30], icon[:-1], icon[:18]+b"\xff"*4+icon[22:]):
            ico.write_bytes(bad)
            result = subprocess.run(args, cwd=root, capture_output=True)
            assert result.returncode != 0 and b"ICO" in result.stderr, result
            assert app.read_bytes() == previous
        (root / "demo.fe").write_text(
            'import stdio;\ndef main() { stdio.Console.PrintLine("logged"); }\n',
            encoding="utf8",
        )
        subprocess.run([pack, "demo.fe", "-o", app, "--gui"], cwd=root, check=True)
        subprocess.run([app], cwd=root, check=True, timeout=10, close_fds=True)
        output = subprocess.check_output([app], cwd=root, timeout=10)
        assert output.strip() == b"logged", output
        print("Console/GUI icons, invalid input and GUI logging checks passed")
