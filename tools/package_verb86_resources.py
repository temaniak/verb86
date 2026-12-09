"""Install only the prepared runtime assets in a locally built VST3 bundle."""
from pathlib import Path
import os
import shutil
import sys


def package(source, destination):
    destination.mkdir(parents=True, exist_ok=True)
    for name in ("prepared-paths.txt", "experimental-proms.bin", "doppler-experimental-proms.bin",
                 "mastering-experimental-proms.bin"):
        shutil.copyfile(source / name, destination / name)
    # Packages made on Windows can use ordinary files without symlink privileges.
    prepared = destination / "prepared"
    if prepared.exists():
        shutil.rmtree(prepared)
    shutil.copytree(source / "prepared", prepared, symlinks=(os.name != "nt"))


if __name__ == "__main__":
    package(Path(sys.argv[1]), Path(sys.argv[2]))
