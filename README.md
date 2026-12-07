# FeatherPack

Single-file executable bundler for [ProjectFeather](file:///C:/Users/JackMyth/Documents/ProjectFeather), written in **Feather** with a lightweight C++ native host module (`packhost.felib.dll`) and runtime stubs (`featherpack-stub.exe` / `featherpack-stub-gui.exe`).

## Architecture

- **PE Resource Embedding (`RT_RCDATA` / `FEATHER_BUNDLE`)**: Instead of appending raw bytes after the PE image, FeatherPack writes the `FPK1` bundle into the executable's standard Windows PE resource section via `BeginUpdateResourceW` / `UpdateResourceW`. At runtime the stub reads it zero-copy with `FindResourceW` + `LockResource`.
- **Zero-Disk Pure Script Execution**: Entry and dependent script modules are compiled to `.fbc` bytecode and deserialized directly from memory (`DeserializeProgram`). Pure-script bundles never touch the disk or create temporary folders.
- **Content-Addressed Cache for Native Modules & Assets**: If the bundle contains `.felib.dll` modules, shared DLL dependencies (auto-discovered via PE import table scanning, e.g. `SDL3_shared.dll`), or assets, the stub extracts them once into `%LOCALAPPDATA%\FeatherPack\cache\<hash>\` and sets `FEATHER_BUNDLE_DIR`. Subsequent launches skip extraction.
- **Feather-Written CLI**: Argument parsing (`scripts/args.fe`), bundling orchestration (`scripts/bundler.fe`), and entry point (`scripts/main.fe`) are written in Feather itself.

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

## Usage

```powershell
.\featherpack.cmd path\to\main.fe -o app.exe -v
```

Options:
- `-o, --output <path>`: Output `.exe` path
- `--modules <dir>`: Custom Feather `modules/` directory
- `--stub <path>`: Custom stub executable
- `--gui`: Use Windows GUI subsystem stub (no console window)
- `--add-module <name>`: Include an extra native module by bare name
- `--add-binary <file>`: Include an extra DLL (and its local PE dependencies)
- `--add-asset <src[=dest]>`: Include a file or directory as bundled asset
- `-v, --verbose`: Print detailed bundle manifest
