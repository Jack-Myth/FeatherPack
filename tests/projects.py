"""End-to-end project path and override checks for the Windows CLI."""
import json
import struct
import subprocess
import tempfile
from pathlib import Path

from icons import check_icon, fixture, pack


def run(cwd, *args, fail=False):
    result = subprocess.run([pack, *args], cwd=cwd, capture_output=True, timeout=30)
    if (result.returncode != 0) != fail:
        raise AssertionError((args, result.stdout, result.stderr))
    return result.stderr if fail else result.stdout


def subsystem(exe):
    image = exe.read_bytes()
    pe = struct.unpack_from("<I", image, 60)[0]
    return struct.unpack_from("<H", image, pe + 24 + 68)[0]


def execute(exe):
    return subprocess.check_output([exe], cwd=exe.parent, timeout=10).strip()


def test(root):
    assert b'--add-asset "src>dest"' in run(root, "--help")
    project = root / "demo files"
    assets = project / "data"
    assets.mkdir(parents=True)
    config = project / "project.json"
    (project / "Main.fe").write_text(
        'import os;\nimport stdio;\ndef main() {\n'
        '    var dir = os.GetEnv("FEATHER_BUNDLE_DIR");\n'
        '    stdio.Console.PrintLine(stdio.IO.ReadAllText(dir+"/res/a.txt") + '
        'stdio.IO.ReadAllText(dir+"/res/b.txt"));\n}\n', encoding="utf8")
    (assets / "a.txt").write_bytes(b"a")
    (assets / "b.txt").write_bytes(b"b")
    (root / "patch=v2.txt").write_bytes(b"X")
    (project / "app.ico").write_bytes(fixture())
    (project / "name=value.txt").write_bytes(b"literal")
    settings = dict(name="Example", entry="Main.fe", assets=["data>res", "name=value.txt", "data/a.txt>res/k=v.txt"],
                    outputDir="out", gui=True, icon="app.ico", compress="fast")
    config.write_text(json.dumps(settings), encoding="utf-8-sig")

    log = run(project, "build")
    default = project / "out" / "Example.exe"
    assert b"zstd level 3" in log and subsystem(default) == 2
    check_icon(default, fixture())
    assert execute(default) == b"ab"

    other = root / "other.exe"
    log = run(root, "--console", "--no-compress", "-o", other.name, config,
              "--add-asset", "patch=v2.txt>res/a.txt", "-v")
    assert b"uncompressed" in log and b"[asset]" in log
    assert b"name=value.txt" in log and b"res/k=v.txt" in log
    assert subsystem(other) == 3 and execute(other) == b"Xb"
    assert execute(default) == b"ab"
    assert json.loads(config.read_text(encoding="utf-8-sig")) == settings

    # A replaced individual input need not be present at the original location.
    settings.update(assets=["missing>res/a.txt", "data/b.txt>res/b.txt"])
    config.write_text(json.dumps(settings), encoding="utf8")
    run(root, config, "--add-asset", "patch=v2.txt>res/a.txt", "--console", "-o", other.name)
    assert execute(other) == b"Xb"

    # Unused paths must not be opened before command-line overrides are applied.
    (root / "override.fe").write_text("def main() {}\n", encoding="utf8")
    settings.pop("outputDir")
    settings.update(entry="missing.fe", output="unused.exe", aot=True, cpu="native",
                    verbose=True, icon="missing.ico", assets="missing",
                    extraModules=["missing"], binaries=["missing.dll"])
    config.write_text(json.dumps(settings), encoding="utf8")
    log = run(root, "build", project.name, "--entry", "override.fe", "--output-dir", "bin",
              "--name", "other", "--no-icon", "--no-aot", "--cpu", "generic",
              "--clear-assets", "--clear-extra-modules", "--clear-binaries",
              "--no-verbose", "--compress", "default", "--console")
    assert b"zstd level 9" in log and b"[entry]" not in log
    assert subsystem(root / "bin" / "other.exe") == 3
    assert not (project / "unused.exe").exists()

    for data, expected in [
        ("{", b"project.json"), ("{}", b"entry"),
        ('{"entry":"Main.fe","gui":"false"}', b"gui"),
        ('{"entry":"Main.fe","assets":[false]}', b"assets"),
        ('{"entry":"Main.fe","assets":"data>../outside"}', b"asset path"),
        ('{"entry":"Main.fe","compress":"bad"}', b"compression"),
    ]:
        config.write_text(data, encoding="utf8")
        diagnostic = run(root, config, fail=True)
        assert expected in diagnostic, diagnostic
    assert b"missing value" in run(root, config, "--output", fail=True)
    for mapping in (">dest", "src>", "src>dest>extra"):
        assert b"asset" in run(root, "override.fe", "--add-asset", mapping, fail=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="FeatherPack project ") as temp:
        test(Path(temp))
    print("Project builds and CLI precedence passed")
