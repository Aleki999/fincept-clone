"""Market data for Quant Studio: one candle format, several sources.

Every source returns an OHLCV DataFrame indexed by a tz-naive UTC
``DatetimeIndex`` with float columns ``open high low close volume``, sorted
ascending with duplicate timestamps removed.

Sources
  synthetic  deterministic random-walk bars; needs no network (demos, tests)
  csv        a file from the local data library (``<workspace>/data``) or any path
  yahoo      Yahoo Finance through ``yfinance`` (optional dependency)
  lse        London Strategic Edge market data through the ``lse-data`` client
             (optional dependency, needs ``LSE_API_KEY``)
  ibkr       Interactive Brokers through the local Client Portal Gateway
             (see ``quant_studio.ibkr``; no key, log in to the gateway)

Live feeds (``live_feed``) yield ticks as dicts with ``ts`` and ``price``
(``bid``/``ask``/``volume`` when the source has them).
"""

from __future__ import annotations

import hashlib
import os
import time
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Callable, Dict, Iterator, List, Optional

import numpy as np
import pandas as pd

from quant_studio import paths

COLUMNS = ["open", "high", "low", "close", "volume"]
OPTIONAL_COLUMNS = ["carry"]

TIMEFRAMES: Dict[str, pd.Timedelta] = {
    "1m": pd.Timedelta(minutes=1), "5m": pd.Timedelta(minutes=5),
    "15m": pd.Timedelta(minutes=15), "30m": pd.Timedelta(minutes=30),
    "1h": pd.Timedelta(hours=1), "4h": pd.Timedelta(hours=4),
    "1d": pd.Timedelta(days=1), "1w": pd.Timedelta(weeks=1),
}

# Bars per year, used to annualise metrics.
PERIODS_PER_YEAR = {
    "1m": 252 * 390, "5m": 252 * 78, "15m": 252 * 26, "30m": 252 * 13,
    "1h": 252 * 7, "4h": 252 * 2, "1d": 252, "1w": 52,
}


class DataError(RuntimeError):
    pass


def normalize(df: pd.DataFrame) -> pd.DataFrame:
    """Coerce a frame with OHLCV-ish columns into the canonical format."""
    if df is None or len(df) == 0:
        raise DataError("no bars returned")
    df = df.copy()
    df.columns = [str(c).strip().lower() for c in df.columns]
    rename = {"o": "open", "h": "high", "l": "low", "c": "close", "v": "volume",
              "adj close": "adj_close", "vol": "volume"}
    df = df.rename(columns=rename)
    if not isinstance(df.index, pd.DatetimeIndex):
        for cand in ("timestamp", "datetime", "date", "time", "ts"):
            if cand in df.columns:
                col = df[cand]
                if pd.api.types.is_numeric_dtype(col):
                    unit = "ms" if col.abs().max() > 1e11 else "s"
                    df.index = pd.to_datetime(col, unit=unit, utc=True)
                else:
                    df.index = pd.to_datetime(col, utc=True)
                df = df.drop(columns=[cand])
                break
        else:
            raise DataError("no timestamp column (expected one of timestamp/datetime/date/time)")
    idx = pd.DatetimeIndex(df.index)
    if idx.tz is not None:
        idx = idx.tz_convert("UTC").tz_localize(None)
    df.index = idx
    df.index.name = "ts"
    if "close" not in df.columns:
        if "price" in df.columns:
            df["close"] = df["price"]
        else:
            raise DataError("no close column")
    for c in ("open", "high", "low"):
        if c not in df.columns:
            df[c] = df["close"]
    if "volume" not in df.columns:
        df["volume"] = 0.0
    # optional extras a CSV may carry: ``carry`` = annual % a long position earns (forex swap)
    keep = COLUMNS + [c for c in OPTIONAL_COLUMNS if c in df.columns]
    df = df[keep].apply(pd.to_numeric, errors="coerce").astype(float)
    df = df[~df.index.duplicated(keep="last")].sort_index()
    df = df.dropna(subset=["close"])
    if len(df) == 0:
        raise DataError("no valid bars after cleaning")
    return df


def _clip(df: pd.DataFrame, start: Optional[str], end: Optional[str]) -> pd.DataFrame:
    if start:
        df = df[df.index >= pd.Timestamp(start)]
    if end:
        e = pd.Timestamp(end)
        if len(str(end)) <= 10:          # a bare date includes that whole day
            df = df[df.index < e + pd.Timedelta(days=1)]
        else:
            df = df[df.index <= e]
    return df


# ── sources ──────────────────────────────────────────────────────────────────

def synthetic(symbol: str, timeframe: str = "1d", start: Optional[str] = None,
              end: Optional[str] = None, bars: int = 1000, seed: Optional[int] = None, **_) -> pd.DataFrame:
    """Deterministic geometric random walk with regime-switching drift.

    The same symbol always produces the same series (seeded from its name), so
    backtests on synthetic data are reproducible.
    """
    step = TIMEFRAMES.get(timeframe, pd.Timedelta(days=1))
    if seed is None:
        seed = int(hashlib.sha256(symbol.encode()).hexdigest()[:8], 16)
    rng = np.random.default_rng(seed)
    end_ts = pd.Timestamp(end) if end else pd.Timestamp("2026-01-01")
    if start:
        idx = pd.date_range(pd.Timestamp(start), end_ts, freq=step)
    else:
        idx = pd.date_range(end=end_ts, periods=bars, freq=step)
    n = len(idx)
    if n == 0:
        raise DataError("empty synthetic range")
    scale = np.sqrt(step / pd.Timedelta(days=1))
    regime = np.repeat(rng.choice([-1, 1], size=n // 120 + 1, p=[0.4, 0.6]), 120)[:n]
    rets = rng.normal(0.0004 * regime * scale ** 2, 0.015 * scale, n)
    close = 100 * np.exp(np.cumsum(rets))
    open_ = np.concatenate([[close[0]], close[:-1]]) * (1 + rng.normal(0, 0.002 * scale, n))
    hi = np.maximum(open_, close) * (1 + np.abs(rng.normal(0, 0.006 * scale, n)))
    lo = np.minimum(open_, close) * (1 - np.abs(rng.normal(0, 0.006 * scale, n)))
    vol = rng.lognormal(13, 0.4, n)
    df = pd.DataFrame({"open": open_, "high": hi, "low": lo, "close": close, "volume": vol}, index=idx)
    df.index.name = "ts"
    return df


def csv_source(symbol: str, timeframe: str = "1d", start: Optional[str] = None,
               end: Optional[str] = None, path: Optional[str] = None, **_) -> pd.DataFrame:
    """Read ``path`` or ``<workspace>/data/<symbol>_<timeframe>.(csv|parquet)``."""
    candidates: List[Path] = []
    if path:
        candidates.append(Path(path).expanduser())
    lib = paths.data_dir()
    safe = symbol.replace("/", "_").replace(" ", "_")
    for name in (f"{safe}_{timeframe}", safe):
        candidates += [lib / f"{name}.parquet", lib / f"{name}.csv"]
    for p in candidates:
        if p.is_file():
            df = pd.read_parquet(p) if p.suffix == ".parquet" else pd.read_csv(p)
            return _clip(normalize(df), start, end)
    raise DataError(f"no local file for {symbol} {timeframe} (looked in {lib})")


_YF_INTERVAL = {"1m": "1m", "5m": "5m", "15m": "15m", "30m": "30m", "1h": "60m",
                "4h": "60m", "1d": "1d", "1w": "1wk"}


def yahoo(symbol: str, timeframe: str = "1d", start: Optional[str] = None,
          end: Optional[str] = None, **_) -> pd.DataFrame:
    try:
        import yfinance as yf  # type: ignore
    except ImportError as exc:
        raise DataError("yfinance is not installed (pip install yfinance)") from exc
    kw = {"interval": _YF_INTERVAL.get(timeframe, "1d"), "auto_adjust": True, "progress": False}
    if start:
        kw["start"] = start
        if end:
            kw["end"] = (pd.Timestamp(end) + pd.Timedelta(days=1)).strftime("%Y-%m-%d")
    else:
        # Yahoo serves 1-minute bars for about the last 7 days only, hourly for ~2 years
        kw["period"] = {"1d": "max", "1w": "max", "1m": "7d", "1h": "730d", "4h": "730d"}.get(timeframe, "60d")
    raw = yf.download(symbol, **kw)
    if isinstance(raw.columns, pd.MultiIndex):
        raw.columns = raw.columns.get_level_values(0)
    df = normalize(raw)
    if timeframe == "4h":
        df = resample(df, "4h")
    return df


def _lse_client():
    try:
        from lse import LSE  # type: ignore
    except ImportError as exc:
        raise DataError("lse-data is not installed (pip install \"lse-data[frames]\")") from exc
    key = os.environ.get("LSE_API_KEY", "").strip()
    if not key:
        raise DataError("LSE_API_KEY is not set: add your London Strategic Edge key in Settings")
    return LSE(api_key=key)


def lse(symbol: str, timeframe: str = "1d", start: Optional[str] = None,
        end: Optional[str] = None, limit: int = 5000, **_) -> pd.DataFrame:
    """Historical candles from LSE Data (``client.candles``)."""
    client = _lse_client()
    kw = {"limit": limit}
    if start:
        kw["start"] = start
    if end:
        kw["end"] = end
    try:
        raw = client.candles(symbol, timeframe, **kw)
    except Exception as exc:  # the client raises LSEError with a readable message
        raise DataError(f"LSE: {exc}") from exc
    if not isinstance(raw, pd.DataFrame):
        if isinstance(raw, dict):
            raw = raw.get("candles") or raw.get("data") or []
        raw = pd.DataFrame(list(raw))
    return _clip(normalize(raw), start, end)


def ibkr(symbol: str, timeframe: str = "1d", start: Optional[str] = None,
         end: Optional[str] = None, gateway: Optional[str] = None, exchange: Optional[str] = None,
         **_) -> pd.DataFrame:
    """Bars from Interactive Brokers (the most recent ~1000 of the timeframe)."""
    from quant_studio import ibkr as _ib
    try:
        _ib.set_gateway(gateway)
        return _clip(normalize(_ib.history(symbol, timeframe, exchange)), start, end)
    except _ib.IBKRError as exc:
        raise DataError(str(exc)) from exc


SOURCES: Dict[str, Callable[..., pd.DataFrame]] = {
    "synthetic": synthetic, "csv": csv_source, "yahoo": yahoo, "lse": lse, "ibkr": ibkr,
}

SOURCE_INFO = [
    {"id": "synthetic", "label": "Synthetic (offline)", "live": True, "needs": None},
    {"id": "csv", "label": "Local data library", "live": False, "needs": None},
    {"id": "yahoo", "label": "Yahoo Finance", "live": True, "needs": "yfinance"},
    {"id": "lse", "label": "LSE Data", "live": True, "needs": "lse-data + LSE_API_KEY"},
    {"id": "ibkr", "label": "Interactive Brokers", "live": True, "needs": "IBKR Client Portal Gateway, logged in"},
]


def load(source: str, symbol: str, timeframe: str = "1d", start: Optional[str] = None,
         end: Optional[str] = None, **kw) -> pd.DataFrame:
    if source not in SOURCES:
        raise DataError(f"unknown source '{source}' (known: {', '.join(SOURCES)})")
    if timeframe not in TIMEFRAMES:
        raise DataError(f"unknown timeframe '{timeframe}' (known: {', '.join(TIMEFRAMES)})")
    df = SOURCES[source](symbol, timeframe=timeframe, start=start, end=end, **kw)
    if source != "synthetic":
        df = _clip(df, start, end)
    if len(df) == 0:
        raise DataError(f"no bars for {symbol} in the requested range")
    return df


def resample(df: pd.DataFrame, timeframe: str) -> pd.DataFrame:
    rule = TIMEFRAMES[timeframe]
    how = {"open": "first", "high": "max", "low": "min", "close": "last", "volume": "sum"}
    how.update({c: "last" for c in OPTIONAL_COLUMNS if c in df.columns})
    out = df.resample(rule, label="left", closed="left").agg(how)
    return out.dropna(subset=["close"])


def save_to_library(df: pd.DataFrame, symbol: str, timeframe: str) -> Path:
    """Store bars in the local data library as CSV so ``csv`` can replay them."""
    lib = paths.data_dir()
    safe = symbol.replace("/", "_").replace(" ", "_")
    out = lib / f"{safe}_{timeframe}.csv"
    df.to_csv(out, index_label="timestamp")
    return out


def library_index() -> List[dict]:
    rows = []
    for p in sorted(paths.data_dir().glob("*.csv")) + sorted(paths.data_dir().glob("*.parquet")):
        rows.append({"file": p.name, "bytes": p.stat().st_size,
                     "modified": datetime.fromtimestamp(p.stat().st_mtime, timezone.utc).isoformat()})
    return rows


# ── live feeds ───────────────────────────────────────────────────────────────

def live_feed(source: str, symbol: str, timeframe: str = "1m", poll_seconds: float = 5.0,
              speed: float = 0.0, exchange: Optional[str] = None) -> Iterator[dict]:
    """Yield ticks forever (until the consumer stops iterating).

    ``speed`` applies to the synthetic source only: seconds to sleep between
    ticks (0 = as fast as possible, for tests).
    """
    if source == "lse":
        yield from _lse_ticks(symbol)
    elif source == "yahoo":
        yield from _poll_ticks(lambda: yahoo(symbol, "1m"), poll_seconds)
    elif source == "synthetic":
        yield from _synthetic_ticks(symbol, timeframe, speed)
    elif source == "ibkr":
        from quant_studio import ibkr as _ib
        try:
            yield from _ib.ticks(symbol, exchange, poll_seconds=1.0)
        except _ib.IBKRError as exc:
            raise DataError(str(exc)) from exc
    else:
        raise DataError(f"source '{source}' has no live feed")


def _lse_ticks(symbol: str) -> Iterator[dict]:
    client = _lse_client()
    for t in client.stream([symbol]):
        if isinstance(t, dict):
            get = t.get
        else:
            get = lambda k, _t=t: getattr(_t, k, None)  # noqa: E731
        price = get("price")
        if price is None:
            continue
        ts = get("timestamp")
        yield {"ts": pd.Timestamp(ts).tz_convert("UTC").tz_localize(None) if ts else pd.Timestamp.utcnow().tz_localize(None),
               "price": float(price), "bid": get("bid"), "ask": get("ask"),
               "volume": float(get("volume") or 0.0), "symbol": get("symbol") or symbol}


def _poll_ticks(fetch: Callable[[], pd.DataFrame], poll_seconds: float) -> Iterator[dict]:
    last_ts = None
    while True:
        df = fetch()
        for ts, row in df.iterrows():
            if last_ts is not None and ts <= last_ts:
                continue
            last_ts = ts
            yield {"ts": ts, "price": float(row["close"]), "volume": float(row["volume"])}
        time.sleep(poll_seconds)


def _synthetic_ticks(symbol: str, timeframe: str, speed: float) -> Iterator[dict]:
    """Ticks walking forward from the end of the synthetic history, 4 per bar."""
    step = TIMEFRAMES.get(timeframe, pd.Timedelta(minutes=1))
    hist = synthetic(symbol, timeframe, bars=300)
    price = float(hist["close"].iloc[-1])
    ts = hist.index[-1] + step
    rng = np.random.default_rng(abs(hash(symbol)) % (2 ** 32))
    sub = step / 4
    while True:
        price *= float(np.exp(rng.normal(0, 0.004)))
        yield {"ts": ts, "price": price, "volume": float(rng.lognormal(8, 0.5))}
        ts = ts + sub
        if speed > 0:
            time.sleep(speed)


class BarBuilder:
    """Aggregate ticks into OHLCV bars of a fixed timeframe.

    ``add`` returns the bar that just *closed* (a pandas Series named by its
    open time) when a tick crosses into the next bar, else None.
    """

    def __init__(self, timeframe: str):
        self.step = TIMEFRAMES[timeframe]
        self.cur: Optional[dict] = None

    def _bucket(self, ts: pd.Timestamp) -> pd.Timestamp:
        return ts.floor(self.step) if self.step < pd.Timedelta(days=7) else ts.normalize()

    def add(self, tick: dict) -> Optional[pd.Series]:
        ts = pd.Timestamp(tick["ts"])
        p = float(tick["price"])
        v = float(tick.get("volume") or 0.0)
        b = self._bucket(ts)
        closed = None
        if self.cur is not None and b > self.cur["ts"]:
            closed = pd.Series({k: self.cur[k] for k in COLUMNS}, name=self.cur["ts"])
            self.cur = None
        if self.cur is None:
            self.cur = {"ts": b, "open": p, "high": p, "low": p, "close": p, "volume": v}
        else:
            c = self.cur
            c["high"] = max(c["high"], p)
            c["low"] = min(c["low"], p)
            c["close"] = p
            c["volume"] += v
        return closed

    def partial(self) -> Optional[dict]:
        return dict(self.cur) if self.cur else None
