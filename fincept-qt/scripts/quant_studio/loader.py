"""Turn strategy source code into a Strategy class."""

from __future__ import annotations

import inspect
import linecache
import types
from pathlib import Path
from typing import Optional, Type

from quant_studio import indicators, paths
from quant_studio.strategy import Strategy

_user_loaded = False
_user_errors: list = []


def ensure_user_indicators() -> list:
    """Load the workspace's custom indicators once per process; return load errors."""
    global _user_loaded, _user_errors
    if not _user_loaded:
        _user_errors = indicators.load_user_indicators(paths.indicators_dir())
        _user_loaded = True
    return _user_errors


class StrategyLoadError(Exception):
    pass


def load_strategy(code: str, class_name: Optional[str] = None, filename: str = "<strategy>") -> Type[Strategy]:
    ensure_user_indicators()
    # tracebacks should quote the code that ran (the editor's, possibly unsaved), not the file on disk
    linecache.cache[filename] = (len(code), None, code.splitlines(True), filename)
    mod = types.ModuleType("qs_strategy")
    mod.__file__ = filename
    try:
        compiled = compile(code, filename, "exec")
        exec(compiled, mod.__dict__)  # noqa: S102 - user's own strategy code, run locally
    except SyntaxError as exc:
        raise StrategyLoadError(f"SyntaxError line {exc.lineno}: {exc.msg}") from exc
    found = [v for v in mod.__dict__.values()
             if inspect.isclass(v) and issubclass(v, Strategy) and v is not Strategy
             and v.__module__ == mod.__name__]
    if class_name:
        for cls in found:
            if cls.__name__ == class_name:
                return cls
        raise StrategyLoadError(f"class '{class_name}' not found; strategies in file: {[c.__name__ for c in found]}")
    if not found:
        raise StrategyLoadError("no Strategy subclass found: define `class MyStrategy(Strategy):`")
    return found[-1]


def load_strategy_file(path: str, class_name: Optional[str] = None) -> Type[Strategy]:
    p = Path(path).expanduser()
    return load_strategy(p.read_text(encoding="utf-8"), class_name, str(p))
