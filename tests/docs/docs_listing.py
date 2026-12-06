import shutil
import subprocess
from pathlib import Path


def listed(directory: Path, pattern: str) -> list[Path]:
    """@return the files of @p directory matching @p pattern that git does not ignore.

    A tracked file missing from the work tree is left out. Without git or outside a repository the
    plain glob answers.
    """
    plain = sorted(path for path in directory.glob(pattern) if path.is_file())
    if shutil.which("git") is None:
        return plain
    try:
        out = subprocess.run(
            ["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--", pattern],
            cwd=directory,
            capture_output=True,
            text=True,
            check=True,
        ).stdout
    except subprocess.CalledProcessError:
        return plain
    found = (directory / name for name in out.split("\0") if name and "/" not in name)
    return sorted(path for path in found if path.is_file())
