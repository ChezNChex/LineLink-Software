#!/usr/bin/env bash
# Works around an ESP-IDF VS Code extension (v2.3.0) bug where building in
# VS Code fails with "xtensa-esp32s3-elf-gcc was not found" (or ninja/cmake)
# even though `idf.py build` works in a terminal. See SETUP.md.
#
# The extension reads environment variables by running the EIM activation
# script with `-e`, but stops listening as soon as the script exits, so the
# output is sometimes lost. This adds a short pause before that exit.
#
# Usage: tools/fix-eim-activation.sh [path/to/activate_idf_<version>.sh ...]
# With no arguments, patches every activate_idf_*.sh in $IDF_TOOLS_PATH
# (default ~/.espressif/tools). Safe to run more than once. Keeps a .bak copy.

set -euo pipefail

MARKER="# let output reach VS Code before exit (ESP-IDF ext race)"

if [ "$#" -gt 0 ]; then
    scripts=("$@")
else
    tools_dir="${IDF_TOOLS_PATH:-$HOME/.espressif/tools}"
    shopt -s nullglob
    scripts=("$tools_dir"/activate_idf_*.sh)
    if [ "${#scripts[@]}" -eq 0 ]; then
        echo "No activate_idf_*.sh found in $tools_dir" >&2
        exit 1
    fi
fi

for script in "${scripts[@]}"; do
    if grep -q "ESP-IDF ext.*race" "$script"; then
        echo "Already patched: $script"
        continue
    fi

    # Insert the pause after print_env_variables inside the `-e` branch only.
    tmp="$(mktemp)"
    awk -v marker="$MARKER" '
        /^if \[ "\$1" = "-e" \]; then/ { in_e = 1 }
        { print }
        in_e && /^[[:space:]]*print_env_variables[[:space:]]*$/ {
            print "    sleep 0.3  " marker
            in_e = 0; patched = 1
        }
        END { if (!patched) exit 2 }
    ' "$script" > "$tmp" || {
        rm -f "$tmp"
        echo "Could not find the -e branch in $script; not changed." >&2
        echo "The EIM script format may have changed - patch it by hand (see SETUP.md)." >&2
        exit 1
    }

    cp -p "$script" "$script.bak"
    cat "$tmp" > "$script"   # keeps the original file's permissions
    rm -f "$tmp"
    echo "Patched: $script (backup: $script.bak)"
done

echo "Now run 'Developer: Reload Window' in VS Code."
