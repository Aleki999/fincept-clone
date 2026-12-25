"""Forex trend following: 55-day channel breakout, 20-day channel exit, ATR stop.

The classic "turtle" rules on daily bars. Currencies trend for months when
central banks diverge, and this catches those moves; it loses small and often
in ranges. Long and short.
"""
from quant_studio import Strategy, ta


class FxTurtleBreakout(Strategy):
    params = {"entry_len": 55, "exit_len": 20, "atr_len": 20, "atr_mult": 2.0}

    def init(self):
        d = self.data
        # shift(1): break of the channel formed by the previous bars, never today's
        self.entry = self.I(ta.donchian, d.high.shift(1), d.low.shift(1), self.p.entry_len, name="entry")
        self.exit_ch = self.I(ta.donchian, d.high.shift(1), d.low.shift(1), self.p.exit_len, name="exit")
        self.atr = self.I(ta.atr, d.high, d.low, d.close, self.p.atr_len, plot=False)

    def next(self):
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
                self.buy(sl=price - stop)
            elif price < self.entry.lower[0]:
                self.sell(sl=price + stop)
