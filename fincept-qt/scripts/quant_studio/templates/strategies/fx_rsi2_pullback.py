"""Forex pullback in a trend: buy short-term dips above the 200-day average, sell rallies below it.

RSI(2) flags a 1-3 day overreaction against the main trend. Exit when price
closes back across its 5-day average, or on an ATR stop.

Sizing: each position targets ``vol_target`` % annual volatility from the last
``vol_len`` days (capped at ``max_lev`` x equity), so quiet and jumpy pairs carry
the same risk. Set vol_target to 0 to use the whole account, unlevered.
"""
from quant_studio import Strategy, ta


class FxRsi2Pullback(Strategy):
    params = {"trend_len": 200, "rsi_len": 2, "low": 10.0, "high": 90.0, "exit_len": 5,
              "atr_mult": 3.0, "vol_target": 10.0, "vol_len": 60, "max_lev": 4.0}

    def init(self):
        c = self.data.close
        self.trend = self.I(ta.sma, c, self.p.trend_len, name="trend")
        self.fast = self.I(ta.sma, c, self.p.exit_len, name="exit_ma")
        self.rsi = self.I(ta.rsi, c, self.p.rsi_len)
        self.atr = self.I(ta.atr, self.data.high, self.data.low, c, 14, plot=False)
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
                self.buy(pct=self.size_pct(), sl=c - stop)
            elif c < self.trend[0] and self.rsi[0] > self.p.high:
                self.sell(pct=self.size_pct(), sl=c + stop)
