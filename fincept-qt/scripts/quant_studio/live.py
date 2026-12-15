"""Live paper trading: the backtest strategy, fed bar by bar from a live feed.

Events are emitted as one JSON object per line (``emit``), which the terminal
reads as they arrive:

  {"type": "status", "msg": ...}
  {"type": "tick", "ts": ..., "price": ...}            (throttled)
  {"type": "bar", "bar": {...}, "indicators": {...}}   every closed bar
  {"type": "fill", ...}  {"type": "trade", ...}  {"type": "log", ...}
  {"type": "account", "equity": ..., "cash": ..., "position": {...}}
  {"type": "error", "msg": ...}   {"type": "stopped", "reason": ...}

Orders placed after a bar closes fill at the next bar's open, exactly as in a
backtest. Nothing is sent to a real broker: execution is the local paper
account. (The terminal's own broker integrations remain the route to live
orders.)
"""

from __future__ import annotations

import json
import math
import signal
import sys
import time
from typing import Callable, Optional, Type

import pandas as pd

from quant_studio import data as qdata
from quant_studio.engine import Config, Engine
from quant_studio.strategy import Strategy


def _default_emit(ev: dict) -> None:
    sys.stdout.write(json.dumps(ev, default=str) + "\n")
    sys.stdout.flush()


def _num(v):
    return None if v is None or (isinstance(v, float) and not math.isfinite(v)) else round(float(v), 6)


class LiveSession:
    def __init__(self, strategy_cls: Type[Strategy], source: str, symbol: str, timeframe: str,
                 params: Optional[dict] = None, config: Optional[Config] = None,
                 warmup_bars: int = 300, window: int = 2000,
                 emit: Callable[[dict], None] = _default_emit,
                 tick_every: float = 1.0, feed=None, tick_speed: float = 0.25):
        self.cls = strategy_cls
        self.source, self.symbol, self.timeframe = source, symbol, timeframe
        self.params = params
        self.cfg = config or Config()
        self.warmup_bars = warmup_bars
        self.window = window
        self.emit = emit
        self.tick_every = tick_every
        self._feed = feed
        self.tick_speed = tick_speed   # synthetic feed: seconds between ticks
        self._stop = False
        self.engine: Optional[Engine] = None
        self.df: Optional[pd.DataFrame] = None

    def stop(self, *_):
        self._stop = True

    def _history(self) -> pd.DataFrame:
        try:
            if self.source == "synthetic":
                df = qdata.synthetic(self.symbol, self.timeframe, bars=self.warmup_bars)
            else:
                df = qdata.load(self.source, self.symbol, self.timeframe)
            return df.iloc[-self.warmup_bars:]
        except Exception as exc:  # noqa: BLE001 - live can start cold
            self.emit({"type": "status", "msg": f"no warm-up history ({exc}); starting cold"})
            return pd.DataFrame(columns=qdata.COLUMNS, index=pd.DatetimeIndex([], name="ts"))

    def _warm_up(self) -> None:
        self.df = self._history()
        if len(self.df) == 0:
            return
        self.engine = Engine(self.df, self.cls, self.params, self.cfg)
        s = self.engine.strategy
        s.init()
        for i in range(len(self.df)):
            s.i = i
            s.next()
        self.engine.broker.pending.clear()     # warm-up signals are not traded
        s._logs.clear()
        self.emit({"type": "status", "msg": f"warmed up on {len(self.df)} bars; paper account {self.cfg.capital:,.0f}"})

    def _on_bar(self, bar: pd.Series) -> None:
        row = pd.DataFrame([bar.values], columns=qdata.COLUMNS, index=pd.DatetimeIndex([bar.name], name="ts"))
        self.df = row if self.df is None or len(self.df) == 0 else pd.concat([self.df, row]).iloc[-self.window:]
        if self.engine is None:
            self.engine = Engine(self.df, self.cls, self.params, self.cfg)
            self.engine.strategy.init()
        else:
            self.engine.extend(self.df)
        b = self.engine.broker
        n_fills, n_trades, n_logs = len(b.fills), len(b.trades), len(self.engine.strategy._logs)
        i = len(self.df) - 1
        self.engine.step(i)
        s = self.engine.strategy
        inds = {name: _num(arr[i]) for name, arr, _ in s._declared}
        self.emit({"type": "bar", "bar": {"ts": str(bar.name), **{k: _num(bar[k]) for k in qdata.COLUMNS}},
                   "indicators": inds, "overlays": [name for name, _, ov in s._declared if ov]})
        for f in b.fills[n_fills:]:
            self.emit({"type": "fill", **f})
        for t in b.trades[n_trades:]:
            self.emit({"type": "trade", **t})
        for lg in s._logs[n_logs:]:
            self.emit({"type": "log", **lg})
        self.emit({"type": "account", "equity": _num(b.equity), "cash": _num(b.cash),
                   "position": b.position.to_json(), "trades": len(b.trades),
                   "realized_pnl": _num(sum(t["pnl"] for t in b.trades))})

    def run(self, max_bars: Optional[int] = None, max_seconds: Optional[float] = None) -> None:
        try:
            signal.signal(signal.SIGTERM, self.stop)
        except (ValueError, AttributeError):
            pass  # not on the main thread
        self.emit({"type": "status", "msg": f"connecting to {self.source} for {self.symbol} {self.timeframe}"})
        self._warm_up()
        builder = qdata.BarBuilder(self.timeframe)
        feed = self._feed or qdata.live_feed(self.source, self.symbol, self.timeframe,
                                              speed=self.tick_speed if self.source == "synthetic" else 0.0)
        last_tick_emit = 0.0
        bars_done = 0
        t0 = time.monotonic()
        reason = "finished"
        try:
            for tick in feed:
                if self._stop:
                    reason = "stopped"
                    break
                now = time.monotonic()
                if now - last_tick_emit >= self.tick_every:
                    self.emit({"type": "tick", "ts": str(tick["ts"]), "price": _num(tick["price"]),
                               "bid": _num(tick.get("bid")), "ask": _num(tick.get("ask"))})
                    last_tick_emit = now
                closed = builder.add(tick)
                if closed is not None:
                    if self.df is not None and len(self.df) and closed.name <= self.df.index[-1]:
                        continue   # the feed restated a bar we already have
                    self._on_bar(closed)
                    bars_done += 1
                    if max_bars and bars_done >= max_bars:
                        reason = "max_bars"
                        break
                if max_seconds and now - t0 > max_seconds:
                    reason = "max_seconds"
                    break
        except Exception as exc:  # noqa: BLE001 - report and stop cleanly
            self.emit({"type": "error", "msg": f"{type(exc).__name__}: {exc}"})
            reason = "error"
        self.emit({"type": "stopped", "reason": reason, "bars": bars_done})
