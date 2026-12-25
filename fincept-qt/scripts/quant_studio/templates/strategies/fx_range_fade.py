"""Forex mean reversion: fade Bollinger Band extremes, only when the market is ranging.

ADX below a threshold means no strong trend, so a close outside the 20-day
bands tends to snap back. Exit at the middle band, on a 2-ATR stop, or after
a set number of bars. Works best on range-bound crosses (EURGBP, AUDNZD).

Sizing: each position targets ``vol_target`` % annual volatility from the last
``vol_len`` days (capped at ``max_lev`` x equity), so quiet and jumpy pairs carry
the same risk. Set vol_target to 0 to use the whole account, unlevered.
"""
from quant_studio import Strategy, ta


class FxRangeFade(Strategy):
    params = {"length": 20, "mult": 2.0, "adx_len": 14, "adx_max": 20.0,
              "atr_mult": 2.0, "max_bars": 15, "vol_target": 10.0, "vol_len": 60, "max_lev": 4.0}

    def init(self):
        d = self.data
        self.bb = self.I(ta.bbands, d.close, self.p.length, self.p.mult, name="bb")
        self.adx = self.I(ta.adx, d.high, d.low, d.close, self.p.adx_len, plot=False)
        self.atr = self.I(ta.atr, d.high, d.low, d.close, 14, plot=False)
        self.opened = None
        self.vol = self.I(ta.hist_vol, self.data.close, self.p.vol_len, plot=False)

    def size_pct(self):
        """Volatility targeting: the share of equity (can exceed 1 = leverage) that makes this
        position move about ``vol_target`` % a year. None = the whole account, unlevered."""
        if self.p.vol_target <= 0:
            return None
        v = self.vol[0]
        return min(self.p.max_lev, self.p.vol_target / v) if v == v and v > 0 else None

    def next(self):
        if self.p.vol_target > 0 and not self.vol.ready():
            return
        if not (self.bb.mid.ready() and self.adx.adx.ready()):
            return
        c, pos = self.close[0], self.position
        if pos.is_flat:
            self.opened = None
            if self.adx.adx[0] >= self.p.adx_max:
                return
            stop = self.p.atr_mult * self.atr[0]
            if c < self.bb.lower[0]:
                self.buy(pct=self.size_pct(), sl=c - stop)
                self.opened = self.i
            elif c > self.bb.upper[0]:
                self.sell(pct=self.size_pct(), sl=c + stop)
                self.opened = self.i
            return
        if (pos.is_long and c >= self.bb.mid[0]) or (pos.is_short and c <= self.bb.mid[0]):
            self.exit(tag="mid_band")
        elif self.opened is not None and self.i - self.opened >= self.p.max_bars:
            self.exit(tag="time_stop")
