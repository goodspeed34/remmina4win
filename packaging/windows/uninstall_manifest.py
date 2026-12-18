#!/usr/bin/env python3
import sys
from pathlib import Path


def installer_path(root, path):
    relative = str(path.relative_to(root)).replace("/", "\\")
    return "$INSTDIR\\" + relative.replace("$", "$$")


def write_manifest(root, output):
    files = sorted(path for path in root.rglob("*") if path.is_file())
    directories = sorted((path for path in root.rglob("*") if path.is_dir()),
                         key=lambda path: len(path.parts), reverse=True)
    with output.open("w", encoding="utf-8-sig", newline="\n") as manifest:
        for path in files:
            target = installer_path(root, path)
            manifest.write(f'  IfFileExists "{target}" 0 +2\n')
            manifest.write(f'  Delete "{target}"\n')
        manifest.write('  IfErrors uninstall_failed\n')
        for path in directories:
            manifest.write(f'  RMDir "{installer_path(root, path)}"\n')


if __name__ == "__main__":
    write_manifest(Path(sys.argv[1]).resolve(), Path(sys.argv[2]))
