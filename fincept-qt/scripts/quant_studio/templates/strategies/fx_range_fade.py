"""Forex mean reversion: fade Bollinger Band extremes, only when the market is ranging.

ADX below a threshold means no strong trend, so a close outside the 20-day
bands tends to snap back. Exit at the middle band, on a 2-ATR stop, or after
a set number of bars. Works best on range-bound crosses (EURGBP, AUDNZD).
"""
from quant_studio import Strategy, ta


class FxRangeFade(Strategy):
    params = {"length": 20, "mult": 2.0, "adx_len": 14, "adx_max": 20.0,
              "atr_mult": 2.0, "max_bars": 15}

    def init(self):
        d = self.data
        self.bb = self.I(ta.bbands, d.close, self.p.length, self.p.mult, name="bb")
        self.adx = self.I(ta.adx, d.high, d.low, d.close, self.p.adx_len, plot=False)
        self.atr = self.I(ta.atr, d.high, d.low, d.close, 14, plot=False)
        self.opened = None

    def next(self):
        if not (self.bb.mid.ready() and self.adx.adx.ready()):
            return
        c, pos = self.close[0], self.position
        if pos.is_flat:
            self.opened = None
            if self.adx.adx[0] >= self.p.adx_max:
                return
            stop = self.p.atr_mult * self.atr[0]
            if c < self.bb.lower[0]:
                self.buy(sl=c - stop)
                self.opened = self.i
            elif c > self.bb.upper[0]:
                self.sell(sl=c + stop)
                self.opened = self.i
            return
        if (pos.is_long and c >= self.bb.mid[0]) or (pos.is_short and c <= self.bb.mid[0]):
            self.exit(tag="mid_band")
        elif self.opened is not None and self.i - self.opened >= self.p.max_bars:
            self.exit(tag="time_stop")
