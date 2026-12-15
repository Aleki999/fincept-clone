"""Donchian channel breakout, long and short, with an ATR trailing stop."""
from quant_studio import Strategy, ta


class DonchianBreakout(Strategy):
    params = {"entry_len": 55, "atr_len": 20, "atr_mult": 3.0, "risk_pct": 0.01}

    def init(self):
        d = self.data
        # shift(1): break of the channel formed by the *previous* bars
        self.ch = self.I(ta.donchian, d.high.shift(1), d.low.shift(1), self.p.entry_len)
        self.atr = self.I(ta.atr, d.high, d.low, d.close, self.p.atr_len, plot=False)

    def next(self):
        if not self.atr.ready() or not self.ch.upper.ready():
            return
        price, atr = self.close[0], self.atr[0]
        stop_dist = self.p.atr_mult * atr
        # position size: risk a fixed share of equity per trade
        size = (self.equity * self.p.risk_pct) / stop_dist
        pos = self.position
        if price > self.ch.upper[0] and not pos.is_long:
            self.buy(size=size, sl=price - stop_dist)
        elif price < self.ch.lower[0] and not pos.is_short:
            self.sell(size=size, sl=price + stop_dist)
        # trail the stop
        if pos.is_long and pos.sl is not None:
            self.set_stops(sl=max(pos.sl, price - stop_dist))
        elif pos.is_short and pos.sl is not None:
            self.set_stops(sl=min(pos.sl, price + stop_dist))
        self.plot("equity_risk", self.equity * self.p.risk_pct)
