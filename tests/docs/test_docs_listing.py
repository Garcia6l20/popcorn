import subprocess
from pathlib import Path

from docs_listing import listed


def _git(directory: Path, *args: str) -> None:
    subprocess.run(["git", *args], cwd=directory, check=True, capture_output=True)


def test_a_directory_outside_a_repository_lists_the_plain_glob(tmp_path: Path) -> None:
    (tmp_path / "a.md").write_text("a")
    (tmp_path / "b.txt").write_text("b")
    (tmp_path / "sub.md").mkdir()
    assert listed(tmp_path, "*.md") == [tmp_path / "a.md"]


def test_an_ignored_file_is_left_out_and_an_untracked_one_is_kept(tmp_path: Path) -> None:
    _git(tmp_path, "init", "-q")
    (tmp_path / ".gitignore").write_text("scratch.md\n")
    for name in ("page.md", "new.md", "scratch.md"):
        (tmp_path / name).write_text(name)
    _git(tmp_path, "add", "page.md")
    assert listed(tmp_path, "*.md") == [tmp_path / "new.md", tmp_path / "page.md"]


def test_a_tracked_file_deleted_from_the_work_tree_is_left_out(tmp_path: Path) -> None:
    _git(tmp_path, "init", "-q")
    for name in ("kept.md", "gone.md"):
        (tmp_path / name).write_text(name)
    _git(tmp_path, "add", "kept.md", "gone.md")
    (tmp_path / "gone.md").unlink()
    assert listed(tmp_path, "*.md") == [tmp_path / "kept.md"]


def test_a_file_in_a_subdirectory_is_not_listed(tmp_path: Path) -> None:
    _git(tmp_path, "init", "-q")
    (tmp_path / "sub").mkdir()
    (tmp_path / "sub" / "deep.md").write_text("x")
    (tmp_path / "top.md").write_text("x")
    assert listed(tmp_path, "*.md") == [tmp_path / "top.md"]
