"""Keep superseded generated files out of subsequent fixture sweeps."""

from pathlib import Path
import shutil
import tempfile


def retire_fixtures(directory: Path, stale: list[Path]) -> None:
    """Move obsolete root outputs to a new recovery directory, preserving prior runs."""
    if not stale:
        return
    archive = directory.parents[1] / 'debug-tmp' / 'retired-fixtures'
    archive.mkdir(parents=True, exist_ok=True)
    destination = Path(tempfile.mkdtemp(dir=archive, prefix='run-'))
    for path in stale:
        shutil.move(path, destination / path.name)
    print(f'Moved {len(stale)} obsolete fixture files to {destination}')
