"""Collect ordered event-sound requests from NSR and the headless Ruffle trace."""

from pathlib import Path
import re


_REFERENCE_CUE = re.compile(
    rb"\[ruffle\.audio\] action=(start|stop) asset=(\d+) .*?syncNoMultiple=([01])"
)


class SoundCues:
    """Capture StartSound and button requests between worker checkpoints."""

    def __init__(self, reference_log: Path | None = None):
        self.reference_log = reference_log
        self.offset = 0
        self.pending: list[str] = []

    def observe(self, reply: dict) -> None:
        """Collect an NSR event reply, excluding stream and global controls."""
        if (reply.get("type") == "sound" and not reply.get("stream")
                and reply.get("action") in {"start", "stop"}):
            self.pending.append(
                f"{reply['action']} asset={reply['asset']} syncNoMultiple={int(reply['syncNoMultiple'])}"
            )

    def take(self) -> list[str]:
        """Return requests through a completed worker barrier, then start a new window."""
        if self.reference_log is not None:
            with self.reference_log.open("rb") as log:
                log.seek(self.offset)
                for line in log:
                    if match := _REFERENCE_CUE.search(line):
                        action, asset, sync = (field.decode("ascii") for field in match.groups())
                        self.pending.append(f"{action} asset={asset} syncNoMultiple={sync}")
                self.offset = log.tell()
        cues, self.pending = self.pending, []
        return cues
