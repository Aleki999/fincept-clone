"""Forward tests: paper trading a strategy on bars that close after a start date.

A forward test locks a strategy's code, parameters, instrument and costs on the
day it starts. Each update replays the locked strategy over the bars that have
*completed* since then with the backtest's rules (decide at a bar's close, fill
at the next bar's open, stops checked inside each bar), so nothing has to stay
running and a restart loses nothing. Earlier bars only warm the indicators up:
orders decided before the start are dropped.

The record lives in ``<workspace>/forward/<id>.json``. Every update appends a
line to its history (time, last bar, equity, position), so a later revision of
the data feed shows up as a change in what was reported before.
"""

from __future__ import annotations

import datetime as _dt
import hashlib
import json
import re
from typing import Optional

import pandas as pd

from quant_studio import data as qdata, loader, metrics, paths
from quant_studio.engine import Config, Engine, Result

WARMUP_BARS = 400       # history before the start, for indicators (a 200-day average needs 200)


class ForwardError(RuntimeError):
    pass


def _now() -> pd.Timestamp:
    return pd.Timestamp.now(tz="UTC").tz_localize(None)


def record_id(strategy: str, data: dict) -> str:
    raw = f"{strategy}_{data.get('source', '')}_{data.get('symbol', '')}_{data.get('timeframe', '')}"
    return re.sub(r"[^A-Za-z0-9._-]+", "_", raw).strip("_")


def _path(rid: str):
    return paths.forward_dir() / f"{rid}.json"


def load(rid: str) -> Optional[dict]:
    p = _path(rid)
    return json.loads(p.read_text()) if p.is_file() else None


def _save(rec: dict) -> None:
    _path(rec["id"]).write_text(json.dumps(rec, indent=1, default=str))


def sha(code: str) -> str:
    return hashlib.sha256(code.encode()).hexdigest()[:16]


def start(code: str, data: dict, params: Optional[dict], config: dict, class_name: Optional[str] = None,
          filename: str = "<strategy>", replace: bool = False, now: Optional[pd.Timestamp] = None) -> dict:
    cls = loader.load_strategy(code, class_name, filename)
    spec = {k: data.get(k) for k in ("source", "symbol", "timeframe", "gateway", "exchange", "path") if data.get(k)}
    if spec.get("source") == "synthetic":
        raise ForwardError("a forward test needs real market data: synthetic prices are made up")
    if spec.get("timeframe", "1d") not in qdata.TIMEFRAMES:
        raise ForwardError(f"unknown timeframe {spec.get('timeframe')}")
    rid = record_id(cls.__name__, spec)
    if load(rid) and not replace:
        raise ForwardError(f"a forward test of {cls.__name__} on {spec.get('symbol')} already runs: "
                           "update it, or start over to replace it")
    merged = dict(cls.params)
    merged.update(params or {})
    rec = {"id": rid, "strategy": cls.__name__, "class_name": cls.__name__, "filename": filename,
           "started": str(now or _now()), "code": code, "code_sha": sha(code), "params": merged,
           "data": spec, "config": dict(config or {}), "history": []}
    _save(rec)
    return rec


def _complete(df: pd.DataFrame, timeframe: str, now: pd.Timestamp) -> pd.DataFrame:
    """Drop the last bar while it is still forming (its period has not ended)."""
    step = qdata.TIMEFRAMES[timeframe]
    while len(df) and df.index[-1] + step > now:
        df = df.iloc[:-1]
    return df


def update(rid: str, current_code: Optional[str] = None, now: Optional[pd.Timestamp] = None,
           bars: Optional[pd.DataFrame] = None, max_points: int = 4000) -> dict:
    rec = load(rid)
    if rec is None:
        raise ForwardError(f"no forward test called {rid}")
    now = now or _now()
    started = pd.Timestamp(rec["started"])
    spec = dict(rec["data"])
    tf = spec.get("timeframe", "1d")
    step = qdata.TIMEFRAMES[tf]
    if bars is None:
        src, sym = spec.pop("source"), spec.pop("symbol")
        spec.pop("timeframe", None)
        if spec.get("gateway"):
            from quant_studio import ibkr as _ib
            _ib.set_gateway(spec.pop("gateway"))
        bars = qdata.load(src, sym, tf, **spec)
    df = _complete(bars, tf, now)
    first_live = int((df.index + step > started).argmax()) if len(df) and (df.index[-1] + step > started) else len(df)
    lo = max(0, first_live - WARMUP_BARS)
    df = df.iloc[lo:]
    first_live -= lo
    cls = loader.load_strategy(rec["code"], rec["class_name"], rec["filename"])
    cfg_d = dict(rec["config"])
    cfg_d.setdefault("periods_per_year", qdata.PERIODS_PER_YEAR.get(tf, 252))
    cfg_d["close_at_end"] = False            # the open position stays open
    cfg = Config.from_dict(cfg_d)
    eng = Engine(df, cls, rec["params"], cfg)
    broker, strat = eng.broker, eng.strategy
    submit = broker.submit

    def gated(order):                        # decisions made before the start are not traded
        if strat.i >= first_live:
            submit(order)
    broker.submit = gated
    res = eng.run()
    out = res.to_json(max_points=max_points)
    live_eq = res.equity.iloc[first_live:] if first_live < len(res.equity) else res.equity.iloc[0:0]
    cap = cfg.capital
    if len(live_eq) >= 2:
        stats = metrics.compute(live_eq, res.trades, res.position.iloc[first_live:], cap, cfg.periods_per_year,
                                benchmark=df["close"].iloc[first_live:])
    else:
        stats = {"total_return_pct": 0.0, "trades": 0, "final_equity": cap}
    if "financing" in res.stats:
        stats["financing"] = res.stats["financing"]
    out["stats"] = stats
    pos = broker.position
    last_close = float(df["close"].iloc[-1]) if len(df) else None
    pending = [{"side": "buy" if o.side > 0 else "sell" if o.side < 0 else "close", "kind": o.kind,
                "qty": o.qty, "pct": o.pct, "sl": o.sl, "tp": o.tp, "tag": o.tag} for o in broker.pending]
    out["forward"] = {
        "id": rid, "started": rec["started"], "strategy": rec["strategy"], "data": rec["data"],
        "params": rec["params"], "bars_live": max(0, len(df) - first_live),
        "first_live_bar": str(df.index[first_live]) if first_live < len(df) else None,
        "last_bar": str(df.index[-1]) if len(df) else None, "last_close": last_close,
        "next_bar_opens": str(df.index[-1] + step) if len(df) else None,
        "position": {"qty": pos.qty, "avg_price": pos.avg_price if pos.qty else None,
                     "sl": pos.sl, "tp": pos.tp, "unrealised": (pos.qty * (last_close - pos.avg_price)
                                                                 if pos.qty and last_close else 0.0)},
        "pending": pending,
        "code_changed": current_code is not None and sha(current_code) != rec["code_sha"],
        "equity": float(res.equity.iloc[-1]) if len(res.equity) else cap,
    }
    out["strategy"], out["symbol"], out["timeframe"] = rec["strategy"], rec["data"].get("symbol"), tf
    entry = {"at": str(now), "last_bar": out["forward"]["last_bar"], "equity": round(out["forward"]["equity"], 2),
             "position": pos.qty}
    hist = rec.setdefault("history", [])
    if not hist or hist[-1].get("last_bar") != entry["last_bar"] or hist[-1].get("equity") != entry["equity"]:
        hist.append(entry)
        _save(rec)
    out["forward"]["history"] = hist[-200:]
    return out


def list_records() -> list:
    rows = []
    for p in sorted(paths.forward_dir().glob("*.json")):
        try:
            r = json.loads(p.read_text())
        except (OSError, ValueError):
            continue
        last = (r.get("history") or [{}])[-1]
        rows.append({"id": r["id"], "strategy": r["strategy"], "data": r["data"], "started": r["started"],
                     "last_bar": last.get("last_bar"), "equity": last.get("equity")})
    return rows


def remove(rid: str) -> bool:
    p = _path(rid)
    if p.is_file():
        p.unlink()
        return True
    return False
