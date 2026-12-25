"""Live paper trading: the backtest strategy, fed bar by bar from a live feed.

Events are emitted as one JSON object per line (``emit``), which the terminal
reads as they arrive:

  {"type": "status", "msg": ...}
  {"type": "tick", "ts": ..., "price": ...}            (throttled)
  {"type": "bar", "bar": {...}, "indicators": {...}}   every closed bar
  {"type": "fill", ...}  {"type": "trade", ...}  {"type": "log", ...}
  {"type": "account", "equity": ..., "cash": ..., "position": {...}}
  {"type": "error", "msg": ...}   {"type": "stopped", "reason": ...}

Execution modes
---------------
``paper`` (default): orders placed after a bar closes fill at the next bar's
open, exactly as in a backtest, on a local simulated account.

``broker``: the strategy keeps a *shadow* account that is acted on as soon as
a bar closes (fill at that close) and whose stop-loss / take-profit are checked
on every tick. Whenever the shadow position changes this emits

  {"type": "target", "qty": <signed position>, "price": <reference>,
   "reason": ..., "ts": ...}

and the terminal sends whatever orders take the broker account from its
position to that target (through its own approval, risk and audit path).
Nothing in this process talks to a broker.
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
                 tick_every: float = 1.0, feed=None, tick_speed: float = 0.25,
                 execution: str = "paper", exchange: Optional[str] = None):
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
        if execution not in ("paper", "broker"):
            raise ValueError(f"unknown execution mode {execution!r} (paper or broker)")
        self.execution = execution
        self.exchange = exchange       # disambiguates the symbol for sources that need it (ibkr)
        self._target = 0.0             # last target announced to the terminal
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
                df = qdata.load(self.source, self.symbol, self.timeframe, exchange=self.exchange)
            # a last bar whose period has not ended yet is still forming: the live feed builds it
            step = qdata.TIMEFRAMES.get(self.timeframe)
            now = pd.Timestamp.now(tz="UTC").tz_localize(None)
            while self.source != "synthetic" and step is not None and len(df) and df.index[-1] + step > now:
                df = df.iloc[:-1]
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
        acct = "shadow account" if self.execution == "broker" else "paper account"
        self.emit({"type": "status", "msg": f"warmed up on {len(self.df)} bars; {acct} {self.cfg.capital:,.0f}"})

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
        if self.execution == "broker" and b.pending:
            # act on this bar's decision now, at its close, instead of at the next open
            b.process_orders(i, bar.name, float(bar["close"]))
            b.mark(float(bar["close"]))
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
        self._emit_account()
        self._emit_target(float(bar["close"]), bar.name, b.fills[n_fills:])

    def _emit_account(self) -> None:
        b = self.engine.broker
        self.emit({"type": "account", "equity": _num(b.equity), "cash": _num(b.cash),
                   "position": b.position.to_json(), "trades": len(b.trades),
                   "realized_pnl": _num(sum(t["pnl"] for t in b.trades))})

    def _emit_target(self, price: float, ts, new_fills) -> None:
        if self.execution != "broker":
            return
        qty = float(self.engine.broker.position.qty)
        if abs(qty - self._target) < 1e-9:
            return
        self._target = qty
        reason = new_fills[-1]["reason"] if new_fills else "rebalance"
        self.emit({"type": "target", "qty": _num(qty), "price": _num(price), "reason": reason, "ts": str(ts)})

    def _on_tick(self, tick: dict) -> None:
        """Broker mode: stop-loss / take-profit are checked on every tick, not only at bar close."""
        if self.execution != "broker" or self.engine is None or self.df is None or not len(self.df):
            return
        b = self.engine.broker
        pos = b.position
        if not pos.qty or (pos.sl is None and pos.tp is None):
            return
        price = tick.get("price")
        if price is None or not math.isfinite(float(price)):
            return
        price = float(price)
        n_fills, n_trades = len(b.fills), len(b.trades)
        b.check_brackets(len(self.df) - 1, tick["ts"], price, price, price)
        if len(b.fills) == n_fills:
            return
        b.mark(price)
        for f in b.fills[n_fills:]:
            self.emit({"type": "fill", **f})
        for t in b.trades[n_trades:]:
            self.emit({"type": "trade", **t})
        self._emit_account()
        self._emit_target(price, tick["ts"], b.fills[n_fills:])

    def run(self, max_bars: Optional[int] = None, max_seconds: Optional[float] = None) -> None:
        try:
            signal.signal(signal.SIGTERM, self.stop)
        except (ValueError, AttributeError):
            pass  # not on the main thread
        self.emit({"type": "status", "msg": f"connecting to {self.source} for {self.symbol} {self.timeframe}"})
        self._warm_up()
        builder = qdata.BarBuilder(self.timeframe)
        feed = self._feed or qdata.live_feed(self.source, self.symbol, self.timeframe,
                                              speed=self.tick_speed if self.source == "synthetic" else 0.0,
                                              exchange=self.exchange)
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
                self._on_tick(tick)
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
