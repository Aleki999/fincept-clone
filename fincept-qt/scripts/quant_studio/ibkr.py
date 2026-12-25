"""Interactive Brokers market data through the local Client Portal Gateway.

The gateway is IBKR's own program running on this computer. You log in to it
once in a browser (https://localhost:5000 by default); after that it answers
local requests with no token. This module uses it for three things:

  resolve()      symbol (+ exchange) -> IBKR contract id ("conid")
  history()      OHLCV bars            (/iserver/marketdata/history)
  ticks()        live last/bid/ask     (/iserver/marketdata/snapshot, polled)

Symbols may be written as ``RY`` (with an exchange), ``TSX:RY``, ``RY.TO``
(Yahoo style: .TO = TSX, .V = TSX Venture) or ``TSX:RY:<conid>``.

Only a gateway on this machine (localhost / 127.0.0.1 / ::1) is accepted: its
certificate is self-signed, so TLS verification is off for it, which would not
be safe for any other host.
"""

from __future__ import annotations

import json
import os
import ssl
import time
import urllib.error
import urllib.parse
import urllib.request
from typing import Callable, Dict, Iterator, List, Optional

import pandas as pd

DEFAULT_GATEWAY = "https://localhost:5000"
_LOOPBACK = {"localhost", "127.0.0.1", "::1"}

# Friendly exchange names (what Fincept's IBKR account and Yahoo users type) -> the
# primary-listing names IBKR reports in contract search.
EXCHANGE_ALIASES: Dict[str, str] = {
    "TSX": "TSE", "TSE": "TSE", "TSXV": "VENTURE", "VENTURE": "VENTURE", "CSE": "CSE",
    "NASDAQ": "NASDAQ", "NYSE": "NYSE", "AMEX": "AMEX", "ARCA": "ARCA", "BATS": "BATS",
    "CBOE": "CBOE", "LSE": "LSE",
}
_YAHOO_SUFFIX = {".TO": "TSX", ".V": "TSXV", ".CN": "CSE", ".L": "LSE"}

# IBKR history: bar size and the look-back that stays under its ~1000-bar cap.
_BAR = {
    "1m": ("1min", "2d"), "5m": ("5mins", "10d"), "15m": ("15mins", "1m"), "30m": ("30mins", "2m"),
    "1h": ("1h", "6m"), "4h": ("4h", "1y"), "1d": ("1d", "3y"), "1w": ("1w", "15y"),
}


class IBKRError(RuntimeError):
    pass


def _friendly(listing: str) -> str:
    """IBKR's listing name as users write it (TSE -> TSX)."""
    return next((k for k, v in EXCHANGE_ALIASES.items() if v == listing), listing or "?")


_gateway = os.environ.get("QS_IBKR_GATEWAY", "").strip() or DEFAULT_GATEWAY


def set_gateway(url: Optional[str]) -> None:
    """Use this gateway for later calls (ignored when empty)."""
    global _gateway
    if url and str(url).strip():
        _gateway = _check_loopback(str(url).strip())


def _check_loopback(url: str) -> str:
    parts = urllib.parse.urlsplit(url if "://" in url else "https://" + url)
    if parts.scheme not in ("http", "https") or (parts.hostname or "") not in _LOOPBACK:
        raise IBKRError(f"IBKR gateway must run on this computer (localhost), not {url!r}")
    return f"{parts.scheme}://{parts.netloc}"


class Gateway:
    """Minimal JSON client for the Client Portal Gateway. ``fetch`` is injectable for tests."""

    def __init__(self, url: Optional[str] = None,
                 fetch: Optional[Callable[[str, str, Optional[dict]], object]] = None,
                 timeout: float = 10.0):
        self.url = _check_loopback(url or _gateway)
        self.timeout = timeout
        self._fetch = fetch or self._http
        self._primed = False

    def _http(self, method: str, path: str, body: Optional[dict]):
        ctx = ssl.create_default_context()
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE          # self-signed, loopback only (see _check_loopback)
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(self.url + "/v1/api" + path, data=data, method=method,
                                     headers={"Content-Type": "application/json",
                                              "User-Agent": "quant-studio"})
        try:
            with urllib.request.urlopen(req, timeout=self.timeout, context=ctx) as r:
                raw = r.read()
        except urllib.error.HTTPError as e:
            if e.code in (401, 403):
                raise IBKRError(f"IBKR gateway is running but not logged in: open {self.url} and log in") from e
            raise IBKRError(f"IBKR gateway answered {e.code} for {path}") from e
        except (urllib.error.URLError, OSError) as e:
            raise IBKRError(f"IBKR gateway not reachable at {self.url}: start the Client Portal Gateway "
                            f"and log in there ({getattr(e, 'reason', e)})") from e
        return json.loads(raw or b"null")

    def get(self, path: str, **params):
        q = urllib.parse.urlencode({k: v for k, v in params.items() if v is not None})
        return self._fetch("GET", path + ("?" + q if q else ""), None)

    def prime(self) -> None:
        """Market-data endpoints need /iserver/accounts to have been read once per session."""
        if not self._primed:
            self.get("/iserver/accounts")
            self._primed = True


# ── symbols ──────────────────────────────────────────────────────────────────

def parse_symbol(symbol: str, exchange: Optional[str] = None) -> dict:
    """Split the accepted spellings into {symbol, exchange, conid}."""
    s = (symbol or "").strip().upper()
    ex = (exchange or "").strip().upper() or None
    conid = None
    parts = s.split(":")
    if len(parts) >= 3 and parts[2].isdigit():
        ex, s, conid = parts[0] or ex, parts[1], int(parts[2])
    elif len(parts) == 2:
        ex, s = parts[0] or ex, parts[1]
    for suffix, name in _YAHOO_SUFFIX.items():
        if s.endswith(suffix) and len(s) > len(suffix):
            s, ex = s[: -len(suffix)], name     # an explicit .TO beats a default exchange
            break
    if not s:
        raise IBKRError("no symbol given")
    return {"symbol": s, "exchange": ex, "conid": conid}


def resolve(symbol: str, exchange: Optional[str] = None, gateway: Optional[Gateway] = None) -> dict:
    """The stock contract for ``symbol``: conid, listing exchange, name and the
    ``EXCHANGE:SYMBOL:CONID`` form Fincept's IBKR orders need."""
    p = parse_symbol(symbol, exchange)
    friendly = p["exchange"]
    if p["conid"]:
        return {"conid": p["conid"], "symbol": p["symbol"], "exchange": friendly or "",
                "name": "", "broker_symbol": f"{friendly or 'SMART'}:{p['symbol']}:{p['conid']}",
                "candidates": []}
    gw = gateway or Gateway()
    rows = gw.get("/iserver/secdef/search", symbol=p["symbol"], secType="STK") or []
    if isinstance(rows, dict):  # an error object
        raise IBKRError(f"IBKR contract search for {p['symbol']}: {rows.get('error') or rows}")
    stocks: List[dict] = []
    for r in rows:
        secs = [x.get("secType") for x in (r.get("sections") or [])]
        if r.get("conid") and (not secs or "STK" in secs) and str(r.get("symbol", p["symbol"])).upper() == p["symbol"]:
            stocks.append({"conid": int(r["conid"]), "symbol": p["symbol"],
                           "listing": str(r.get("description") or "").upper(),
                           "name": r.get("companyName") or r.get("companyHeader") or ""})
    if not stocks:
        raise IBKRError(f"IBKR has no stock called {p['symbol']}")
    want = EXCHANGE_ALIASES.get(friendly or "", friendly)
    pick = None
    if want:
        pick = next((c for c in stocks if c["listing"] == want), None)
        if pick is None:
            listed = ", ".join(sorted({_friendly(c["listing"]) for c in stocks}))
            raise IBKRError(f"{p['symbol']} is not listed on {friendly} at IBKR (found: {listed})")
    elif len(stocks) == 1:
        pick = stocks[0]
    else:
        listed = ", ".join(f"{_friendly(c['listing'])} ({c['name']})" for c in stocks[:6])
        raise IBKRError(f"{p['symbol']} matches several listings, say which exchange: {listed}")
    ex_out = friendly or _friendly(pick["listing"])
    return {"conid": pick["conid"], "symbol": p["symbol"], "exchange": ex_out, "name": pick["name"],
            "broker_symbol": f"{ex_out}:{p['symbol']}:{pick['conid']}",
            "candidates": [c for c in stocks if c is not pick]}


# ── data ─────────────────────────────────────────────────────────────────────

def history(symbol: str, timeframe: str = "1d", exchange: Optional[str] = None,
            gateway: Optional[Gateway] = None) -> pd.DataFrame:
    """Up to ~1000 recent bars (IBKR's limit per request), regular trading hours."""
    if timeframe not in _BAR:
        raise IBKRError(f"IBKR has no {timeframe} bars here (use one of {', '.join(_BAR)})")
    gw = gateway or Gateway()
    c = resolve(symbol, exchange, gw)
    gw.prime()
    bar, period = _BAR[timeframe]
    raw = gw.get("/iserver/marketdata/history", conid=c["conid"], period=period, bar=bar, outsideRth="false")
    rows = (raw or {}).get("data") if isinstance(raw, dict) else None
    if not rows:
        msg = (raw or {}).get("error") if isinstance(raw, dict) else None
        raise IBKRError(f"IBKR returned no bars for {c['broker_symbol']}" + (f": {msg}" if msg else ""))
    df = pd.DataFrame(rows).rename(columns={"o": "open", "h": "high", "l": "low", "c": "close", "v": "volume"})
    df.index = pd.to_datetime(df.pop("t"), unit="ms")
    df.index.name = "ts"
    if "volume" not in df:
        df["volume"] = 0.0
    return df[["open", "high", "low", "close", "volume"]].astype(float).sort_index()


def _price(v) -> Optional[float]:
    """Snapshot fields are strings; a 'C' (previous close) or 'H' (halted) prefix means not live."""
    if v is None:
        return None
    s = str(v).strip().replace(",", "")
    if not s or s[0] in "CH":
        return None
    try:
        return float(s)
    except ValueError:
        return None


def ticks(symbol: str, exchange: Optional[str] = None, poll_seconds: float = 1.0,
          gateway: Optional[Gateway] = None, now: Callable[[], pd.Timestamp] = None,
          sleep: Callable[[float], None] = time.sleep) -> Iterator[dict]:
    """Poll the snapshot endpoint; yield a tick whenever a live last price is reported."""
    gw = gateway or Gateway()
    c = resolve(symbol, exchange, gw)
    gw.prime()
    clock = now or (lambda: pd.Timestamp.now(tz="UTC").tz_localize(None))
    while True:
        snap = gw.get("/iserver/marketdata/snapshot", conids=c["conid"], fields="31,84,86")
        row = snap[0] if isinstance(snap, list) and snap else {}
        last = _price(row.get("31"))
        if last is not None:
            yield {"ts": clock(), "price": last, "bid": _price(row.get("84")),
                   "ask": _price(row.get("86")), "volume": 0.0, "symbol": c["symbol"]}
        sleep(poll_seconds)
