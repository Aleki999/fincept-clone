"""Forex trend following: 55-day channel breakout, 20-day channel exit, ATR stop.

The classic "turtle" rules on daily bars. Currencies trend for months when
central banks diverge, and this catches those moves; it loses small and often
in ranges. Long and short.

Sizing: each position targets ``vol_target`` % annual volatility from the last
``vol_len`` days (capped at ``max_lev`` x equity), so quiet and jumpy pairs carry
the same risk. Set vol_target to 0 to use the whole account, unlevered.
"""
from quant_studio import Strategy, ta


class FxTurtleBreakout(Strategy):
    params = {"entry_len": 55, "exit_len": 20, "atr_len": 20, "atr_mult": 2.0, "vol_target": 10.0, "vol_len": 60, "max_lev": 4.0}

    def init(self):
        d = self.data
        # shift(1): break of the channel formed by the previous bars, never today's
        self.entry = self.I(ta.donchian, d.high.shift(1), d.low.shift(1), self.p.entry_len, name="entry")
        self.exit_ch = self.I(ta.donchian, d.high.shift(1), d.low.shift(1), self.p.exit_len, name="exit")
        self.atr = self.I(ta.atr, d.high, d.low, d.close, self.p.atr_len, plot=False)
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
        if not (self.entry.upper.ready() and self.atr.ready()):
            return
        price, stop = self.close[0], self.p.atr_mult * self.atr[0]
        pos = self.position
        if pos.is_long and price < self.exit_ch.lower[0]:
            self.exit(tag="channel_exit")
        elif pos.is_short and price > self.exit_ch.upper[0]:
            self.exit(tag="channel_exit")
        elif pos.is_flat:
            if price > self.entry.upper[0]:
                self.buy(pct=self.size_pct(), sl=price - stop)
            elif price < self.entry.lower[0]:
                self.sell(pct=self.size_pct(), sl=price + stop)
