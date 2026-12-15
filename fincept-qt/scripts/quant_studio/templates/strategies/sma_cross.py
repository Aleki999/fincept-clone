"""Moving-average crossover: long when the fast SMA crosses above the slow one."""
from quant_studio import Strategy, ta


class SmaCross(Strategy):
    params = {"fast": 20, "slow": 50}

    def init(self):
        self.fast = self.I(ta.sma, self.data.close, self.p.fast, name=f"sma{self.p.fast}")
        self.slow = self.I(ta.sma, self.data.close, self.p.slow, name=f"sma{self.p.slow}")

    def next(self):
        if self.crossed_above(self.fast, self.slow):
            self.buy()
        elif self.crossed_below(self.fast, self.slow):
            self.exit()
