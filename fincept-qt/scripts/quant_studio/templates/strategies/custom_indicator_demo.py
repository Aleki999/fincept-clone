"""Uses a custom indicator from the workspace (indicators/squeeze.py).

Custom indicators are called exactly like built-ins: ta.<name>(...) or
self.I("<name>") to feed it the OHLCV columns it declares.
"""
from quant_studio import Strategy, ta


class SqueezeBreakout(Strategy):
    params = {"length": 20, "hold_bars": 10}

    def init(self):
        self.sq = self.I("squeeze", length=self.p.length)   # columns: on, momentum
        self.trend = self.I(ta.ema, self.data.close, 50)

    def next(self):
        pos = self.position
        released = self.sq.on[1] == 1 and self.sq.on[0] == 0
        if pos.is_flat and released:
            if self.sq.momentum[0] > 0 and self.close > self.trend:
                self.buy()
            elif self.sq.momentum[0] < 0 and self.close < self.trend:
                self.sell()
        elif pos and self.i - pos.entry_bar >= self.p.hold_bars:
            self.exit(tag="time_exit")
