"""Forex pullback in a trend: buy short-term dips above the 200-day average, sell rallies below it.

RSI(2) flags a 1-3 day overreaction against the main trend. Exit when price
closes back across its 5-day average, or on an ATR stop.
"""
from quant_studio import Strategy, ta


class FxRsi2Pullback(Strategy):
    params = {"trend_len": 200, "rsi_len": 2, "low": 10.0, "high": 90.0, "exit_len": 5,
              "atr_mult": 3.0}

    def init(self):
        c = self.data.close
        self.trend = self.I(ta.sma, c, self.p.trend_len, name="trend")
        self.fast = self.I(ta.sma, c, self.p.exit_len, name="exit_ma")
        self.rsi = self.I(ta.rsi, c, self.p.rsi_len)
        self.atr = self.I(ta.atr, self.data.high, self.data.low, c, 14, plot=False)

    def next(self):
        if not self.trend.ready():
            return
        c, pos = self.close[0], self.position
        if pos.is_long and c > self.fast[0]:
            self.exit(tag="back_above_ma5")
        elif pos.is_short and c < self.fast[0]:
            self.exit(tag="back_below_ma5")
        elif pos.is_flat:
            stop = self.p.atr_mult * self.atr[0]
            if c > self.trend[0] and self.rsi[0] < self.p.low:
                self.buy(sl=c - stop)
            elif c < self.trend[0] and self.rsi[0] > self.p.high:
                self.sell(sl=c + stop)
