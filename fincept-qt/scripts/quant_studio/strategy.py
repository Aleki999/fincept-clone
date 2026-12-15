"""The strategy API.

A strategy is a Python class; the same file runs in a backtest and live (paper)::

    from quant_studio import Strategy, ta

    class SmaCross(Strategy):
        params = {"fast": 10, "slow": 30}

        def init(self):
            self.fast = self.I(ta.sma, self.data.close, self.p.fast)
            self.slow = self.I(ta.sma, self.data.close, self.p.slow)

        def next(self):
            if self.crossed_above(self.fast, self.slow):
                self.buy()
            elif self.crossed_below(self.fast, self.slow):
                self.exit()

``init`` runs once on the full history (live: again after every new bar) and
declares indicators with ``self.I``. ``next`` runs after each bar closes. Inside
``next`` series are *lines*: ``line[0]`` is the current bar, ``line[1]`` the
bar before, and nothing after the current bar can be read. Orders placed in
``next`` fill at the next bar's open.

Keep state that must survive between bars in ``self.state`` (a dict); live
runs re-create indicators every bar, but ``self.state`` is never reset.
"""

from __future__ import annotations

import math
import types
from typing import Any, Callable, Dict, List, Optional

import numpy as np
import pandas as pd

from quant_studio import indicators as _ind


class LookaheadError(IndexError):
    pass


class Line:
    """A series viewed from the current bar. ``line[0]`` now, ``line[k]`` k bars ago."""

    __slots__ = ("_v", "_owner", "name")

    def __init__(self, values: np.ndarray, owner: "Strategy", name: str = ""):
        self._v = values
        self._owner = owner
        self.name = name

    def __getitem__(self, ago: int) -> float:
        if isinstance(ago, slice):
            raise TypeError("use line.last(n) for a window of values")
        if ago < 0:
            raise LookaheadError("negative index would read a future bar")
        j = self._owner.i - ago
        if j < 0:
            return float("nan")
        return float(self._v[j])

    def last(self, n: int) -> np.ndarray:
        """The last ``n`` values up to and including the current bar (oldest first)."""
        i = self._owner.i
        return self._v[max(0, i - n + 1): i + 1].copy()

    @property
    def values(self) -> np.ndarray:
        """Every value up to and including the current bar."""
        return self._v[: self._owner.i + 1].copy()

    def ready(self) -> bool:
        return not math.isnan(self[0])

    # current-value conveniences so ``self.close > self.sma`` reads naturally
    def __float__(self) -> float:
        return self[0]

    def _cv(self, other):
        return float(other[0]) if isinstance(other, Line) else float(other)

    def __gt__(self, o): return bool(self[0] > self._cv(o))
    def __ge__(self, o): return bool(self[0] >= self._cv(o))
    def __lt__(self, o): return bool(self[0] < self._cv(o))
    def __le__(self, o): return bool(self[0] <= self._cv(o))
    def __add__(self, o): return self[0] + self._cv(o)
    def __radd__(self, o): return self._cv(o) + self[0]
    def __sub__(self, o): return self[0] - self._cv(o)
    def __rsub__(self, o): return self._cv(o) - self[0]
    def __mul__(self, o): return self[0] * self._cv(o)
    def __rmul__(self, o): return self._cv(o) * self[0]
    def __truediv__(self, o): return self[0] / self._cv(o)
    def __rtruediv__(self, o): return self._cv(o) / self[0]

    def __repr__(self) -> str:
        return f"Line({self.name}={self[0]:.6g})"


class MultiLine:
    """Several lines from one indicator (``macd.signal``, ``bb.upper``...)."""

    def __init__(self, lines: Dict[str, Line]):
        self._lines = lines
        for k, v in lines.items():
            setattr(self, k, v)

    def __getitem__(self, key: str) -> Line:
        return self._lines[key]

    def keys(self):
        return self._lines.keys()


class _TA(types.SimpleNamespace):
    """``ta.<name>`` resolves to any registered indicator, built-in or custom."""

    def __getattr__(self, name: str) -> Callable:
        try:
            return _ind.get(name).func
        except KeyError as exc:
            raise AttributeError(str(exc)) from None

    crossover = staticmethod(_ind.crossover)
    crossunder = staticmethod(_ind.crossunder)


ta = _TA()


class Position:
    __slots__ = ("qty", "avg_price", "entry_time", "entry_bar", "sl", "tp", "_broker")

    def __init__(self, broker=None):
        self._broker = broker
        self.qty = 0.0
        self.avg_price = 0.0
        self.entry_time = None
        self.entry_bar = -1
        self.sl: Optional[float] = None
        self.tp: Optional[float] = None

    @property
    def is_long(self) -> bool:
        return self.qty > 0

    @property
    def is_short(self) -> bool:
        return self.qty < 0

    @property
    def is_flat(self) -> bool:
        return self.qty == 0

    def __bool__(self) -> bool:
        return bool(self.qty != 0)

    def close(self, tag: str = "") -> None:
        """Flatten at the next open (same as ``Strategy.exit``)."""
        if self._broker is not None:
            from quant_studio.strategy import Order as _O
            self._broker.submit(_O(0, None, None, None, None, "close", tag, self._broker.strategy.i))

    def to_json(self) -> dict:
        return {"qty": self.qty, "avg_price": self.avg_price, "sl": self.sl, "tp": self.tp,
                "entry_time": str(self.entry_time) if self.entry_time is not None else None}


class Order:
    __slots__ = ("side", "qty", "pct", "sl", "tp", "kind", "tag", "placed_bar")

    def __init__(self, side: int, qty: Optional[float], pct: Optional[float], sl, tp,
                 kind: str, tag: str, placed_bar: int):
        self.side = side          # +1 buy, -1 sell, 0 close
        self.qty = qty
        self.pct = pct
        self.sl = sl
        self.tp = tp
        self.kind = kind          # "entry" | "close"
        self.tag = tag
        self.placed_bar = placed_bar


class Strategy:
    """Subclass and implement ``init`` and ``next``."""

    params: Dict[str, Any] = {}

    def __init__(self, data: pd.DataFrame, params: Optional[Dict[str, Any]] = None, broker=None):
        merged = dict(type(self).params)
        if params:
            unknown = set(params) - set(merged)
            if unknown:
                raise ValueError(f"unknown parameter(s) {sorted(unknown)}; declared: {sorted(merged)}")
            merged.update(params)
        self.p = types.SimpleNamespace(**merged)
        self.state: Dict[str, Any] = {}
        self._broker = broker
        self._plots: Dict[str, List[float]] = {}
        self._plot_overlay: Dict[str, bool] = {}
        self._logs: List[dict] = []
        self.i = 0
        self._set_data(data)

    # ── data & indicators ────────────────────────────────────────────────────
    def _set_data(self, data: pd.DataFrame) -> None:
        self.data = data
        self.index = data.index
        self._declared: List[tuple] = []
        cols = {c: data[c].to_numpy(dtype=float) for c in ("open", "high", "low", "close", "volume")}
        self.open = Line(cols["open"], self, "open")
        self.high = Line(cols["high"], self, "high")
        self.low = Line(cols["low"], self, "low")
        self.close = Line(cols["close"], self, "close")
        self.volume = Line(cols["volume"], self, "volume")

    def I(self, func, *args, name: Optional[str] = None, overlay: Optional[bool] = None, plot: bool = True, **kw):
        """Declare an indicator. ``func`` is a callable or a registered name."""
        if isinstance(func, str):
            spec = _ind.get(func)
            func_c, label = spec.func, name or spec.name
            if not args:
                args = tuple(self.data[c] for c in spec.inputs)
            default_overlay = spec.overlay
        else:
            func_c = func
            label = name or getattr(func, "__name__", "ind")
            spec = next((sp for sp in _ind.REGISTRY.values() if sp.func is func), None)
            default_overlay = spec.overlay if spec else False
        out = func_c(*args, **kw)
        n = len(self.data)
        is_overlay = default_overlay if overlay is None else overlay
        if isinstance(out, pd.DataFrame):
            lines = {}
            for col in out.columns:
                arr = _as_array(out[col], n)
                lines[str(col)] = Line(arr, self, f"{label}.{col}")
                if plot:
                    self._declared.append((f"{label}.{col}", arr, is_overlay))
            return MultiLine(lines)
        arr = _as_array(out, n)
        if plot:
            self._declared.append((label, arr, is_overlay))
        return Line(arr, self, label)

    # ── signals helpers ──────────────────────────────────────────────────────
    @staticmethod
    def _val(x, ago=0):
        return x[ago] if isinstance(x, Line) else float(x)

    def crossed_above(self, a, b) -> bool:
        return self._val(a, 1) <= self._val(b, 1) and self._val(a) > self._val(b)

    def crossed_below(self, a, b) -> bool:
        return self._val(a, 1) >= self._val(b, 1) and self._val(a) < self._val(b)

    # ── trading ──────────────────────────────────────────────────────────────
    @property
    def position(self) -> Position:
        return self._broker.position

    @property
    def equity(self) -> float:
        return self._broker.equity

    @property
    def cash(self) -> float:
        return self._broker.cash

    @property
    def time(self):
        return self.index[self.i]

    def buy(self, size: Optional[float] = None, pct: Optional[float] = None,
            sl: Optional[float] = None, tp: Optional[float] = None, tag: str = "") -> None:
        """Go long (closing any short first). ``size`` units or ``pct`` of equity (default: all)."""
        self._broker.submit(Order(+1, size, pct, sl, tp, "entry", tag, self.i))

    def sell(self, size: Optional[float] = None, pct: Optional[float] = None,
             sl: Optional[float] = None, tp: Optional[float] = None, tag: str = "") -> None:
        """Go short (closing any long first)."""
        self._broker.submit(Order(-1, size, pct, sl, tp, "entry", tag, self.i))

    def exit(self, tag: str = "") -> None:
        """Flatten the position at the next open. (``self.close`` is the close-price line.)"""
        self._broker.submit(Order(0, None, None, None, None, "close", tag, self.i))

    def set_stops(self, sl: Optional[float] = None, tp: Optional[float] = None) -> None:
        """Move the stop-loss / take-profit of the open position (takes effect next bar)."""
        pos = self._broker.position
        if sl is not None:
            pos.sl = float(sl)
        if tp is not None:
            pos.tp = float(tp)

    # ── output ───────────────────────────────────────────────────────────────
    def log(self, *msg: Any) -> None:
        self._logs.append({"ts": str(self.time), "msg": " ".join(str(m) for m in msg)})

    def plot(self, name: str, value: float, overlay: bool = False) -> None:
        series = self._plots.setdefault(name, [])
        n_before = len(series)
        series.extend([float("nan")] * (self.i - n_before))
        series.append(float(value) if value is not None else float("nan"))
        self._plot_overlay[name] = overlay

    # ── hooks ────────────────────────────────────────────────────────────────
    def init(self) -> None:  # pragma: no cover - meant to be overridden
        pass

    def next(self) -> None:  # pragma: no cover - meant to be overridden
        pass

    def on_fill(self, fill: dict) -> None:
        """Called after each fill (entries, exits, stops)."""

    def on_stop(self) -> None:
        """Called once after the last bar."""


def _as_array(x, n: int) -> np.ndarray:
    if isinstance(x, pd.Series):
        arr = x.to_numpy(dtype=float)
    else:
        arr = np.asarray(x, dtype=float)
    if arr.ndim != 1 or len(arr) != n:
        raise ValueError(f"indicator returned {arr.shape}, expected ({n},)")
    return arr
