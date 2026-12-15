"""RSI mean reversion with a trend filter and a fixed stop / target."""
from quant_studio import Strategy, ta


class RsiReversion(Strategy):
    params = {"rsi_len": 14, "oversold": 30, "exit_level": 55, "trend_len": 200,
              "stop_pct": 0.05, "target_pct": 0.08}

    def init(self):
        self.rsi = self.I(ta.rsi, self.data.close, self.p.rsi_len)
        self.trend = self.I(ta.sma, self.data.close, self.p.trend_len, name="trend")

    def next(self):
        if not self.trend.ready():
            return
        price = self.close[0]
        if self.position.is_flat:
            if self.rsi[0] < self.p.oversold and price > self.trend[0]:
                self.buy(sl=price * (1 - self.p.stop_pct), tp=price * (1 + self.p.target_pct))
                self.log(f"oversold entry, RSI {self.rsi[0]:.1f}")
        elif self.rsi[0] > self.p.exit_level:
            self.exit(tag="rsi_exit")
