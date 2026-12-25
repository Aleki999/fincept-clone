"""Tests for Quant Studio. Run: python -m pytest scripts/quant_studio/tests -q"""

import json
import math
import os
import subprocess
import sys
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

SCRIPTS = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(SCRIPTS))

from quant_studio import Config, Strategy, run_backtest, ta  # noqa: E402
from quant_studio import analysis, data as qdata, indicators, metrics, paths  # noqa: E402
from quant_studio.loader import StrategyLoadError, load_strategy  # noqa: E402
from quant_studio.strategy import LookaheadError  # noqa: E402

NO_COST = Config(capital=10_000, commission_pct=0.0, slippage_bps=0.0)


def frame(closes, opens=None, highs=None, lows=None):
    closes = np.asarray(closes, dtype=float)
    opens = closes if opens is None else np.asarray(opens, dtype=float)
    highs = np.maximum(opens, closes) if highs is None else np.asarray(highs, dtype=float)
    lows = np.minimum(opens, closes) if lows is None else np.asarray(lows, dtype=float)
    idx = pd.date_range("2024-01-01", periods=len(closes), freq="D")
    return pd.DataFrame({"open": opens, "high": highs, "low": lows, "close": closes,
                         "volume": np.ones(len(closes))}, index=idx)


class BuyOnBar(Strategy):
    params = {"entry": 1, "exit": None, "size": None, "sl": None, "tp": None}

    def next(self):
        if self.i == self.p.entry:
            self.buy(size=self.p.size, sl=self.p.sl, tp=self.p.tp)
        if self.p.exit is not None and self.i == self.p.exit:
            self.exit()


# ── engine ───────────────────────────────────────────────────────────────────

def test_market_order_fills_at_next_open():
    df = frame([10, 11, 12, 13, 14], opens=[10, 10.5, 11.5, 12.5, 13.5])
    res = run_backtest(df, BuyOnBar, {"entry": 1, "exit": 3, "size": 100}, NO_COST)
    entry, exit_ = res.fills
    assert entry["bar"] == 2 and entry["price"] == pytest.approx(11.5)
    assert exit_["bar"] == 4 and exit_["price"] == pytest.approx(13.5)
    assert res.trades[0]["pnl"] == pytest.approx(200.0)
    assert res.stats["final_equity"] == pytest.approx(10_200.0)


def test_commission_and_slippage():
    cfg = Config(capital=10_000, commission_pct=0.001, commission_fixed=1.0, slippage_bps=10)
    df = frame([10, 10, 10, 10, 10])
    res = run_backtest(df, BuyOnBar, {"entry": 0, "exit": 2, "size": 100}, cfg)
    buy_px = 10 * 1.001
    sell_px = 10 * 0.999
    comm = 100 * buy_px * 0.001 + 1 + 100 * sell_px * 0.001 + 1
    expected = (sell_px - buy_px) * 100 - comm
    assert res.trades[0]["pnl"] == pytest.approx(expected)
    assert res.stats["final_equity"] == pytest.approx(10_000 + expected)


def test_default_size_uses_equity_and_is_affordable():
    cfg = Config(capital=10_000, commission_pct=0.001, slippage_bps=5)
    df = frame([50] * 6)
    res = run_backtest(df, BuyOnBar, {"entry": 0}, cfg)
    f = res.fills[0]
    assert f["qty"] * f["price"] + f["commission"] <= 10_000 + 1e-6
    assert f["qty"] * f["price"] > 9_900


def test_stop_loss_fills_at_level_and_gaps_at_open():
    # long at 100; bar 3 trades through 95 intrabar -> filled at 95
    df = frame([100, 100, 100, 97, 97], opens=[100, 100, 100, 99, 97], lows=[99, 99, 99, 94, 96])
    res = run_backtest(df, BuyOnBar, {"entry": 1, "size": 10, "sl": 95}, NO_COST)
    t = res.trades[0]
    assert t["exit_reason"] == "stop_loss" and t["exit_price"] == pytest.approx(95)
    # gap: bar 3 opens at 90, below the stop -> filled at the open
    df2 = frame([100, 100, 100, 91, 91], opens=[100, 100, 100, 90, 91], lows=[99, 99, 99, 89, 90])
    t2 = run_backtest(df2, BuyOnBar, {"entry": 1, "size": 10, "sl": 95}, NO_COST).trades[0]
    assert t2["exit_price"] == pytest.approx(90)


def test_take_profit_and_stop_same_bar_assumes_stop():
    df = frame([100, 100, 100, 100, 100], opens=[100] * 5, highs=[100, 100, 100, 120, 100],
               lows=[100, 100, 100, 80, 100])
    t = run_backtest(df, BuyOnBar, {"entry": 1, "size": 1, "sl": 90, "tp": 110}, NO_COST).trades[0]
    assert t["exit_reason"] == "stop_loss"


def test_reverse_from_long_to_short():
    class Flip(Strategy):
        def next(self):
            if self.i == 0:
                self.buy(size=10)
            if self.i == 2:
                self.sell(size=10)

    df = frame([10, 11, 12, 13, 12, 11], opens=[10, 10, 11, 12, 13, 12])
    res = run_backtest(df, Flip, None, NO_COST)
    long_t, short_t = res.trades
    assert long_t["side"] == "long" and long_t["pnl"] == pytest.approx((12 - 10) * 10)
    assert short_t["side"] == "short" and short_t["exit_reason"] == "end_of_data"
    assert short_t["pnl"] == pytest.approx((12 - 11) * 10)


def test_bare_buy_does_not_pyramid():
    class Spam(Strategy):
        def next(self):
            self.buy()

    res = run_backtest(frame([10] * 10), Spam, None, NO_COST)
    assert len([f for f in res.fills if f["reason"] == "entry"]) == 1


def test_no_shorts_when_disabled():
    class Short(Strategy):
        def next(self):
            if self.i == 1:
                self.sell(size=5)

    cfg = Config(capital=10_000, commission_pct=0, slippage_bps=0, allow_short=False)
    assert run_backtest(frame([10] * 5), Short, None, cfg).fills == []


def test_lines_cannot_read_the_future():
    seen = []

    class Peek(Strategy):
        def init(self):
            self.s = self.I(ta.sma, self.data.close, 2)

        def next(self):
            seen.append((self.close[0], self.close[1]))
            if self.i == 3:
                with pytest.raises(LookaheadError):
                    _ = self.close[-1]
                assert len(self.close.values) == 4

    run_backtest(frame([1, 2, 3, 4, 5]), Peek, None, NO_COST)
    assert seen[2] == (3.0, 2.0)
    assert math.isnan(seen[0][1])


def test_unknown_param_rejected():
    with pytest.raises(ValueError):
        run_backtest(frame([1, 2, 3]), BuyOnBar, {"nope": 1}, NO_COST)


# ── indicators ───────────────────────────────────────────────────────────────

def test_sma_ema_rsi_values():
    s = pd.Series([1, 2, 3, 4, 5, 6, 7, 8, 9, 10], dtype=float)
    assert ta.sma(s, 3).iloc[-1] == pytest.approx(9.0)
    assert math.isnan(ta.sma(s, 3).iloc[1])
    assert ta.rsi(s, 3).iloc[-1] == pytest.approx(100.0)   # only gains
    e = ta.ema(s, 3)
    assert e.iloc[-1] < 10 and e.iloc[-1] > 8


def test_indicators_are_causal():
    df = qdata.synthetic("CAUSAL", "1d", bars=400)
    for spec in indicators.describe_all():
        name = spec["name"]
        full = indicators.compute(name, df)
        cut = indicators.compute(name, df.iloc[:300])
        a = full.iloc[:300] if hasattr(full, "iloc") else full[:300]
        pd.testing.assert_frame_equal(pd.DataFrame(a).reset_index(drop=True),
                                      pd.DataFrame(cut).reset_index(drop=True),
                                      check_exact=False, rtol=1e-9, obj=name)


def test_crossover():
    a = pd.Series([1, 2, 3, 2, 1], dtype=float)
    b = pd.Series([2, 2, 2, 2, 2], dtype=float)
    assert indicators.crossover(a, b).tolist() == [False, False, True, False, False]
    assert indicators.crossunder(a, b).tolist() == [False, False, False, False, True]


def test_user_indicator_loading(tmp_path):
    (tmp_path / "good.py").write_text(
        "from quant_studio import indicator\n"
        "@indicator('double_close')\n"
        "def double_close(close, k=2):\n    return close * k\n")
    (tmp_path / "bad.py").write_text("raise RuntimeError('boom')\n")
    errs = indicators.load_user_indicators(tmp_path)
    assert any("bad.py" in e for e in errs)
    assert indicators.get("double_close").source == "good.py"
    out = indicators.compute("double_close", frame([1, 2, 3]), k=3)
    assert out.tolist() == [3, 6, 9]


# ── loader / data / metrics ──────────────────────────────────────────────────

def test_load_strategy_from_code():
    cls = load_strategy("from quant_studio import Strategy\nclass A(Strategy):\n  pass\n")
    assert cls.__name__ == "A"
    with pytest.raises(StrategyLoadError):
        load_strategy("x = 1\n")
    with pytest.raises(StrategyLoadError):
        load_strategy("class (:\n")


def test_normalize_and_clip():
    raw = pd.DataFrame({"Date": ["2024-01-02", "2024-01-01", "2024-01-03"],
                        "Open": [1, 2, 3], "High": [1, 2, 3], "Low": [1, 2, 3], "Close": [1, 2, 3]})
    df = qdata.normalize(raw)
    assert list(df.columns) == qdata.COLUMNS
    assert df.index.is_monotonic_increasing and df["volume"].eq(0).all()
    assert len(qdata._clip(df, "2024-01-02", "2024-01-02")) == 1


def test_bar_builder():
    b = qdata.BarBuilder("1m")
    t0 = pd.Timestamp("2024-01-01 09:30:00")
    assert b.add({"ts": t0, "price": 10}) is None
    assert b.add({"ts": t0 + pd.Timedelta(seconds=30), "price": 12}) is None
    bar = b.add({"ts": t0 + pd.Timedelta(seconds=61), "price": 11})
    assert bar.name == t0 and bar["high"] == 12 and bar["close"] == 12 and bar["open"] == 10


def test_max_drawdown():
    mdd, length = metrics.max_drawdown(np.array([100, 120, 90, 95, 130]))
    assert mdd == pytest.approx(-0.25) and length == 2


# ── analysis ─────────────────────────────────────────────────────────────────

SMA = """
from quant_studio import Strategy, ta
class X(Strategy):
    params = {"fast": 10, "slow": 30}
    def init(self):
        self.f = self.I(ta.sma, self.data.close, self.p.fast)
        self.s = self.I(ta.sma, self.data.close, self.p.slow)
    def next(self):
        if self.crossed_above(self.f, self.s): self.buy()
        elif self.crossed_below(self.f, self.s): self.exit()
"""


def test_optimize_grid_and_ranking():
    cls = load_strategy(SMA)
    df = qdata.synthetic("OPT", "1d", bars=600)
    out = analysis.optimize(df, cls, {"fast": [5, 10], "slow": {"start": 20, "stop": 40, "step": 10}})
    assert out["combinations"] == 6
    scores = [r["score"] for r in out["results"] if r["score"] is not None]
    assert scores == sorted(scores, reverse=True)


def test_walk_forward_shapes():
    cls = load_strategy(SMA)
    df = qdata.synthetic("WF", "1d", bars=1000)
    out = analysis.walk_forward(df, cls, folds=3, grid={"fast": [5, 10]})
    assert len(out["folds"]) == 3
    oos_starts = [pd.Timestamp(f["oos_start"]) for f in out["folds"]]
    assert oos_starts == sorted(oos_starts)
    for f in out["folds"]:
        assert pd.Timestamp(f["is_end"]) < pd.Timestamp(f["oos_start"])
    assert len(out["oos_equity"]["t"]) == len(out["oos_equity"]["equity"])


def test_monte_carlo_shuffle_keeps_final_return():
    trades = [{"return_pct": r} for r in (5, -2, 3, -1, 4)]
    mc = analysis.monte_carlo(trades, 1000, runs=50, method="shuffle")
    expected = 100 * (np.prod([1.05, 0.98, 1.03, 0.99, 1.04]) - 1)
    assert mc["return_pct"]["p5"] == pytest.approx(expected, abs=1e-3)
    assert mc["return_pct"]["p95"] == pytest.approx(expected, abs=1e-3)


# ── CLI protocol ─────────────────────────────────────────────────────────────

def _cli(req, tmp_path):
    env = dict(os.environ, QUANT_STUDIO_HOME=str(tmp_path))
    p = subprocess.run([sys.executable, str(SCRIPTS / "quant_studio_cli.py")], input=json.dumps(req),
                       capture_output=True, text=True, env=env, timeout=120)
    return p


def test_cli_backtest_ignores_user_prints(tmp_path):
    code = SMA.replace("def next(self):", "def next(self):\n        print('noise')")
    p = _cli({"cmd": "backtest", "code": code, "data": {"source": "synthetic", "symbol": "CLI"}}, tmp_path)
    out = json.loads(p.stdout)
    assert out["ok"] is True and "noise" in p.stderr
    assert len(out["series"]["t"]) == len(out["series"]["equity"])


def test_cli_error_is_json(tmp_path):
    p = _cli({"cmd": "backtest", "code": "x=1", "data": {"source": "synthetic"}}, tmp_path)
    out = json.loads(p.stdout)
    assert out["ok"] is False and "Strategy" in out["error"]


def test_cli_workspace_seeds_templates(tmp_path):
    out = json.loads(_cli({"cmd": "workspace"}, tmp_path).stdout)
    assert "sma_cross.py" in out["strategies"]
    assert any(i["name"] == "squeeze" for i in out["indicators"])
    assert out["indicator_errors"] == []


def test_templates_all_run(tmp_path):
    _cli({"cmd": "workspace"}, tmp_path)
    # bars with an interest-rate differential, through the data library (CSV) path
    fx = qdata.synthetic("FX", "1d", bars=800)
    fx["carry"] = np.where(np.arange(len(fx)) < 400, 2.5, -2.5)
    fx.to_csv(tmp_path / "data" / "FX_1d.csv", index_label="timestamp")
    for f in sorted((tmp_path / "strategies").glob("*.py")):
        needs_carry = "carry" in f.read_text() and "'carry' column" in f.read_text()
        data = {"source": "csv", "symbol": "FX"} if needs_carry else {"source": "synthetic", "symbol": "T"}
        out = json.loads(_cli({"cmd": "backtest", "path": str(f), "data": data}, tmp_path).stdout)
        assert out["ok"], (f.name, out.get("error"))
        if needs_carry:
            assert out["stats"]["financing"] != 0 and out["stats"]["trades"] > 0, f.name


def test_cli_live_streams_events(tmp_path):
    p = _cli({"cmd": "live", "code": SMA, "params": {"fast": 3, "slow": 8}, "tick_speed": 0,
              "data": {"source": "synthetic", "symbol": "LIVE", "timeframe": "1m"}, "max_bars": 15}, tmp_path)
    events = [json.loads(line) for line in p.stdout.splitlines() if line.strip()]
    kinds = [e["type"] for e in events]
    assert kinds.count("bar") == 15 and kinds[-1] == "stopped"


def test_cli_inspect(tmp_path):
    out = json.loads(_cli({"cmd": "inspect", "code": SMA}, tmp_path).stdout)
    assert out["ok"] and out["strategy"] == "X" and out["params"] == {"fast": 10, "slow": 30}


def test_named_builtin_keeps_overlay_flag():
    class Named(Strategy):
        def init(self):
            self.I(ta.sma, self.data.close, 3, name="fast_ma")
            self.I(ta.rsi, self.data.close, 3, name="my_rsi")

    res = run_backtest(frame(list(range(1, 30))), Named, None, NO_COST)
    flags = {name: overlay for name, _, overlay in res.engine.strategy._declared}
    assert flags == {"fast_ma": True, "my_rsi": False}


def test_traceback_quotes_the_code_that_ran(tmp_path):
    f = tmp_path / "s.py"
    f.write_text("saved on disk\n")
    code = SMA.replace("self.buy()", "self.buy(undefined_name)")
    p = _cli({"cmd": "backtest", "code": code, "filename": str(f),
              "data": {"source": "synthetic", "symbol": "TB"}}, tmp_path)
    out = json.loads(p.stdout)
    assert not out["ok"] and "undefined_name" in out["traceback"]


# ── live: broker execution mode ─────────────────────────────────────────────

def _ticks(prices, tf_seconds=60, per_bar=1):
    """One tick per bar by default; each bar closes when the next bar's first tick arrives."""
    t0 = pd.Timestamp("2026-01-05 14:30", tz="UTC")
    for k, p in enumerate(prices):
        yield {"ts": t0 + pd.Timedelta(seconds=tf_seconds * k // per_bar), "price": float(p)}


def _run_live(cls, prices, execution, per_bar=1, **kw):
    from quant_studio.live import LiveSession
    events = []
    sess = LiveSession(cls, "synthetic", "T", "1m", config=Config(capital=10_000, commission_pct=0,
                                                                  slippage_bps=0, fractional=False),
                       emit=events.append, feed=_ticks(prices, per_bar=per_bar), execution=execution, **kw)
    sess._history = lambda: pd.DataFrame(columns=qdata.COLUMNS, index=pd.DatetimeIndex([], name="ts"))
    sess.run()
    return events


class BuyThirdBar(Strategy):
    def next(self):
        if self.i == 2 and not self.position:
            self.buy(size=7)
        if self.i == 5 and self.position:
            self.exit()


def test_live_broker_mode_emits_targets_at_bar_close():
    ev = _run_live(BuyThirdBar, [100, 101, 102, 103, 104, 105, 106, 107], "broker")
    targets = [e for e in ev if e["type"] == "target"]
    assert [t["qty"] for t in targets] == [7, 0]
    # acted on at the close of the signal bar (bar 2 closes at 102), not the next open
    assert targets[0]["price"] == 102


def test_live_paper_mode_emits_no_targets():
    ev = _run_live(BuyThirdBar, [100, 101, 102, 103, 104, 105, 106, 107], "paper")
    assert not [e for e in ev if e["type"] == "target"]
    assert [e for e in ev if e["type"] == "fill"]


class StopOnTick(Strategy):
    def next(self):
        if self.i == 1 and not self.position:
            self.buy(size=3, sl=95)


def test_live_broker_mode_checks_stops_on_ticks():
    # 4 ticks per bar: the drop to 94 inside bar 3 stops out before that bar closes
    prices = [100] * 8 + [99, 98, 94, 99] + [99] * 8
    ev = _run_live(StopOnTick, prices, "broker", per_bar=4)
    targets = [e for e in ev if e["type"] == "target"]
    assert [t["qty"] for t in targets] == [3, 0]
    assert targets[1]["reason"] == "stop_loss" and targets[1]["price"] == 94
    bars_before_stop = [e for e in ev[: ev.index(targets[1])] if e["type"] == "bar"]
    assert len(bars_before_stop) == 2


def test_live_rejects_unknown_execution():
    from quant_studio.live import LiveSession
    with pytest.raises(ValueError):
        LiveSession(BuyThirdBar, "synthetic", "T", "1m", execution="real")


# ── Interactive Brokers (fake Client Portal Gateway on 127.0.0.1) ───────────

import http.server  # noqa: E402
import threading  # noqa: E402
import urllib.parse as _up  # noqa: E402

from quant_studio import ibkr  # noqa: E402

_RY = [
    {"conid": "1234", "symbol": "RY", "description": "TSE", "companyName": "ROYAL BANK OF CANADA",
     "sections": [{"secType": "STK"}]},
    {"conid": "5678", "symbol": "RY", "description": "NYSE", "companyName": "ROYAL BANK OF CANADA",
     "sections": [{"secType": "STK"}, {"secType": "OPT"}]},
    {"conid": "999", "symbol": "RYX", "description": "NASDAQ", "companyName": "OTHER", "sections": []},
]


class _FakeGateway(http.server.BaseHTTPRequestHandler):
    calls: list = []
    logged_in = True
    snapshot_n = 0

    def log_message(self, *a):
        pass

    def do_GET(self):
        u = _up.urlsplit(self.path)
        q = dict(_up.parse_qsl(u.query))
        type(self).calls.append((u.path, q))
        if not type(self).logged_in:
            self.send_response(401); self.end_headers(); return
        if u.path == "/v1/api/iserver/accounts":
            body = {"accounts": ["DU123"]}
        elif u.path == "/v1/api/iserver/secdef/search":
            body = [r for r in _RY if q.get("symbol") in ("RY",)]
        elif u.path == "/v1/api/iserver/marketdata/history":
            t0 = 1_700_000_000_000
            body = {"data": [{"t": t0 + i * 86_400_000, "o": 100 + i, "h": 101 + i, "l": 99 + i,
                              "c": 100.5 + i, "v": 1000} for i in range(300)]}
        elif u.path == "/v1/api/iserver/marketdata/snapshot":
            n = type(self).snapshot_n
            type(self).snapshot_n += 1
            # first answer has no fields yet, then a previous-close value, then live prices
            body = [{}] if n == 0 else [{"31": "C120.00"}] if n == 1 else [{"31": f"{121 + n}", "84": "120.9", "86": "121.1"}]
        else:
            self.send_response(404); self.end_headers(); return
        raw = json.dumps(body).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(raw)


@pytest.fixture
def fake_gw():
    _FakeGateway.calls = []
    _FakeGateway.logged_in = True
    _FakeGateway.snapshot_n = 0
    srv = http.server.HTTPServer(("127.0.0.1", 0), _FakeGateway)
    th = threading.Thread(target=srv.serve_forever, daemon=True)
    th.start()
    yield f"http://127.0.0.1:{srv.server_address[1]}"
    srv.shutdown()


def test_ibkr_parse_symbol_spellings():
    assert ibkr.parse_symbol("RY.TO") == {"symbol": "RY", "exchange": "TSX", "conid": None}
    assert ibkr.parse_symbol("tsx:ry") == {"symbol": "RY", "exchange": "TSX", "conid": None}
    assert ibkr.parse_symbol("NASDAQ:AAPL:265598") == {"symbol": "AAPL", "exchange": "NASDAQ", "conid": 265598}
    assert ibkr.parse_symbol("SHOP", "nasdaq") == {"symbol": "SHOP", "exchange": "NASDAQ", "conid": None}


def test_ibkr_rejects_remote_gateway():
    with pytest.raises(ibkr.IBKRError):
        ibkr.Gateway("https://example.com:5000")
    with pytest.raises(ibkr.IBKRError):
        ibkr.set_gateway("http://10.0.0.5:5000")


def test_ibkr_resolve_picks_the_listing(fake_gw):
    gw = ibkr.Gateway(fake_gw)
    tsx = ibkr.resolve("RY", "TSX", gw)
    assert tsx["conid"] == 1234 and tsx["broker_symbol"] == "TSX:RY:1234"
    assert ibkr.resolve("RY.TO", None, gw)["conid"] == 1234
    assert ibkr.resolve("RY", "NYSE", gw)["broker_symbol"] == "NYSE:RY:5678"
    with pytest.raises(ibkr.IBKRError, match="several listings"):
        ibkr.resolve("RY", None, gw)            # ambiguous without an exchange
    with pytest.raises(ibkr.IBKRError, match="not listed on NASDAQ"):
        ibkr.resolve("RY", "NASDAQ", gw)
    # a conid already given needs no lookup
    n = len(_FakeGateway.calls)
    assert ibkr.resolve("TSX:RY:1234", None, gw)["conid"] == 1234 and len(_FakeGateway.calls) == n


def test_ibkr_not_logged_in_and_not_running(fake_gw):
    _FakeGateway.logged_in = False
    with pytest.raises(ibkr.IBKRError, match="not logged in"):
        ibkr.resolve("RY", "TSX", ibkr.Gateway(fake_gw))
    with pytest.raises(ibkr.IBKRError, match="not reachable"):
        ibkr.resolve("RY", "TSX", ibkr.Gateway("http://127.0.0.1:9", timeout=2))


def test_ibkr_history_through_data_load(fake_gw):
    df = qdata.load("ibkr", "RY", "1d", gateway=fake_gw, exchange="TSX")
    assert len(df) == 300 and list(df.columns) == qdata.COLUMNS
    assert df["close"].iloc[0] == 100.5
    hist = [q for p, q in _FakeGateway.calls if p.endswith("/history")][0]
    assert hist["conid"] == "1234" and hist["bar"] == "1d"
    assert ("/v1/api/iserver/accounts", {}) in _FakeGateway.calls   # primed before market data


def test_ibkr_ticks_skip_non_live_prices(fake_gw):
    clock = iter(pd.date_range("2026-01-05 14:30", periods=50, freq="s"))
    feed = ibkr.ticks("RY.TO", gateway=ibkr.Gateway(fake_gw), now=lambda: next(clock), sleep=lambda s: None)
    first = next(feed)
    assert first["price"] == 123.0 and first["bid"] == 120.9 and first["ask"] == 121.1
    assert _FakeGateway.snapshot_n == 3          # the empty and the 'C' (closed) answers were skipped


def test_cli_ibkr_resolve_and_backtest(tmp_path, fake_gw):
    out = json.loads(_cli({"cmd": "ibkr_resolve", "symbol": "RY", "exchange": "TSX", "gateway": fake_gw},
                          tmp_path).stdout)
    assert out["ok"] and out["broker_symbol"] == "TSX:RY:1234"
    bt = json.loads(_cli({"cmd": "backtest", "code": SMA, "params": {"fast": 3, "slow": 8},
                          "data": {"source": "ibkr", "symbol": "RY.TO", "timeframe": "1d", "gateway": fake_gw}},
                         tmp_path).stdout)
    assert bt["ok"], bt.get("error")
    bad = json.loads(_cli({"cmd": "ibkr_resolve", "symbol": "RY", "gateway": "https://evil.example:5000"},
                          tmp_path).stdout)
    assert not bad["ok"] and "localhost" in bad["error"]


# ── financing (forex swap) ───────────────────────────────────────────────────

class _HoldLong(Strategy):
    params = {"short": False}

    def next(self):
        if self.i == 0:
            (self.sell if self.p.short else self.buy)(size=10)


def _flat_bars(days=366, carry=5.0):
    idx = pd.date_range("2024-01-01", periods=days, freq="D")
    df = pd.DataFrame({"open": 100.0, "high": 100.0, "low": 100.0, "close": 100.0, "volume": 0.0}, index=idx)
    df["carry"] = carry
    return df


def test_financing_accrues_by_calendar_time():
    cfg = Config(slippage_bps=0, commission_pct=0, close_at_end=False)
    r = run_backtest(_flat_bars(), _HoldLong, None, cfg)
    # 10 units x 100 x 5% over the 364 days held after the bar-1 fill
    assert r.stats["financing"] == pytest.approx(1000 * 0.05 * 364 / 365, abs=0.01)
    assert r.equity.iloc[-1] == pytest.approx(100_000 + r.stats["financing"], abs=0.01)
    short = run_backtest(_flat_bars(), _HoldLong, {"short": True}, cfg)
    assert short.stats["financing"] == pytest.approx(-r.stats["financing"])


def test_financing_markup_and_no_carry_column():
    cfg = Config(slippage_bps=0, commission_pct=0, close_at_end=False, financing_markup_pct=1.0)
    r = run_backtest(_flat_bars(carry=0.0), _HoldLong, None, cfg)
    assert r.stats["financing"] == pytest.approx(-1000 * 0.01 * 364 / 365, abs=0.01)
    plain = run_backtest(_flat_bars().drop(columns="carry"), _HoldLong, None, cfg)
    assert "financing" not in plain.stats and plain.equity.iloc[-1] == pytest.approx(100_000)


def test_normalize_and_resample_keep_carry():
    df = qdata.normalize(_flat_bars(10).reset_index().rename(columns={"index": "date"}))
    assert "carry" in df.columns
    assert "carry" in qdata.resample(df, "1w").columns


# ── forward tests (paper trading on bars after a start date) ────────────────

from quant_studio import forward  # noqa: E402

BUY_EVERY_10 = '''
from quant_studio import Strategy
class Every10(Strategy):
    params = {"n": 10}
    def next(self):
        if self.i % self.p.n == 0:
            self.sell() if self.position.is_long else self.buy()
'''


def _daily(n=600, end="2026-03-02"):
    return qdata.synthetic("FWD", "1d", end=end, bars=n)


def test_forward_trades_only_after_start(tmp_path, monkeypatch):
    monkeypatch.setenv("QUANT_STUDIO_HOME", str(tmp_path))
    bars = _daily()
    started = bars.index[-30] + pd.Timedelta(hours=6)       # mid-day, 30 bars before the end
    rec = forward.start(BUY_EVERY_10, {"source": "csv", "symbol": "FWD", "timeframe": "1d"}, None,
                        {"capital": 10_000, "slippage_bps": 0, "commission_pct": 0}, now=started)
    out = forward.update(rec["id"], BUY_EVERY_10, now=bars.index[-1] + pd.Timedelta(days=1, hours=1), bars=bars)
    f = out["forward"]
    # the bar that was forming at the start is the first live one: its close came after the start
    assert f["first_live_bar"] == str(bars.index[-30])
    assert f["bars_live"] == 30
    assert out["trades"] and all(pd.Timestamp(t["entry_time"]) > bars.index[-30] for t in out["trades"])
    assert not f["code_changed"]
    assert len(rec := forward.load(rec["id"]))  # saved
    assert rec["history"][-1]["last_bar"] == str(bars.index[-1])


def test_forward_ignores_forming_bar_and_reports_pending(tmp_path, monkeypatch):
    monkeypatch.setenv("QUANT_STUDIO_HOME", str(tmp_path))
    bars = _daily()
    rec = forward.start(BUY_EVERY_10, {"source": "csv", "symbol": "FWD", "timeframe": "1d"}, None, {},
                        now=bars.index[-25])
    # 'now' is inside the last bar: that bar is still forming and must be left out
    out = forward.update(rec["id"], BUY_EVERY_10 + "\n# edited", now=bars.index[-1] + pd.Timedelta(hours=3), bars=bars)
    f = out["forward"]
    assert f["last_bar"] == str(bars.index[-2]) and f["next_bar_opens"] == str(bars.index[-1])
    assert f["code_changed"]
    # deterministic: the same bars give the same answer, and no new history line
    n_hist = len(forward.load(rec["id"])["history"])
    again = forward.update(rec["id"], None, now=bars.index[-1] + pd.Timedelta(hours=3), bars=bars)
    assert again["forward"]["equity"] == f["equity"] and len(forward.load(rec["id"])["history"]) == n_hist
    # a decision at the last complete bar shows up as an order for the next open
    i_last = len(bars) - 2
    if i_last % 10 == 0:
        assert f["pending"]


def test_forward_refuses_duplicates_and_synthetic(tmp_path, monkeypatch):
    monkeypatch.setenv("QUANT_STUDIO_HOME", str(tmp_path))
    spec = {"source": "csv", "symbol": "FWD", "timeframe": "1d"}
    forward.start(BUY_EVERY_10, spec, None, {})
    with pytest.raises(forward.ForwardError, match="already runs"):
        forward.start(BUY_EVERY_10, spec, None, {})
    forward.start(BUY_EVERY_10, spec, {"n": 5}, {}, replace=True)
    assert forward.list_records()[0]["id"] == forward.record_id("Every10", spec)
    with pytest.raises(forward.ForwardError, match="synthetic"):
        forward.start(BUY_EVERY_10, {"source": "synthetic", "symbol": "X", "timeframe": "1d"}, None, {})


def test_cli_forward_roundtrip(tmp_path):
    bars = qdata.synthetic("LIB", "1d", end=str(pd.Timestamp.now().normalize().date()), bars=500)
    (tmp_path / "data").mkdir(parents=True, exist_ok=True)
    bars.to_csv(tmp_path / "data" / "LIB_1d.csv", index_label="timestamp")
    req = {"code": BUY_EVERY_10, "data": {"source": "csv", "symbol": "LIB", "timeframe": "1d"}, "config": {}}
    none = json.loads(_cli({"cmd": "forward_update", **req}, tmp_path).stdout)
    assert none["ok"] and none["exists"] is False
    started = json.loads(_cli({"cmd": "forward_start", **req}, tmp_path).stdout)
    assert started["ok"], started.get("error")
    assert started["forward"]["bars_live"] <= 1
    upd = json.loads(_cli({"cmd": "forward_update", **req}, tmp_path).stdout)
    assert upd["ok"] and upd["exists"] and upd["forward"]["id"] == started["forward"]["id"]
    lst = json.loads(_cli({"cmd": "forward_list"}, tmp_path).stdout)
    assert len(lst["tests"]) == 1
    dup = json.loads(_cli({"cmd": "forward_start", **req}, tmp_path).stdout)
    assert not dup["ok"] and "already runs" in dup["error"]


def test_live_warmup_drops_forming_bar(monkeypatch):
    from quant_studio import live as qlive
    now = pd.Timestamp.now(tz="UTC").tz_localize(None)
    idx = pd.date_range(end=now.normalize(), periods=50, freq="D")       # last bar = today, still forming
    df = pd.DataFrame({"open": 1.0, "high": 1.0, "low": 1.0, "close": 1.0, "volume": 0.0}, index=idx)
    monkeypatch.setattr(qdata, "load", lambda *a, **k: df)
    s = qlive.LiveSession(_strategy_cls_for_live(), source="yahoo", symbol="X", timeframe="1d", emit=lambda e: None)
    h = s._history()
    assert h.index[-1] == idx[-2]


def _strategy_cls_for_live():
    class Noop(Strategy):
        def next(self):
            pass
    return Noop


def test_new_templates_reach_existing_workspace_once(tmp_path, monkeypatch):
    monkeypatch.setenv("QUANT_STUDIO_HOME", str(tmp_path))
    strat = tmp_path / "strategies"
    strat.mkdir(parents=True)
    # a workspace from before tracking: some original templates, one deleted by the user
    (strat / "sma_cross.py").write_text("# mine")
    paths.ensure_workspace()
    names = {p.name for p in strat.glob("*.py")}
    assert "fx_carry.py" in names                       # a newer template arrives
    assert "rsi_reversion.py" not in names              # an original one the user had deleted stays gone
    assert (strat / "sma_cross.py").read_text() == "# mine"   # never overwritten
    (strat / "fx_carry.py").unlink()
    paths.ensure_workspace()
    assert not (strat / "fx_carry.py").exists()         # deleted after seeding: stays deleted
    fresh = tmp_path / "fresh"
    monkeypatch.setenv("QUANT_STUDIO_HOME", str(fresh))
    paths.ensure_workspace()
    assert (fresh / "strategies" / "sma_cross.py").exists() and (fresh / "strategies" / "fx_carry.py").exists()
