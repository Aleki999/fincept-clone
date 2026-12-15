"""Where Quant Studio keeps the user's work.

``<root>`` is ``$QUANT_STUDIO_HOME`` if set, else ``$FINCEPT_DATA_DIR/quant_studio``
(the terminal sets FINCEPT_DATA_DIR for every Python child), else
``~/.fincept/quant_studio``.

    <root>/strategies/   *.py strategy files
    <root>/indicators/   *.py custom indicators (loaded into the registry)
    <root>/data/         local data library (CSV / Parquet bars)
    <root>/runs/         saved backtest results (JSON)
"""

from __future__ import annotations

import os
import shutil
from pathlib import Path

TEMPLATES = Path(__file__).resolve().parent / "templates"


def root() -> Path:
    env = os.environ.get("QUANT_STUDIO_HOME")
    if env:
        base = Path(env)
    elif os.environ.get("FINCEPT_DATA_DIR"):
        base = Path(os.environ["FINCEPT_DATA_DIR"]) / "quant_studio"
    else:
        base = Path.home() / ".fincept" / "quant_studio"
    base.mkdir(parents=True, exist_ok=True)
    return base


def _sub(name: str) -> Path:
    p = root() / name
    p.mkdir(parents=True, exist_ok=True)
    return p


def strategies_dir() -> Path:
    return _sub("strategies")


def indicators_dir() -> Path:
    return _sub("indicators")


def data_dir() -> Path:
    return _sub("data")


def runs_dir() -> Path:
    return _sub("runs")


def ensure_workspace() -> Path:
    """Create the workspace and seed it with the templates on first use."""
    r = root()
    for kind in ("strategies", "indicators"):
        dest = _sub(kind)
        if any(dest.glob("*.py")):
            continue
        for src in sorted((TEMPLATES / kind).glob("*.py")):
            shutil.copy2(src, dest / src.name)
    return r
