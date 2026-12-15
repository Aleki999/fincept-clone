"""Indicator library for Quant Studio.

Every indicator is a plain function that takes pandas Series / DataFrame input
and returns a Series (single line) or a DataFrame (several lines, e.g. MACD).
Values before an indicator has enough history are NaN, never back-filled, so a
strategy can never read a value that depended on future bars.

Built-ins are registered with ``@indicator``. User indicators are ordinary
Python files in the workspace ``indicators/`` folder that use the same
decorator; ``load_user_indicators`` imports them into the registry so a
strategy can call them exactly like a built-in::

    from quant_studio import indicator

    @indicator("hl_mid", overlay=True, inputs=("high", "low"))
    def hl_mid(high, low, length=20):
        return (high.rolling(length).max() + low.rolling(length).min()) / 2
"""

from __future__ import annotations

import importlib.util
import inspect
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable, Dict, List, Optional, Sequence

import numpy as np
import pandas as pd

__all__ = [
    "indicator", "IndicatorSpec", "REGISTRY", "get", "compute", "describe_all",
    "load_user_indicators", "crossover", "crossunder",
]


@dataclass
class IndicatorSpec:
    name: str
    func: Callable
    overlay: bool                 # True: drawn on the price pane; False: own pane
    inputs: Sequence[str]         # OHLCV columns passed positionally
    params: Dict[str, object]     # keyword parameters with defaults
    doc: str = ""
    source: str = "builtin"       # "builtin" or the user file it came from
    outputs: List[str] = field(default_factory=list)

    def to_json(self) -> dict:
        return {
            "name": self.name, "overlay": self.overlay, "inputs": list(self.inputs),
            "params": {k: _json_default(v) for k, v in self.params.items()},
            "doc": self.doc, "source": self.source, "outputs": self.outputs,
        }


def _json_default(v):
    if isinstance(v, (int, float, str, bool)) or v is None:
        return v
    return repr(v)


REGISTRY: Dict[str, IndicatorSpec] = {}


def indicator(name: Optional[str] = None, *, overlay: bool = False,
              inputs: Sequence[str] = ("close",), outputs: Sequence[str] = ()):
    """Register a function as an indicator.

    ``inputs`` names the OHLCV columns the function takes as its leading
    positional arguments; the remaining keyword arguments are its parameters.
    """

    def wrap(func: Callable) -> Callable:
        key = (name or func.__name__).lower()
        sig = inspect.signature(func)
        params = {
            p.name: p.default for p in list(sig.parameters.values())[len(inputs):]
            if p.default is not inspect.Parameter.empty
        }
        mod = getattr(func, "__module__", "") or ""
        source = "builtin" if mod.startswith("quant_studio") else mod
        REGISTRY[key] = IndicatorSpec(
            name=key, func=func, overlay=overlay, inputs=tuple(inputs), params=params,
            doc=(inspect.getdoc(func) or "").split("\n")[0], source=source,
            outputs=list(outputs),
        )
        return func

    return wrap


def get(name: str) -> IndicatorSpec:
    key = name.lower()
    if key not in REGISTRY:
        raise KeyError(f"unknown indicator '{name}' (known: {', '.join(sorted(REGISTRY))})")
    return REGISTRY[key]


def compute(name: str, bars: pd.DataFrame, **params):
    """Run a registered indicator over an OHLCV frame."""
    spec = get(name)
    missing = [c for c in spec.inputs if c not in bars.columns]
    if missing:
        raise ValueError(f"indicator '{name}' needs columns {missing}")
    args = [bars[c].astype(float) for c in spec.inputs]
    unknown = set(params) - set(spec.params)
    if unknown:
        raise ValueError(f"indicator '{name}' has no parameter(s) {sorted(unknown)}")
    return spec.func(*args, **params)


def describe_all() -> List[dict]:
    return [REGISTRY[k].to_json() for k in sorted(REGISTRY)]


def load_user_indicators(folder: Path) -> List[str]:
    """Import every ``*.py`` file in ``folder``; return the errors as strings.

    A broken file never stops the others from loading: its error is returned
    and the indicators it registered before failing are dropped.
    """
    errors: List[str] = []
    folder = Path(folder)
    if not folder.is_dir():
        return errors
    for path in sorted(folder.glob("*.py")):
        before = set(REGISTRY)
        try:
            spec = importlib.util.spec_from_file_location(f"qs_user_ind_{path.stem}", path)
            mod = importlib.util.module_from_spec(spec)
            assert spec.loader is not None
            spec.loader.exec_module(mod)
            for key in set(REGISTRY) - before:
                REGISTRY[key].source = path.name
        except Exception as exc:  # noqa: BLE001 - report any user error
            for key in set(REGISTRY) - before:
                REGISTRY.pop(key, None)
            errors.append(f"{path.name}: {type(exc).__name__}: {exc}")
    return errors


# ── helpers ──────────────────────────────────────────────────────────────────

def _s(x) -> pd.Series:
    return x if isinstance(x, pd.Series) else pd.Series(x, dtype=float)


def crossover(a, b) -> pd.Series:
    """True on the bar where ``a`` moves from at/below ``b`` to above it."""
    a = _s(a)
    b = b if isinstance(b, pd.Series) else pd.Series(b, index=a.index, dtype=float)
    return (a > b) & (a.shift(1) <= b.shift(1))


def crossunder(a, b) -> pd.Series:
    """True on the bar where ``a`` moves from at/above ``b`` to below it."""
    a = _s(a)
    b = b if isinstance(b, pd.Series) else pd.Series(b, index=a.index, dtype=float)
    return (a < b) & (a.shift(1) >= b.shift(1))


def _wilder(x: pd.Series, length: int) -> pd.Series:
    return x.ewm(alpha=1.0 / length, adjust=False, min_periods=length).mean()


# ── trend ────────────────────────────────────────────────────────────────────

@indicator("sma", overlay=True)
def sma(close, length=20):
    """Simple moving average."""
    return close.rolling(length, min_periods=length).mean()


@indicator("ema", overlay=True)
def ema(close, length=20):
    """Exponential moving average."""
    return close.ewm(span=length, adjust=False, min_periods=length).mean()


@indicator("wma", overlay=True)
def wma(close, length=20):
    """Linearly weighted moving average."""
    w = np.arange(1, length + 1, dtype=float)
    return close.rolling(length).apply(lambda x: float(np.dot(x, w) / w.sum()), raw=True)


@indicator("hma", overlay=True)
def hma(close, length=20):
    """Hull moving average."""
    half = wma(close, max(1, length // 2))
    full = wma(close, length)
    return wma(2 * half - full, max(1, int(math.sqrt(length))))


@indicator("vwap", overlay=True, inputs=("high", "low", "close", "volume"))
def vwap(high, low, close, volume, length=20):
    """Rolling volume-weighted average price over ``length`` bars."""
    tp = (high + low + close) / 3
    return (tp * volume).rolling(length).sum() / volume.rolling(length).sum()


@indicator("bbands", overlay=True, outputs=("upper", "mid", "lower"))
def bbands(close, length=20, mult=2.0):
    """Bollinger Bands: SMA +/- ``mult`` standard deviations."""
    mid = close.rolling(length, min_periods=length).mean()
    sd = close.rolling(length, min_periods=length).std(ddof=0)
    return pd.DataFrame({"upper": mid + mult * sd, "mid": mid, "lower": mid - mult * sd})


@indicator("donchian", overlay=True, inputs=("high", "low"), outputs=("upper", "mid", "lower"))
def donchian(high, low, length=20):
    """Donchian channel: highest high / lowest low of the last ``length`` bars."""
    up = high.rolling(length, min_periods=length).max()
    lo = low.rolling(length, min_periods=length).min()
    return pd.DataFrame({"upper": up, "mid": (up + lo) / 2, "lower": lo})


@indicator("keltner", overlay=True, inputs=("high", "low", "close"), outputs=("upper", "mid", "lower"))
def keltner(high, low, close, length=20, mult=2.0):
    """Keltner channel: EMA +/- ``mult`` x ATR."""
    mid = ema(close, length)
    rng = atr(high, low, close, length)
    return pd.DataFrame({"upper": mid + mult * rng, "mid": mid, "lower": mid - mult * rng})


@indicator("supertrend", overlay=True, inputs=("high", "low", "close"), outputs=("line", "direction"))
def supertrend(high, low, close, length=10, mult=3.0):
    """Supertrend line and direction (+1 up, -1 down)."""
    rng = atr(high, low, close, length).to_numpy()
    hl2 = ((high + low) / 2).to_numpy()
    c = close.to_numpy()
    n = len(c)
    line = np.full(n, np.nan)
    direction = np.full(n, np.nan)
    up_band = hl2 - mult * rng
    dn_band = hl2 + mult * rng
    for i in range(n):
        if np.isnan(rng[i]):
            continue
        if i == 0 or np.isnan(line[i - 1]):
            direction[i] = 1.0
            line[i] = up_band[i]
            continue
        prev_dir = direction[i - 1]
        if prev_dir > 0:
            band = max(up_band[i], line[i - 1])
            if c[i] < band:
                direction[i], line[i] = -1.0, dn_band[i]
            else:
                direction[i], line[i] = 1.0, band
        else:
            band = min(dn_band[i], line[i - 1])
            if c[i] > band:
                direction[i], line[i] = 1.0, up_band[i]
            else:
                direction[i], line[i] = -1.0, band
    return pd.DataFrame({"line": line, "direction": direction}, index=close.index)


# ── momentum / oscillators ───────────────────────────────────────────────────

@indicator("rsi")
def rsi(close, length=14):
    """Relative Strength Index (Wilder)."""
    d = close.diff()
    gain = _wilder(d.clip(lower=0), length)
    loss = _wilder((-d).clip(lower=0), length)
    rs = gain / loss
    out = 100 - 100 / (1 + rs)
    return out.where(loss != 0, 100.0).where(gain.notna())


@indicator("macd", outputs=("macd", "signal", "hist"))
def macd(close, fast=12, slow=26, signal=9):
    """MACD line, signal line and histogram."""
    line = ema(close, fast) - ema(close, slow)
    sig = line.ewm(span=signal, adjust=False, min_periods=signal).mean()
    return pd.DataFrame({"macd": line, "signal": sig, "hist": line - sig})


@indicator("stoch", inputs=("high", "low", "close"), outputs=("k", "d"))
def stoch(high, low, close, length=14, smooth_k=3, smooth_d=3):
    """Stochastic oscillator %K / %D."""
    lo = low.rolling(length).min()
    hi = high.rolling(length).max()
    raw = 100 * (close - lo) / (hi - lo).replace(0, np.nan)
    k = raw.rolling(smooth_k).mean()
    return pd.DataFrame({"k": k, "d": k.rolling(smooth_d).mean()})


@indicator("roc")
def roc(close, length=10):
    """Rate of change, percent."""
    return 100 * (close / close.shift(length) - 1)


@indicator("cci", inputs=("high", "low", "close"))
def cci(high, low, close, length=20):
    """Commodity Channel Index."""
    tp = (high + low + close) / 3
    ma = tp.rolling(length).mean()
    md = tp.rolling(length).apply(lambda x: float(np.mean(np.abs(x - x.mean()))), raw=True)
    return (tp - ma) / (0.015 * md)


@indicator("williams_r", inputs=("high", "low", "close"))
def williams_r(high, low, close, length=14):
    """Williams %R."""
    hi = high.rolling(length).max()
    lo = low.rolling(length).min()
    return -100 * (hi - close) / (hi - lo).replace(0, np.nan)


@indicator("adx", inputs=("high", "low", "close"), outputs=("adx", "plus_di", "minus_di"))
def adx(high, low, close, length=14):
    """Average Directional Index with +DI / -DI."""
    up = high.diff()
    down = -low.diff()
    plus_dm = pd.Series(np.where((up > down) & (up > 0), up, 0.0), index=close.index)
    minus_dm = pd.Series(np.where((down > up) & (down > 0), down, 0.0), index=close.index)
    tr_ = true_range(high, low, close)
    atr_ = _wilder(tr_, length)
    pdi = 100 * _wilder(plus_dm, length) / atr_
    mdi = 100 * _wilder(minus_dm, length) / atr_
    dx = 100 * (pdi - mdi).abs() / (pdi + mdi).replace(0, np.nan)
    return pd.DataFrame({"adx": _wilder(dx, length), "plus_di": pdi, "minus_di": mdi})


# ── volatility / volume / statistics ─────────────────────────────────────────

@indicator("true_range", inputs=("high", "low", "close"))
def true_range(high, low, close):
    """True range."""
    pc = close.shift(1)
    return pd.concat([high - low, (high - pc).abs(), (low - pc).abs()], axis=1).max(axis=1)


@indicator("atr", inputs=("high", "low", "close"))
def atr(high, low, close, length=14):
    """Average true range (Wilder)."""
    return _wilder(true_range(high, low, close), length)


@indicator("stdev")
def stdev(close, length=20):
    """Rolling standard deviation of price."""
    return close.rolling(length).std(ddof=0)


@indicator("hist_vol")
def hist_vol(close, length=20, periods_per_year=252):
    """Annualised close-to-close volatility, percent."""
    r = np.log(close / close.shift(1))
    return 100 * r.rolling(length).std() * math.sqrt(periods_per_year)


@indicator("zscore")
def zscore(close, length=20):
    """Z-score of price against its rolling mean."""
    m = close.rolling(length).mean()
    s = close.rolling(length).std(ddof=0)
    return (close - m) / s.replace(0, np.nan)


@indicator("obv", inputs=("close", "volume"))
def obv(close, volume):
    """On-balance volume."""
    return (np.sign(close.diff()).fillna(0) * volume).cumsum()


@indicator("mfi", inputs=("high", "low", "close", "volume"))
def mfi(high, low, close, volume, length=14):
    """Money Flow Index."""
    tp = (high + low + close) / 3
    flow = tp * volume
    pos = flow.where(tp > tp.shift(1), 0.0).rolling(length).sum()
    neg = flow.where(tp < tp.shift(1), 0.0).rolling(length).sum()
    return 100 - 100 / (1 + pos / neg.replace(0, np.nan))


@indicator("highest", overlay=True)
def highest(close, length=20):
    """Highest value over ``length`` bars."""
    return close.rolling(length).max()


@indicator("lowest", overlay=True)
def lowest(close, length=20):
    """Lowest value over ``length`` bars."""
    return close.rolling(length).min()
