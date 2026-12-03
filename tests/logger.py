"""Python port of NativeSwfRunner's scoped C++ logger."""

from dataclasses import dataclass
from datetime import datetime
from enum import IntEnum
from pathlib import Path
from threading import RLock
from typing import Callable, Optional, TextIO


class LogLevel(IntEnum):
    Debug = 0
    Info = 1
    Warn = 2
    Error = 3
    Fatal = 4
    None_ = 5


@dataclass(frozen=True)
class LogRecord:
    level: LogLevel
    scope: str
    message: str


def logLevelName(level):
    try:
        return LogLevel(level).name.replace("None_", "NONE").upper()
    except ValueError:
        return "UNKNOWN"


class _State:
    def __init__(self):
        self.lock = RLock()
        self.minimum = LogLevel.Info
        self.sink: Optional[Callable[[LogRecord], None]] = None
        self.file: Optional[TextIO] = None


class Logger:
    """A lightweight port of nsr::Logger with shared global state."""

    _global_state = _State()

    def __init__(self, state=None, scope=""):
        self._state = state if state is not None else self._global_state
        self.scope = scope

    @classmethod
    def global_logger(cls):
        return cls(cls._global_state)

    @classmethod
    def global_(cls):
        """Python-friendly spelling corresponding to ``Logger::global()``."""
        return cls.global_logger()

    def scoped(self, child):
        child = str(child)
        if not self.scope:
            combined = child
        elif child:
            combined = f"{self.scope}.{child}"
        else:
            combined = self.scope
        return Logger(self._state, combined)

    def setMinimum(self, level):
        level = LogLevel(level)
        with self._state.lock:
            self._state.minimum = level

    def setSink(self, sink):
        if sink is not None and not callable(sink):
            raise TypeError("logger sink must be callable or None")
        with self._state.lock:
            self._state.sink = sink

    def setFile(self, path):
        with self._state.lock:
            self._close_locked()
            try:
                self._state.file = Path(path).open("a", encoding="utf-8")
                return True
            except OSError:
                self._state.file = None
                return False

    def _close_locked(self):
        if self._state.file is not None:
            self._state.file.close()
            self._state.file = None

    def closeFile(self):
        with self._state.lock:
            self._close_locked()

    def log(self, level, message):
        level = LogLevel(level)
        message = str(message)
        with self._state.lock:
            minimum = self._state.minimum
            if level != LogLevel.Fatal and (
                minimum == LogLevel.None_ or level < minimum
            ):
                return
            sink = self._state.sink
            file = self._state.file
            if file is not None:
                stamp = datetime.now().astimezone().strftime("%Y-%m-%d %H:%M:%S")
                scope = f" [{self.scope}]" if self.scope else ""
                file.write(f"{stamp} [{logLevelName(level)}]{scope} {message}\n")
                file.flush()
        if sink is not None:
            sink(LogRecord(level, self.scope, message))

    def info(self, message):
        self.log(LogLevel.Info, message)

    def warn(self, message):
        self.log(LogLevel.Warn, message)

    def debug(self, message):
        self.log(LogLevel.Debug, message)

    def error(self, message):
        self.log(LogLevel.Error, message)

    def fatal(self, message):
        message = str(message)
        self.log(LogLevel.Fatal, message)
        raise RuntimeError(message)


def global_logger():
    return Logger.global_logger()
