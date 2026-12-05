"""Generate the Lemon parser and compile its translation unit as C++."""

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def main() -> None:
    lemon, template, grammar, destination = map(Path, sys.argv[1:])
    destination.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination) as temporary:
        source = Path(temporary) / grammar.name
        shutil.copyfile(grammar, source)
        subprocess.run([lemon, f"-T{template}", source], check=True)
        source.with_suffix(".c").replace(destination / source.with_suffix(".cpp").name)
        source.with_suffix(".h").replace(destination / source.with_suffix(".h").name)


if __name__ == "__main__":
    main()
