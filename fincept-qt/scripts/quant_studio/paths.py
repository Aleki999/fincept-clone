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


def forward_dir() -> Path:
    """Forward (paper) tests: one JSON record per locked strategy + instrument."""
    return _sub("forward")


# Templates that shipped before seeding was tracked: a workspace made then already had the
# chance to receive them, so a missing one was deleted on purpose and is not copied back.
_FIRST_TEMPLATES = {
    "strategies": {"bollinger_reversion.py", "custom_indicator_demo.py", "donchian_breakout.py",
                   "rsi_reversion.py", "sma_cross.py"},
    "indicators": {"squeeze.py", "vol_adjusted_momentum.py"},
}


def ensure_workspace() -> Path:
    """Create the workspace and copy each template into it once.

    ``.templates_seeded`` in each folder lists the templates already offered, so
    new templates arrive with updates while one the user deleted stays deleted.
    """
    r = root()
    for kind in ("strategies", "indicators"):
        dest = _sub(kind)
        marker = dest / ".templates_seeded"
        if marker.is_file():
            seen = set(marker.read_text().split())
        elif any(dest.glob("*.py")):
            seen = set(_FIRST_TEMPLATES[kind])          # workspace from before tracking
        else:
            seen = set()
        new = []
        for src in sorted((TEMPLATES / kind).glob("*.py")):
            if src.name in seen:
                continue
            if not (dest / src.name).exists():
                shutil.copy2(src, dest / src.name)
            new.append(src.name)
        if new or not marker.is_file():
            marker.write_text("\n".join(sorted(seen | set(new))) + "\n")
    return r
