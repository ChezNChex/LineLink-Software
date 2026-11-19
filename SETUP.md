# Development setup

How to get LineLink building on a new machine, and fixes for problems we've hit.

## Toolchain

| Tool | Version we use | Notes |
|---|---|---|
| ESP-IDF | v6.1-rc1 | Installed with EIM (ESP-IDF Installation Manager) |
| ESP-IDF VS Code extension | 2.3.0 | `espressif.esp-idf-extension` |
| Target | ESP32-S3 (Walter board) | `IDF_TARGET=esp32s3` |

### System packages

EIM does not install CMake, so install it from the system package manager.
Ninja comes with EIM, but a system copy also helps around the VS Code issue below.

- **Fedora:** `sudo dnf install cmake ninja-build`
- **macOS (Homebrew):** `brew install cmake ninja`

## Building

**In VS Code:** use the ESP-IDF extension's Build button. In the Command Palette,
**ESP-IDF: Select Current ESP-IDF Version** should show the EIM install.

**In a terminal:** load the EIM environment first (not `export.sh`, which doesn't
work with EIM installs), then build:

```sh
source ~/.espressif/tools/activate_idf_v6.1-rc1.sh
idf.py build
```

## Machine-specific settings

`.vscode/settings.json` contains paths that differ per computer (`idf.port`,
`idf.currentSetup`, `clangd.path`, `clangd.arguments`). The extension also
rewrites `idf.currentSetup` on startup. Don't stage those lines when committing.

## Known issues

### VS Code build fails with "xtensa-esp32s3-elf-gcc was not found"

**Symptom:** building from VS Code fails with
`xtensa-esp32s3-elf-gcc was not found. Please install xtensa-esp32s3-elf-gcc and ensure it's in your PATH.`
(or the same message for `ninja` or `cmake`), but `idf.py build` works in a terminal.
Re-selecting the ESP-IDF version doesn't help.

**Check that it's this issue:** the extension's log
(`~/.vscode/extensions/espressif.esp-idf-extension-<version>/esp_idf_vsc_ext.log`)
shows `The "path" argument must be of type string. Received undefined` with
category `loadSettings getEnvVariablesFromActivationScript`.

**Cause:** a timing bug in extension v2.3.0. On startup it runs
`activate_idf_<version>.sh -e` to read the ESP-IDF environment, but it stops
reading when the script exits, so the output is sometimes lost. The extension
then builds with an environment that has no toolchain folders.

**Fix:** only needed if you see this error. Add a short pause before the script exits:

```sh
tools/fix-eim-activation.sh
```

Then run **Developer: Reload Window** in VS Code. The script finds the activation
script in `~/.espressif/tools`, adds one `sleep 0.3` line, keeps a `.bak` copy,
and does nothing if the fix is already applied.

To do it by hand: in `~/.espressif/tools/activate_idf_<version>.sh`, find the
`if [ "$1" = "-e" ]; then` block and add `sleep 0.3` between
`print_env_variables` and `exit 0`.

**Re-apply after** reinstalling or updating ESP-IDF with EIM, which regenerates
the activation script. Newer extension versions may fix the bug; check before
patching.

### "cmake was not found" / "ninja was not found"

Install the [system packages](#system-packages). If cmake and ninja are installed
and the error remains, it's the issue above.

### Build fails with `-Werror` errors in `PDLS_*` or `Pervasive_Wide_Large`

The Pervasive Display libraries were written for Arduino and trigger warnings
that ESP-IDF treats as errors. This is already handled in the repo: each library's
`CMakeLists.txt` sets `-Wno-error`, and the top-level `CMakeLists.txt` sets
`-Wno-error=cpp` for the libraries' `#warning` lines. If you replace a library
with a newer version, keep its `CMakeLists.txt`, and re-apply the one-word
patch in `PDLS_Basic/src/Screen_EPD.h` (`final` removed from `class Screen_EPD`;
see `components/display/README.md`).

### PSRAM

`sdkconfig.defaults` enables the ESP32-S3's 2 MB PSRAM (`CONFIG_SPIRAM=y`,
quad, 80 MHz, `CONFIG_SPIRAM_USE_MALLOC=y`). The display's 184 KB of frame
buffers live there. Don't disable it. `sdkconfig` itself is not in git; if
yours was generated before this file existed, delete it (or run
`idf.py fullclean`) and rebuild so the defaults are applied.
