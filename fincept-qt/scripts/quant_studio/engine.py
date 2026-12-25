"""Event-driven single-instrument backtest engine (also drives live paper runs).

One bar ``i`` of the loop, in order:
  1. orders placed after bar ``i-1`` closed fill at bar ``i``'s open
     (plus slippage, minus commission)
  2. the open position's stop-loss / take-profit are checked against bar ``i``:
     a gap through the level fills at the open, otherwise at the level; when
     both are touched in the same bar the stop is assumed to fill first
  3. equity is marked to bar ``i``'s close
  4. ``strategy.next()`` runs with bar ``i`` as the current bar

A decision made on bar ``i`` therefore never trades at a price from bar ``i``.
"""

from __future__ import annotations

import math
import time
from dataclasses import dataclass, field, asdict
from typing import Any, Dict, List, Optional, Type

import numpy as np
import pandas as pd

from quant_studio.strategy import Order, Position, Strategy


@dataclass
class Config:
    capital: float = 100_000.0
    commission_pct: float = 0.0005      # fraction of notional per fill (5 bps)
    commission_fixed: float = 0.0       # currency per fill
    slippage_bps: float = 1.0           # adverse price move per fill, basis points
    allow_short: bool = True
    fractional: bool = True             # False: quantities rounded down to whole units
    default_pct: float = 1.0            # equity fraction used when buy()/sell() get no size
    close_at_end: bool = True           # flatten at the last close so the final trade is counted
    # Financing (forex swap, CFD funding): only when the data has a ``carry`` column, the
    # annual % a LONG position earns (negative: pays), e.g. base minus quote interest rate.
    # Accrued on the position held over each bar gap, by calendar time; shorts get the
    # opposite. The broker's markup (annual %) is charged on any open position.
    financing_markup_pct: float = 0.0
    periods_per_year: int = 252

    @classmethod
    def from_dict(cls, d: Optional[dict]) -> "Config":
        d = dict(d or {})
        known = {f for f in cls.__dataclass_fields__}
        return cls(**{k: v for k, v in d.items() if k in known})


class Broker:
    def __init__(self, cfg: Config):
        self.cfg = cfg
        self.cash = float(cfg.capital)
        self.financing = 0.0             # total financing credited (+) or charged (-)
        self.position = Position(self)
        self.pending: List[Order] = []
        self.fills: List[dict] = []
        self.trades: List[dict] = []
        self.equity = float(cfg.capital)
        self._entry_comm = 0.0           # commission paid on the open position's entries
        self._mae = 0.0                  # worst / best excursion of the open trade (price units)
        self._mfe = 0.0
        self.strategy: Optional[Strategy] = None

    def submit(self, order: Order) -> None:
        self.pending.append(order)

    # ── fills ────────────────────────────────────────────────────────────────
    def _slip(self, price: float, side: int) -> float:
        return price * (1 + side * self.cfg.slippage_bps / 1e4)

    def _commission(self, qty: float, price: float) -> float:
        return abs(qty) * price * self.cfg.commission_pct + self.cfg.commission_fixed

    def _round(self, qty: float) -> float:
        return qty if self.cfg.fractional else float(math.floor(qty))

    def _fill(self, qty: float, raw_price: float, ts, bar: int, reason: str, tag: str = "") -> None:
        """Trade ``qty`` (signed) at ``raw_price`` plus slippage, updating position and trades."""
        if qty == 0:
            return
        side = 1 if qty > 0 else -1
        price = self._slip(raw_price, side)
        comm = self._commission(qty, price)
        qty = float(qty)
        price = float(price)
        self.cash -= qty * price + comm
        pos = self.position
        fill = {"ts": str(ts), "bar": bar, "side": "buy" if side > 0 else "sell", "qty": abs(qty),
                "price": price, "commission": comm, "reason": reason, "tag": tag}
        self.fills.append(fill)

        if pos.qty == 0 or (pos.qty > 0) == (qty > 0):
            # open or add
            new_qty = pos.qty + qty
            pos.avg_price = (pos.avg_price * abs(pos.qty) + price * abs(qty)) / abs(new_qty)
            if pos.qty == 0:
                pos.entry_time, pos.entry_bar = ts, bar
                self._mae = self._mfe = 0.0
            pos.qty = new_qty
            self._entry_comm += comm
        else:
            # reduce, close or flip
            closing = min(abs(qty), abs(pos.qty))
            frac = closing / abs(pos.qty)
            entry_comm = self._entry_comm * frac
            exit_comm = comm * closing / abs(qty)
            direction = 1 if pos.qty > 0 else -1
            gross = (price - pos.avg_price) * closing * direction
            pnl = gross - entry_comm - exit_comm
            notional = pos.avg_price * closing
            self.trades.append({
                "entry_time": str(pos.entry_time), "exit_time": str(ts),
                "entry_bar": pos.entry_bar, "exit_bar": bar,
                "side": "long" if direction > 0 else "short", "qty": closing,
                "entry_price": pos.avg_price, "exit_price": price,
                "pnl": pnl, "return_pct": 100 * pnl / notional if notional else 0.0,
                "commission": entry_comm + exit_comm, "bars_held": bar - pos.entry_bar,
                "exit_reason": reason, "tag": tag,
                "mae_pct": 100 * self._mae / pos.avg_price if pos.avg_price else 0.0,
                "mfe_pct": 100 * self._mfe / pos.avg_price if pos.avg_price else 0.0,
            })
            self._entry_comm -= entry_comm
            remaining = abs(qty) - closing
            pos.qty += direction * -closing
            if abs(pos.qty) < 1e-12:
                pos.qty = 0.0
                pos.avg_price = 0.0
                pos.entry_time, pos.entry_bar = None, -1
                pos.sl = pos.tp = None
                self._entry_comm = 0.0
            if remaining > 1e-12:            # flip: the rest opens the other way
                pos.qty = side * remaining
                pos.avg_price = price
                pos.entry_time, pos.entry_bar = ts, bar
                self._entry_comm = comm * remaining / abs(qty)
                self._mae = self._mfe = 0.0
        if self.strategy is not None:
            self.strategy.on_fill(fill)

    def _size(self, order: Order, price: float) -> float:
        if order.qty is not None:
            return self._round(abs(float(order.qty)))
        pct = self.cfg.default_pct if order.pct is None else float(order.pct)
        equity = self.cash + self.position.qty * price
        per_unit = price * (1 + self.cfg.slippage_bps / 1e4) * (1 + self.cfg.commission_pct)
        budget = max(0.0, equity * pct - self.cfg.commission_fixed)
        return self._round(budget / per_unit) if per_unit > 0 else 0.0

    def process_orders(self, bar: int, ts, open_price: float) -> None:
        orders, self.pending = self.pending, []
        for o in orders:
            pos = self.position
            if o.kind == "close" or o.side == 0:
                if pos.qty:
                    self._fill(-pos.qty, open_price, ts, bar, "close", o.tag)
                continue
            if o.side < 0 and not self.cfg.allow_short and pos.qty <= 0:
                continue  # shorting disabled: a sell with nothing to sell is ignored
            same_dir = pos.qty != 0 and (pos.qty > 0) == (o.side > 0)
            if same_dir and o.qty is None and o.pct is None:
                if o.sl is not None:
                    pos.sl = float(o.sl)
                if o.tp is not None:
                    pos.tp = float(o.tp)
                continue  # already in the trade: a bare buy()/sell() does not pyramid
            if pos.qty != 0 and not same_dir:
                self._fill(-pos.qty, open_price, ts, bar, "reverse", o.tag)
                if o.side < 0 and not self.cfg.allow_short:
                    continue
            qty = self._size(o, open_price)
            if qty <= 0:
                continue
            self._fill(o.side * qty, open_price, ts, bar, "entry", o.tag)
            if o.sl is not None:
                self.position.sl = float(o.sl)
            if o.tp is not None:
                self.position.tp = float(o.tp)

    def check_brackets(self, bar: int, ts, o: float, h: float, l: float) -> None:
        pos = self.position
        if pos.qty == 0:
            return
        if pos.qty > 0:
            self._mae = min(self._mae, l - pos.avg_price)
            self._mfe = max(self._mfe, h - pos.avg_price)
            if pos.sl is not None and l <= pos.sl:
                self._fill(-pos.qty, min(o, pos.sl), ts, bar, "stop_loss")
            elif pos.tp is not None and h >= pos.tp:
                self._fill(-pos.qty, max(o, pos.tp), ts, bar, "take_profit")
        else:
            self._mae = min(self._mae, pos.avg_price - h)
            self._mfe = max(self._mfe, pos.avg_price - l)
            if pos.sl is not None and h >= pos.sl:
                self._fill(-pos.qty, max(o, pos.sl), ts, bar, "stop_loss")
            elif pos.tp is not None and l <= pos.tp:
                self._fill(-pos.qty, min(o, pos.tp), ts, bar, "take_profit")

    def accrue(self, carry_pct: float, price: float, years: float) -> None:
        """Credit/charge financing on the open position over ``years`` at ``price``."""
        q = self.position.qty
        if not q or years <= 0 or not math.isfinite(price):
            return
        rate = (carry_pct if math.isfinite(carry_pct) else 0.0) / 100.0
        amt = q * price * rate * years - abs(q) * price * self.cfg.financing_markup_pct / 100.0 * years
        self.cash += amt
        self.financing += amt

    def mark(self, close: float) -> float:
        self.equity = self.cash + self.position.qty * close
        return self.equity


class Engine:
    """Runs one strategy over one OHLCV frame."""

    def __init__(self, data: pd.DataFrame, strategy_cls: Type[Strategy],
                 params: Optional[Dict[str, Any]] = None, config: Optional[Config] = None):
        self.cfg = config or Config()
        self.data = data
        self.broker = Broker(self.cfg)
        self.strategy = strategy_cls(data, params, self.broker)
        self.broker.strategy = self.strategy
        self.equity: List[float] = []
        self.position_series: List[float] = []
        self._o = data["open"].to_numpy(float)
        self._h = data["high"].to_numpy(float)
        self._l = data["low"].to_numpy(float)
        self._c = data["close"].to_numpy(float)
        self._load_carry(data)

    def _load_carry(self, data: pd.DataFrame) -> None:
        self._carry = data["carry"].to_numpy(float) if "carry" in data.columns else None

    def step(self, i: int) -> None:
        ts = self.data.index[i]
        b = self.broker
        if self._carry is not None and i > 0 and b.position.qty:
            # the position carried from the previous close to this bar
            gap = (ts - self.data.index[i - 1]).total_seconds() / (365.0 * 86400.0)
            b.accrue(self._carry[i - 1], self._c[i - 1], gap)
        if b.pending:
            b.process_orders(i, ts, self._o[i])
        b.check_brackets(i, ts, self._o[i], self._h[i], self._l[i])
        self.equity.append(b.mark(self._c[i]))
        self.position_series.append(b.position.qty)
        self.strategy.i = i
        self.strategy.next()

    def run(self) -> "Result":
        t0 = time.perf_counter()
        self.strategy.init()
        n = len(self.data)
        for i in range(n):
            self.step(i)
        b = self.broker
        if self.cfg.close_at_end and b.position.qty and n:
            b._fill(-b.position.qty, self._c[-1], self.data.index[-1], n - 1, "end_of_data")
            self.equity[-1] = b.mark(self._c[-1])
        self.strategy.on_stop()
        return Result(self, time.perf_counter() - t0)

    # live: swap in a longer frame and process only the newest bar
    def extend(self, data: pd.DataFrame) -> None:
        self.data = data
        self._o = data["open"].to_numpy(float)
        self._h = data["high"].to_numpy(float)
        self._l = data["low"].to_numpy(float)
        self._c = data["close"].to_numpy(float)
        self._load_carry(data)
        self.strategy._set_data(data)
        self.strategy.init()


class Result:
    def __init__(self, engine: Engine, elapsed: float):
        from quant_studio import metrics
        self.engine = engine
        self.elapsed = elapsed
        idx = engine.data.index[: len(engine.equity)]
        self.equity = pd.Series(engine.equity, index=idx, dtype=float)
        self.trades = engine.broker.trades
        self.fills = engine.broker.fills
        self.position = pd.Series(engine.position_series, index=idx, dtype=float)
        self.stats = metrics.compute(self.equity, self.trades, self.position,
                                     engine.cfg.capital, engine.cfg.periods_per_year,
                                     benchmark=engine.data["close"].iloc[: len(idx)])
        if "carry" in engine.data.columns:
            self.stats["financing"] = round(float(engine.broker.financing), 2)

    def to_json(self, include_series: bool = True, max_points: int = 4000) -> dict:
        s = self.engine.strategy
        out: Dict[str, Any] = {
            "stats": self.stats,
            "trades": self.trades,
            "fills": self.fills[-2000:],
            "logs": s._logs[-1000:],
            "params": vars(s.p),
            "config": asdict(self.engine.cfg),
            "elapsed_s": round(self.elapsed, 4),
            "bars": len(self.equity),
        }
        if include_series:
            out["series"] = series_payload(self.engine, self.equity, max_points)
        return out


def _downsample_idx(n: int, max_points: int) -> np.ndarray:
    if n <= max_points:
        return np.arange(n)
    return np.unique(np.linspace(0, n - 1, max_points).astype(int))


def _clean(arr) -> List[Optional[float]]:
    return [None if (v is None or (isinstance(v, float) and not math.isfinite(v))) else round(float(v), 6)
            for v in arr]


def series_payload(engine: Engine, equity: pd.Series, max_points: int) -> dict:
    data = engine.data.iloc[: len(equity)]
    keep = _downsample_idx(len(data), max_points)
    eq = equity.to_numpy()
    peak = np.maximum.accumulate(eq) if len(eq) else eq
    dd = np.where(peak > 0, eq / peak - 1, 0.0) * 100
    bench = data["close"].to_numpy()
    bench_eq = bench / bench[0] * engine.cfg.capital if len(bench) else bench
    s = engine.strategy
    indicators = []
    for name, arr, overlay in s._declared:
        indicators.append({"name": name, "overlay": overlay, "values": _clean(np.asarray(arr)[: len(data)][keep])})
    for name, vals in s._plots.items():
        v = np.full(len(data), np.nan)
        v[: min(len(vals), len(data))] = vals[: len(data)]
        indicators.append({"name": name, "overlay": s._plot_overlay.get(name, False), "values": _clean(v[keep])})
    return {
        "t": [int(ts.value // 1_000_000) for ts in data.index[keep]],   # epoch ms
        "open": _clean(data["open"].to_numpy()[keep]),
        "high": _clean(data["high"].to_numpy()[keep]),
        "low": _clean(data["low"].to_numpy()[keep]),
        "close": _clean(data["close"].to_numpy()[keep]),
        "equity": _clean(eq[keep]),
        "drawdown": _clean(dd[keep]),
        "benchmark": _clean(bench_eq[keep]),
        "indicators": indicators,
    }


def run_backtest(data: pd.DataFrame, strategy_cls: Type[Strategy], params: Optional[dict] = None,
                 config: Optional[Config] = None) -> Result:
    return Engine(data, strategy_cls, params, config).run()
