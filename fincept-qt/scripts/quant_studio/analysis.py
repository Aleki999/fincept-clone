"""Robustness tools: parameter optimisation, walk-forward analysis, Monte Carlo."""

from __future__ import annotations

import itertools
import math
from typing import Any, Callable, Dict, Iterable, List, Optional, Type

import numpy as np
import pandas as pd

from quant_studio.engine import Config, Engine, run_backtest
from quant_studio.metrics import max_drawdown
from quant_studio.strategy import Strategy

MAX_COMBOS = 2000

OBJECTIVES = {
    "sharpe": lambda s: s.get("sharpe"),
    "sortino": lambda s: s.get("sortino"),
    "total_return": lambda s: s.get("total_return_pct"),
    "cagr": lambda s: s.get("cagr_pct"),
    "calmar": lambda s: s.get("calmar"),
    "profit_factor": lambda s: s.get("profit_factor"),
    "return_over_dd": lambda s: (s["total_return_pct"] / abs(s["max_drawdown_pct"])
                                 if s.get("max_drawdown_pct") else s.get("total_return_pct")),
}


def expand_grid(grid: Dict[str, Any]) -> List[Dict[str, Any]]:
    """``{"fast": [5, 10], "slow": {"start": 20, "stop": 60, "step": 10}}`` -> list of dicts."""
    keys, values = [], []
    for k, v in grid.items():
        if isinstance(v, dict):
            start, stop = float(v["start"]), float(v["stop"])
            step = float(v.get("step", 1))
            vals = list(np.arange(start, stop + step / 2, step))
            if all(float(x).is_integer() for x in (start, stop, step)):
                vals = [int(round(x)) for x in vals]
            else:
                vals = [round(float(x), 10) for x in vals]
        elif isinstance(v, (list, tuple)):
            vals = list(v)
        else:
            vals = [v]
        keys.append(k)
        values.append(vals)
    combos = [dict(zip(keys, c)) for c in itertools.product(*values)]
    if len(combos) > MAX_COMBOS:
        raise ValueError(f"{len(combos)} parameter combinations (limit {MAX_COMBOS}); narrow the grid")
    return combos


def _score(stats: dict, objective: str, min_trades: int) -> float:
    if (stats.get("trades") or 0) < min_trades:
        return -math.inf
    v = OBJECTIVES[objective](stats)
    return float(v) if v is not None and math.isfinite(v) else -math.inf


def optimize(data: pd.DataFrame, strategy_cls: Type[Strategy], grid: Dict[str, Any],
             config: Optional[Config] = None, objective: str = "sharpe", min_trades: int = 1,
             base_params: Optional[dict] = None,
             progress: Optional[Callable[[int, int], None]] = None) -> dict:
    if objective not in OBJECTIVES:
        raise ValueError(f"unknown objective '{objective}' (known: {', '.join(OBJECTIVES)})")
    combos = expand_grid(grid)
    rows = []
    for k, combo in enumerate(combos):
        params = dict(base_params or {}, **combo)
        try:
            res = run_backtest(data, strategy_cls, params, config)
            st = res.stats
            rows.append({"params": combo, "score": _score(st, objective, min_trades),
                         "stats": {k2: st.get(k2) for k2 in ("total_return_pct", "sharpe", "sortino",
                                                             "max_drawdown_pct", "trades", "win_rate_pct",
                                                             "profit_factor", "calmar")}})
        except Exception as exc:  # noqa: BLE001 - one bad combo should not stop the sweep
            rows.append({"params": combo, "score": -math.inf, "error": f"{type(exc).__name__}: {exc}"})
        if progress:
            progress(k + 1, len(combos))
    rows.sort(key=lambda r: r["score"], reverse=True)
    for r in rows:
        if not math.isfinite(r["score"]):
            r["score"] = None
    best = rows[0] if rows and rows[0]["score"] is not None else None
    return {"objective": objective, "combinations": len(combos),
            "best": best, "results": rows[:500]}


def walk_forward(data: pd.DataFrame, strategy_cls: Type[Strategy], folds: int = 5,
                 train_frac: float = 0.7, anchored: bool = False,
                 grid: Optional[Dict[str, Any]] = None, objective: str = "sharpe",
                 params: Optional[dict] = None, config: Optional[Config] = None,
                 min_trades: int = 1, warmup_bars: int = 200,
                 progress: Optional[Callable[[int, int], None]] = None) -> dict:
    """Split the history into ``folds`` windows; optimise in-sample, test out-of-sample.

    Each window is ``train_frac`` in-sample followed by out-of-sample. With
    ``anchored`` the in-sample part always starts at the first bar. Without a
    ``grid`` the fixed ``params`` are simply tested on every OOS slice, which
    shows how stable the strategy is over time. OOS slices are run with up to
    ``warmup_bars`` of preceding history so indicators are warm, and only the
    OOS part is scored.
    """
    cfg = config or Config()
    n = len(data)
    if folds < 1:
        raise ValueError("folds must be >= 1")
    window = n // folds if not anchored else n
    oos_len = int((n // folds) * (1 - train_frac)) if not anchored else n // (folds + 1)
    if oos_len < 10:
        raise ValueError("not enough bars for that many folds")
    results = []
    capital = cfg.capital
    stitched: List[float] = []
    stitched_t: List[int] = []
    for f in range(folds):
        if anchored:
            oos_end = n - (folds - 1 - f) * oos_len
            oos_start = oos_end - oos_len
            is_start = 0
        else:
            is_start = f * window
            oos_end = min(n, is_start + window)
            oos_start = oos_end - oos_len
        is_data = data.iloc[is_start:oos_start]
        chosen = dict(params or {})
        is_stats = None
        if grid:
            opt = optimize(is_data, strategy_cls, grid, cfg, objective, min_trades, params)
            if opt["best"]:
                chosen.update(opt["best"]["params"])
                is_stats = opt["best"]["stats"]
        else:
            is_stats = run_backtest(is_data, strategy_cls, chosen, cfg).stats
        warm = max(0, oos_start - warmup_bars)
        oos_data = data.iloc[warm:oos_end]
        fold_cfg = Config(**{**cfg.__dict__, "capital": capital})
        eng = Engine(oos_data, strategy_cls, chosen, fold_cfg)
        # Run, then keep only OOS bars. Warm-up bars trade too, so reset the
        # broker at the OOS boundary to start the slice flat with full capital.
        eng.strategy.init()
        boundary = oos_start - warm
        for i in range(len(oos_data)):
            if i == boundary:
                from quant_studio.engine import Broker
                eng.broker = Broker(fold_cfg)
                eng.broker.strategy = eng.strategy
                eng.strategy._broker = eng.broker
                eng.equity, eng.position_series = [], []
            eng.step(i)
        b = eng.broker
        if b.position.qty:
            b._fill(-b.position.qty, oos_data["close"].iloc[-1], oos_data.index[-1], len(oos_data) - 1, "end_of_fold")
            eng.equity[-1] = b.mark(oos_data["close"].iloc[-1])
        from quant_studio import metrics
        idx = oos_data.index[boundary:]
        eq = pd.Series(eng.equity, index=idx)
        pos = pd.Series(eng.position_series, index=idx)
        oos_stats = metrics.compute(eq, b.trades, pos, capital, cfg.periods_per_year,
                                    benchmark=oos_data["close"].iloc[boundary:])
        capital = float(eq.iloc[-1])
        stitched += [round(v, 4) for v in eq.tolist()]
        stitched_t += [int(t.value // 1_000_000) for t in idx]
        results.append({
            "fold": f + 1,
            "is_start": str(data.index[is_start]), "is_end": str(data.index[oos_start - 1]),
            "oos_start": str(data.index[oos_start]), "oos_end": str(data.index[oos_end - 1]),
            "params": chosen, "is_stats": is_stats,
            "oos_stats": {k: oos_stats.get(k) for k in ("total_return_pct", "sharpe", "max_drawdown_pct",
                                                        "trades", "win_rate_pct", "profit_factor")},
        })
        if progress:
            progress(f + 1, folds)
    eq_arr = np.array(stitched)
    mdd, _ = max_drawdown(eq_arr) if len(eq_arr) else (0.0, 0)
    oos_ret = [r["oos_stats"]["total_return_pct"] or 0.0 for r in results]
    is_sharpes = [(r["is_stats"] or {}).get("sharpe") for r in results]
    oos_sharpes = [r["oos_stats"].get("sharpe") for r in results]
    pairs = [(a, b) for a, b in zip(is_sharpes, oos_sharpes) if a and b is not None and a > 0]
    efficiency = float(np.mean([b / a for a, b in pairs])) if pairs else None
    return {
        "folds": results, "anchored": anchored, "objective": objective if grid else None,
        "summary": {
            "oos_total_return_pct": round(100 * (eq_arr[-1] / cfg.capital - 1), 4) if len(eq_arr) else None,
            "oos_max_drawdown_pct": round(100 * mdd, 4),
            "profitable_folds": sum(1 for r in oos_ret if r > 0), "folds": len(results),
            "walk_forward_efficiency": round(efficiency, 4) if efficiency is not None else None,
        },
        "oos_equity": {"t": stitched_t, "equity": stitched},
    }


def monte_carlo(trades: List[dict], capital: float, runs: int = 1000, method: str = "bootstrap",
                seed: Optional[int] = 7, ruin_pct: float = 50.0) -> dict:
    """Resample the trade sequence to see the spread of outcomes.

    ``bootstrap`` draws trades with replacement; ``shuffle`` reorders the
    actual trades (same final return, different path / drawdown).
    Each trade compounds equity by its percentage return, which assumes every
    trade used the whole account (the default sizing). For strategies that
    size smaller, treat the result as an upper bound on dispersion.
    """
    if not trades:
        raise ValueError("no trades to resample")
    rets = np.array([t["return_pct"] for t in trades], dtype=float) / 100.0
    rng = np.random.default_rng(seed)
    n = len(rets)
    finals, mdds = np.empty(runs), np.empty(runs)
    paths_keep = []
    for r in range(runs):
        sample = rng.choice(rets, size=n, replace=True) if method == "bootstrap" else rng.permutation(rets)
        path = capital * np.cumprod(1 + sample)
        path = np.concatenate([[capital], path])
        finals[r] = path[-1]
        mdds[r], _ = max_drawdown(path)
        if r < 100:
            paths_keep.append([round(float(x), 2) for x in path])
    pct = lambda a, q: round(float(np.percentile(a, q)), 4)  # noqa: E731
    ret = 100 * (finals / capital - 1)
    dd = 100 * mdds
    lo, hi = float(ret.min()), float(ret.max())
    if hi - lo < 1e-9 * max(1.0, abs(hi)):      # shuffle: every path ends at the same return
        lo, hi = lo - 0.5, hi + 0.5
    hist_counts, hist_edges = np.histogram(ret, bins=40, range=(lo, hi))
    return {
        "runs": runs, "trades": n, "method": method,
        "return_pct": {"p5": pct(ret, 5), "p25": pct(ret, 25), "p50": pct(ret, 50),
                       "p75": pct(ret, 75), "p95": pct(ret, 95), "mean": round(float(ret.mean()), 4)},
        "max_drawdown_pct": {"p5": pct(dd, 5), "p50": pct(dd, 50), "p95": pct(dd, 95), "worst": round(float(dd.min()), 4)},
        "prob_loss_pct": round(100 * float((finals < capital).mean()), 2),
        "prob_ruin_pct": round(100 * float((dd <= -ruin_pct).mean()), 2),
        "ruin_threshold_pct": ruin_pct,
        "histogram": {"counts": hist_counts.tolist(), "edges": [round(float(e), 4) for e in hist_edges]},
        "paths": paths_keep,
    }
