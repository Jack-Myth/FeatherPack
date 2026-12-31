# FeatherPack

Single-file executable bundler for [ProjectFeather](file:///C:/Users/JackMyth/Documents/ProjectFeather), written in **Feather** with a lightweight C++ native host module (`packhost.felib.dll`) and runtime stubs (`featherpack-stub.exe` / `featherpack-stub-gui.exe`).

## Architecture

- **PE Resource Embedding (`RT_RCDATA` / `FEATHER_BUNDLE`)**: Instead of appending raw bytes after the PE image, FeatherPack writes the `FPK2` bundle into the executable's standard Windows PE resource section via `BeginUpdateResourceW` / `UpdateResourceW`. At runtime the stub reads it zero-copy with `FindResourceW` + `LockResource`.
- **Zero-Disk Pure Script Execution**: Entry and dependent script modules are compiled to `.fbc` bytecode and deserialized directly from memory (`DeserializeProgram`). Pure-script bundles never touch the disk or create temporary folders.
- **Runtime Extraction**: Each process extracts native modules, shared DLL dependencies, AOT images, and assets into its own `FeatherPack-<id>` directory under the system temporary directory. `FEATHER_BUNDLE_DIR` points to that directory for the lifetime of the process. The stub removes the directory at shutdown after unloading the bundle. Forced termination can leave the directory on disk.
- **Feather-Written CLI**: Project loading (scripts/project.fe), argument parsing (`scripts/args.fe`), bundling orchestration (`scripts/bundler.fe`), and entry point (`scripts/main.fe`) are written in Feather itself.

## Build & Self-Pack

Run the one-click script to compile the C++ stubs/`packhost.felib.dll` and self-pack FeatherPack into a standalone `out\featherpack.exe`:

```powershell
.\build-self.ps1
```

Or build the native targets manually from an x64 Visual Studio Developer Command Prompt:

```powershell
meson setup build
meson compile -C build
```

## Project files

FeatherPack reads UTF-8 JSON directly. Pass a file, a directory containing `project.json`, or use `build` in the project directory. Script inputs also work without a manifest.

```powershell
featherpack build
featherpack build .\demo
featherpack .\demo\project.json --console --no-aot -o .\debug.exe
featherpack build .\demo --add-asset ".\replacement.png>assets/logo.png"
```

```json
{
  "name": "Gallery",
  "entry": "Main.fe",
  "outputDir": "dist",
  "gui": true,
  "icon": "Gallery.ico",
  "assets": ["assets", "../common/shaders>rk/shaders"],
  "compress": "fast"
}
```

JSON paths resolve from the manifest's parent directory. Command-line paths resolve from the caller's working directory. Explicit command-line values win regardless of where the input appears. Unspecified settings come from the project, then built-in defaults. An explicit output filename takes precedence over a generated name.

| JSON key | Command line | Behavior |
| --- | --- | --- |
| `entry` | `--entry` | Required script path, unless provided on the CLI |
| `name` | `--name` | Filename stem, defaults to the entry stem |
| `output`, `outputDir` | `-o`, `--output`, `--output-dir` | Choose one. Either CLI option overrides both JSON output settings. Projects default to `<name>.exe` beside the manifest |
| `gui` | `--gui`, `--console`, `--no-gui` | Boolean, default false |
| `icon`, `uac`, `stub` | `--icon`, `--no-icon`, `--uac`, `--admin`, `--no-uac`, `--stub` | Optional ICO, Windows UAC manifest level (`asInvoker`, `highestAvailable`, `requireAdministrator`), and custom executable template |
| `aot`, `cpu`, `featherc` | `--aot`, `--aot=fnc`, `--aot=static`, `--no-aot`, `--cpu`, `--featherc` | AOT defaults to false. `--aot` / `true` / `"fnc"` compiles scripts to `.fnc` using the interpreter-free AOT stub; `--aot=static` / `"static"` statically links all scripts directly into the executable (zero temp `.fnc` extraction). CPU is generic, v3 or native |
| `compress` | `--compress`, `--no-compress` | none, fast, default or best |
| `verbose` | `-v`, `--verbose`, `--no-verbose` | Boolean, default false |
| `modules` | `--modules` | Module search directories. CLI directories replace project directories. The SDK module directory remains the final fallback |
| `assets` | `--add-asset`, `--clear-assets` | Files or directories extracted at startup, optionally followed by `>bundle/path` |
| `lazyAssets` | `--add-lazy-asset`, `--clear-lazy-assets` | Files or directories kept in PE resources and read/extracted on demand via `import featherpack;` |
| `extractAssets` | `--extract-assets`, `--no-extract-assets` | Boolean, default true. When false, all `assets` are stored as lazy assets |
| `binaries` | `--add-binary`, `--clear-binaries` | Extra DLLs |
| `extraModules` | `--add-module`, `--clear-extra-modules` | Extra native module names |

Use `source>destination` to redirect a file or directory to a path inside the bundle. A plain source keeps its filename or directory name. The `=` character is literal. Quote the entire mapping on the command line so that the shell does not redirect stdout.

The last four fields accept a string or a list of strings. Additions on the command line are collected first, then project entries. For assets the first file per destination wins, so a CLI file can override one member of a project directory. Each clear flag skips the corresponding project list while retaining CLI additions. Asset destinations are relative to the extraction directory and may not contain parent traversal.

After building, run `python -B tests/projects.py` on Windows to verify paths, flags, asset precedence and invalid manifests.

## Usage

```powershell
.\featherpack.cmd path\to\main.fe -o app.exe -v
.\out\featherpack.exe path\to\main.fe -o app.exe --gui --icon app.ico
```

Options:
- `-o, --output <path>`: Output `.exe` path
- `--modules <dir>`: Custom Feather `modules/` directory
- `--icon <file.ico>`: Embed all resolutions of a Windows ICO as the executable icon (console or GUI). This does not set a window icon at runtime.
- `--stub <path>`: Custom stub executable
- `--gui`: Use Windows GUI subsystem stub (no console window)
- `--add-module <name>`: Include an extra native module by bare name
- `--add-binary <file>`: Include an extra DLL (and its local PE dependencies)
- `--add-asset "src>dest"`: Include a file or directory as bundled asset
- `-v, --verbose`: Print detailed bundle manifest

Windows icons are read at build time. The packer checks the ICO directory, image ranges and bitmap/PNG headers before replacing the output file. It writes the image data and the icon group in the same PE update as the bundle. There is no need to distribute the ICO beside the executable.

GUI applications keep redirected output streams. When launched without a console, absent stdout and stderr streams go to NUL so logging can still succeed. To verify the built CLI on Windows, run `python tests/icons.py` after `.\build-self.ps1`.
