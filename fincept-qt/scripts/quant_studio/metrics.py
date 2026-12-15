"""Performance statistics for an equity curve and its trades."""

from __future__ import annotations

import math
from typing import Dict, List, Optional

import numpy as np
import pandas as pd


def _f(x) -> Optional[float]:
    if x is None:
        return None
    try:
        x = float(x)
    except (TypeError, ValueError):
        return None
    return round(x, 6) if math.isfinite(x) else None


def max_drawdown(equity: np.ndarray) -> tuple:
    """(max drawdown as a negative fraction, longest drawdown in bars)."""
    if len(equity) == 0:
        return 0.0, 0
    peak = np.maximum.accumulate(equity)
    dd = equity / peak - 1
    longest = cur = 0
    for v in dd:
        cur = cur + 1 if v < 0 else 0
        longest = max(longest, cur)
    return float(dd.min()), longest


def compute(equity: pd.Series, trades: List[dict], position: Optional[pd.Series],
            capital: float, periods_per_year: int = 252,
            benchmark: Optional[pd.Series] = None) -> Dict[str, Optional[float]]:
    eq = equity.to_numpy(dtype=float)
    n = len(eq)
    out: Dict[str, Optional[float]] = {}
    if n == 0:
        return {"bars": 0}
    rets = np.diff(eq) / eq[:-1] if n > 1 else np.array([])
    rets = rets[np.isfinite(rets)]
    final = eq[-1]
    total = final / capital - 1
    years = n / periods_per_year
    cagr = (final / capital) ** (1 / years) - 1 if years > 0 and final > 0 else None
    vol = rets.std(ddof=1) * math.sqrt(periods_per_year) if len(rets) > 1 else None
    mean = rets.mean() if len(rets) else 0.0
    sd = rets.std(ddof=1) if len(rets) > 1 else 0.0
    sharpe = mean / sd * math.sqrt(periods_per_year) if sd > 0 else None
    downside = rets[rets < 0]
    dsd = math.sqrt((downside ** 2).sum() / len(rets)) if len(rets) and len(downside) else 0.0
    sortino = mean / dsd * math.sqrt(periods_per_year) if dsd > 0 else None
    mdd, dd_len = max_drawdown(eq)
    calmar = (cagr / abs(mdd)) if cagr is not None and mdd < 0 else None
    var95 = float(np.percentile(rets, 5)) if len(rets) >= 20 else None
    cvar95 = float(rets[rets <= var95].mean()) if var95 is not None and (rets <= var95).any() else None

    out.update({
        "start_equity": _f(capital), "final_equity": _f(final),
        "total_return_pct": _f(100 * total),
        "cagr_pct": _f(100 * cagr) if cagr is not None else None,
        "volatility_pct": _f(100 * vol) if vol is not None else None,
        "sharpe": _f(sharpe), "sortino": _f(sortino), "calmar": _f(calmar),
        "max_drawdown_pct": _f(100 * mdd), "max_drawdown_bars": dd_len,
        "var95_pct": _f(100 * var95) if var95 is not None else None,
        "cvar95_pct": _f(100 * cvar95) if cvar95 is not None else None,
        "bars": n,
    })
    if position is not None and len(position):
        out["time_in_market_pct"] = _f(100 * float((position.to_numpy() != 0).mean()))
    if benchmark is not None and len(benchmark) > 1:
        b = benchmark.to_numpy(dtype=float)
        out["buy_hold_return_pct"] = _f(100 * (b[-1] / b[0] - 1))
        br = np.diff(b) / b[:-1]
        if len(br) == len(np.diff(eq)) and len(br) > 2 and br.std() > 0:
            sr = np.diff(eq) / eq[:-1]
            cov = np.cov(sr, br)
            beta = cov[0, 1] / cov[1, 1] if cov[1, 1] > 0 else None
            out["beta"] = _f(beta)
            if beta is not None:
                alpha = (sr.mean() - beta * br.mean()) * periods_per_year
                out["alpha_pct"] = _f(100 * alpha)
    out.update(trade_stats(trades))
    return out


def trade_stats(trades: List[dict]) -> Dict[str, Optional[float]]:
    n = len(trades)
    if n == 0:
        return {"trades": 0, "win_rate_pct": None, "profit_factor": None, "expectancy": None,
                "avg_trade_pct": None, "best_trade_pct": None, "worst_trade_pct": None,
                "avg_bars_held": None, "max_consec_losses": 0}
    pnl = np.array([t["pnl"] for t in trades], dtype=float)
    rp = np.array([t["return_pct"] for t in trades], dtype=float)
    wins = pnl[pnl > 0]
    losses = pnl[pnl < 0]
    gross_loss = -losses.sum()
    streak = worst = 0
    for p in pnl:
        streak = streak + 1 if p < 0 else 0
        worst = max(worst, streak)
    return {
        "trades": n,
        "win_rate_pct": _f(100 * len(wins) / n),
        "profit_factor": _f(wins.sum() / gross_loss) if gross_loss > 0 else None,
        "expectancy": _f(pnl.mean()),
        "avg_win": _f(wins.mean()) if len(wins) else None,
        "avg_loss": _f(losses.mean()) if len(losses) else None,
        "avg_trade_pct": _f(rp.mean()),
        "best_trade_pct": _f(rp.max()),
        "worst_trade_pct": _f(rp.min()),
        "avg_bars_held": _f(np.mean([t["bars_held"] for t in trades])),
        "max_consec_losses": worst,
        "total_commission": _f(sum(t["commission"] for t in trades)),
        "long_trades": sum(1 for t in trades if t["side"] == "long"),
        "short_trades": sum(1 for t in trades if t["side"] == "short"),
    }
