"""End-to-end verification of lazyAssets and the built-in `featherpack` runtime module."""
import json
import subprocess
import tempfile
from pathlib import Path

from icons import pack


def test(root: Path):
    project = root / "lazy_demo"
    data_dir = project / "payload"
    data_dir.mkdir(parents=True)

    # Create a compressible ~256 KB file and a small text file
    (data_dir / "hello.txt").write_text("Hello Lazy FeatherPack!", encoding="utf8")
    big_content = (b"FeatherPackLazyStream0123456789\n" * 8192)
    (data_dir / "big.bin").write_bytes(big_content)

    (project / "Main.fe").write_text(
        'import featherpack;\n'
        'import os;\n'
        'import stdio;\n'
        'def main() {\n'
        '    if (!featherpack.IsBundled()) { throw Error("not bundled"); }\n'
        '    var bundleDir = os.GetEnv("FEATHER_BUNDLE_DIR");\n'
        '    if (bundleDir != "" && stdio.IO.Exists(bundleDir + "/payload/big.bin")) {\n'
        '        throw Error("lazy asset must NOT be extracted at startup!");\n'
        '    }\n'
        '    var items = featherpack.List("payload");\n'
        '    if (items.Length != 2) { throw Error("expected 2 lazy items"); }\n'
        '    var txt = featherpack.ReadText("payload/hello.txt");\n'
        '    var outDir = os.Args()[0];\n'
        '    var outBig = outDir + "/big.bin";\n'
        '    var ext = featherpack.OpenExtractor("payload/big.bin", outBig);\n'
        '    var steps = 0;\n'
        '    while (!ext.IsDone()) {\n'
        '        ext.Step(65536);\n'
        '        steps = steps + 1;\n'
        '    }\n'
        '    ext.Close();\n'
        '    var outSmall = outDir + "/hello.txt";\n'
        '    featherpack.ExtractTo("payload/hello.txt", outSmall);\n'
        '    stdio.Console.PrintLine(txt + "|steps=" + (steps as string));\n'
        '}\n',
        encoding="utf8",
    )

    config = project / "project.json"
    config.write_text(
        json.dumps({
            "name": "LazyDemo",
            "entry": "Main.fe",
            "outputDir": "out",
            "compress": "fast",
            "lazyAssets": ["payload>payload"],
        }),
        encoding="utf8",
    )

    res = subprocess.run([pack, "build", "-v"], cwd=project, capture_output=True, timeout=30)
    if res.returncode != 0:
        raise AssertionError((res.stdout, res.stderr))
    assert b"[lazy]" in res.stdout, res.stdout

    exe = project / "out" / "LazyDemo.exe"
    out_dir = root / "extracted"
    out_dir.mkdir()
    out = subprocess.check_output([exe, str(out_dir)], cwd=project, timeout=15).decode("utf8").strip()
    assert out.startswith("Hello Lazy FeatherPack!|steps="), out
    assert (out_dir / "hello.txt").read_text(encoding="utf8") == "Hello Lazy FeatherPack!"
    assert (out_dir / "big.bin").read_bytes() == big_content


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="FeatherPack lazy ") as temp:
        test(Path(temp))
    print("Lazy assets and built-in featherpack module passed")
