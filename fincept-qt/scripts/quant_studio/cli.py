"""Command protocol between Fincept Terminal and Quant Studio.

The terminal runs ``quant_studio_cli.py`` with one JSON request on stdin::

    {"cmd": "backtest", "code": "...", "data": {...}, "config": {...}, "params": {...}}

and reads one JSON object from stdout (``{"ok": true, ...}`` or
``{"ok": false, "error": "..."}``). ``live`` instead streams one JSON event
per line until it is stopped. Progress goes to stderr as ``PROGRESS <done>/<total>``.

Anything the user's code prints is sent to stderr so it can never corrupt
the JSON on stdout.
"""

from __future__ import annotations

import json
import math
import sys
import traceback
from typing import Any, Dict

from quant_studio import analysis, data as qdata, indicators, loader, paths
from quant_studio.engine import Config, run_backtest

_REAL_STDOUT = sys.stdout


def _clean(o: Any) -> Any:
    if isinstance(o, float):
        return o if math.isfinite(o) else None
    if isinstance(o, dict):
        return {str(k): _clean(v) for k, v in o.items()}
    if isinstance(o, (list, tuple)):
        return [_clean(v) for v in o]
    if hasattr(o, "item") and callable(o.item):   # numpy scalars
        try:
            return _clean(o.item())
        except (TypeError, ValueError):
            pass
    return o


def _out(obj: dict) -> None:
    _REAL_STDOUT.write(json.dumps(_clean(obj), default=str))
    _REAL_STDOUT.write("\n")
    _REAL_STDOUT.flush()


def _progress(done: int, total: int) -> None:
    sys.stderr.write(f"PROGRESS {done}/{total}\n")
    sys.stderr.flush()


def _bars(req: dict):
    d = dict(req.get("data") or {})
    source = d.pop("source", "synthetic")
    symbol = d.pop("symbol", "DEMO")
    timeframe = d.pop("timeframe", "1d")
    start = d.pop("start", None) or None
    end = d.pop("end", None) or None
    df = qdata.load(source, symbol, timeframe, start, end, **{k: v for k, v in d.items() if v not in (None, "")})
    return df, timeframe


def _config(req: dict, timeframe: str) -> Config:
    cfg = dict(req.get("config") or {})
    cfg.setdefault("periods_per_year", qdata.PERIODS_PER_YEAR.get(timeframe, 252))
    return Config.from_dict(cfg)


def _strategy(req: dict):
    if req.get("path") and not req.get("code"):
        return loader.load_strategy_file(req["path"], req.get("class_name"))
    return loader.load_strategy(req.get("code", ""), req.get("class_name"), req.get("filename", "<strategy>"))


# ── commands ─────────────────────────────────────────────────────────────────

def cmd_workspace(req: dict) -> dict:
    root = paths.ensure_workspace()
    errors = loader.ensure_user_indicators()
    return {
        "root": str(root),
        "strategies_dir": str(paths.strategies_dir()),
        "indicators_dir": str(paths.indicators_dir()),
        "data_dir": str(paths.data_dir()),
        "strategies": sorted(p.name for p in paths.strategies_dir().glob("*.py")),
        "indicator_files": sorted(p.name for p in paths.indicators_dir().glob("*.py")),
        "indicators": indicators.describe_all(),
        "indicator_errors": errors,
        "library": qdata.library_index(),
        "sources": qdata.SOURCE_INFO,
        "timeframes": list(qdata.TIMEFRAMES),
        "objectives": list(analysis.OBJECTIVES),
        "templates": {
            "strategies": sorted(p.name for p in (paths.TEMPLATES / "strategies").glob("*.py")),
            "indicators": sorted(p.name for p in (paths.TEMPLATES / "indicators").glob("*.py")),
        },
    }


def cmd_backtest(req: dict) -> dict:
    cls = _strategy(req)
    df, tf = _bars(req)
    res = run_backtest(df, cls, req.get("params"), _config(req, tf))
    out = res.to_json(max_points=int(req.get("max_points", 4000)))
    out["strategy"] = cls.__name__
    out["symbol"] = (req.get("data") or {}).get("symbol")
    out["timeframe"] = tf
    if req.get("save_run"):
        import datetime as _dt
        name = f"{_dt.datetime.now(_dt.timezone.utc):%Y%m%d_%H%M%S}_{cls.__name__}.json"
        (paths.runs_dir() / name).write_text(json.dumps(_clean(out), default=str))
        out["saved_as"] = name
    return out


def cmd_optimize(req: dict) -> dict:
    cls = _strategy(req)
    df, tf = _bars(req)
    return analysis.optimize(df, cls, req.get("grid") or {}, _config(req, tf),
                             req.get("objective", "sharpe"), int(req.get("min_trades", 1)),
                             req.get("params"), _progress)


def cmd_walkforward(req: dict) -> dict:
    cls = _strategy(req)
    df, tf = _bars(req)
    return analysis.walk_forward(df, cls, int(req.get("folds", 5)), float(req.get("train_frac", 0.7)),
                                 bool(req.get("anchored", False)), req.get("grid") or None,
                                 req.get("objective", "sharpe"), req.get("params"), _config(req, tf),
                                 int(req.get("min_trades", 1)), int(req.get("warmup_bars", 200)), _progress)


def cmd_montecarlo(req: dict) -> dict:
    cls = _strategy(req)
    df, tf = _bars(req)
    cfg = _config(req, tf)
    res = run_backtest(df, cls, req.get("params"), cfg)
    mc = analysis.monte_carlo(res.trades, cfg.capital, int(req.get("runs", 1000)),
                              req.get("method", "bootstrap"), req.get("seed", 7),
                              float(req.get("ruin_pct", 50.0)))
    mc["backtest_stats"] = res.stats
    return mc


def cmd_indicator(req: dict) -> dict:
    """Compute indicators over bars. With ``code`` (a custom indicator file),
    run it first and compute every indicator it registers."""
    loader.ensure_user_indicators()
    df, _ = _bars(req)
    names = list(req.get("names") or [])
    if req.get("code"):
        before = {k: id(v.func) for k, v in indicators.REGISTRY.items()}
        ns: Dict[str, Any] = {"__name__": "qs_preview"}
        fname = req.get("filename", "<indicator>")
        import linecache
        linecache.cache[fname] = (len(req["code"]), None, req["code"].splitlines(True), fname)
        exec(compile(req["code"], fname, "exec"), ns)  # noqa: S102 - the user's own indicator code
        names += [k for k, v in indicators.REGISTRY.items() if before.get(k) != id(v.func)]
    if not names:
        raise ValueError("no indicator to compute (pass names, or code that uses @indicator)")
    params = req.get("params") or {}
    max_points = int(req.get("max_points", 3000))
    tail = df.iloc[-max_points:]
    series = []
    for name in names:
        spec = indicators.get(name)
        out = indicators.compute(name, df, **(params.get(name) or {}))
        frame = out.to_frame(name) if not hasattr(out, "columns") else out.add_prefix(f"{name}.")
        frame = frame.reindex(df.index).iloc[-max_points:]
        for col in frame.columns:
            series.append({"name": col, "overlay": spec.overlay,
                           "values": [None if not math.isfinite(v) else round(float(v), 6)
                                      for v in frame[col].astype(float)]})
    return {
        "computed": names,
        "series": {
            "t": [int(t.value // 1_000_000) for t in tail.index],
            "open": tail["open"].round(6).tolist(), "high": tail["high"].round(6).tolist(),
            "low": tail["low"].round(6).tolist(), "close": tail["close"].round(6).tolist(),
            "indicators": series,
        },
    }


def cmd_import(req: dict) -> dict:
    df, tf = _bars(req)
    sym = (req.get("data") or {}).get("symbol", "DATA")
    path = qdata.save_to_library(df, sym, tf)
    return {"file": str(path), "bars": len(df), "first": str(df.index[0]), "last": str(df.index[-1])}


def cmd_inspect(req: dict) -> dict:
    """Class name, declared params and docstring of the strategy in ``code``."""
    cls = _strategy(req)
    import inspect as _inspect
    return {"strategy": cls.__name__, "params": dict(cls.params),
            "doc": (_inspect.getdoc(cls) or "").split("\n")[0]}


def cmd_live(req: dict) -> dict:
    from quant_studio.live import LiveSession

    def emit(ev: dict) -> None:
        _out(ev)

    cls = _strategy(req)
    d = req.get("data") or {}
    tf = d.get("timeframe", "1m")
    if d.get("gateway"):
        from quant_studio import ibkr as _ib
        _ib.set_gateway(d["gateway"])
    sess = LiveSession(cls, d.get("source", "synthetic"), d.get("symbol", "DEMO"), tf,
                       req.get("params"), _config(req, tf), int(req.get("warmup_bars", 300)),
                       emit=emit, tick_speed=float(req.get("tick_speed", 0.25)),
                       execution=str(req.get("execution", "paper")), exchange=d.get("exchange") or None)
    sess.run(req.get("max_bars"), req.get("max_seconds"))
    return {}


def cmd_forward_start(req: dict) -> dict:
    """Lock the strategy, parameters, instrument and costs; start paper trading from now."""
    from quant_studio import forward
    d = dict(req.get("data") or {})
    d.pop("start", None)
    d.pop("end", None)
    try:
        rec = forward.start(req.get("code", ""), d, req.get("params"), req.get("config") or {},
                            req.get("class_name"), req.get("filename", "<strategy>"), bool(req.get("replace")))
    except forward.ForwardError as exc:
        raise qdata.DataError(str(exc)) from exc
    return forward.update(rec["id"], req.get("code"))


def cmd_forward_update(req: dict) -> dict:
    """Replay a forward test over the bars completed since it started."""
    from quant_studio import forward
    rid = req.get("id")
    if not rid:
        cls = _strategy(req)
        d = {k: v for k, v in (req.get("data") or {}).items() if k in ("source", "symbol", "timeframe", "gateway", "exchange", "path") and v}
        rid = forward.record_id(cls.__name__, d)
    if forward.load(rid) is None:
        return {"exists": False, "id": rid}
    try:
        out = forward.update(rid, req.get("code"))
    except forward.ForwardError as exc:
        raise qdata.DataError(str(exc)) from exc
    out["exists"] = True
    return out


def cmd_forward_list(req: dict) -> dict:
    from quant_studio import forward
    return {"tests": forward.list_records()}


def cmd_forward_remove(req: dict) -> dict:
    from quant_studio import forward
    return {"removed": forward.remove(req.get("id", ""))}


def cmd_ibkr_resolve(req: dict) -> dict:
    """{symbol, exchange?, gateway?} -> the IBKR contract (conid, EXCHANGE:SYMBOL:CONID)."""
    from quant_studio import ibkr as _ib
    try:
        _ib.set_gateway(req.get("gateway"))
        return _ib.resolve(req.get("symbol", ""), req.get("exchange") or None)
    except _ib.IBKRError as exc:
        raise qdata.DataError(str(exc)) from exc


COMMANDS = {
    "workspace": cmd_workspace, "backtest": cmd_backtest, "optimize": cmd_optimize,
    "walkforward": cmd_walkforward, "montecarlo": cmd_montecarlo, "indicator": cmd_indicator,
    "import": cmd_import, "live": cmd_live, "inspect": cmd_inspect, "ibkr_resolve": cmd_ibkr_resolve,
    "forward_start": cmd_forward_start, "forward_update": cmd_forward_update,
    "forward_list": cmd_forward_list, "forward_remove": cmd_forward_remove,
}


def main(argv=None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    raw = sys.stdin.read() if not argv or argv[0] == "-" else open(argv[0], encoding="utf-8").read()
    sys.stdout = sys.stderr            # user prints never reach the JSON channel
    try:
        req = json.loads(raw or "{}")
        cmd = req.get("cmd", "")
        if cmd not in COMMANDS:
            raise ValueError(f"unknown cmd '{cmd}' (known: {', '.join(COMMANDS)})")
        result = COMMANDS[cmd](req)
        if cmd != "live":
            _out({"ok": True, "cmd": cmd, **result})
        return 0
    except Exception as exc:  # noqa: BLE001 - everything becomes a JSON error
        tb = traceback.format_exc(limit=6)
        sys.stderr.write(tb)
        # data problems (no gateway, unknown symbol, missing key) are user-facing as they are
        msg = str(exc) if isinstance(exc, qdata.DataError) else f"{type(exc).__name__}: {exc}"
        _out({"ok": False, "error": msg, "traceback": tb})
        return 1
    finally:
        sys.stdout = _REAL_STDOUT


if __name__ == "__main__":
    sys.exit(main())
