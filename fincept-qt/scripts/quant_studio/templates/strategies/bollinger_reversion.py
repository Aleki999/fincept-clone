"""Fade closes outside the Bollinger Bands; exit at the middle band."""
from quant_studio import Strategy, ta


class BollingerReversion(Strategy):
    params = {"length": 20, "mult": 2.0, "allow_short": True}

    def init(self):
        self.bb = self.I(ta.bbands, self.data.close, self.p.length, self.p.mult, name="bb")

    def next(self):
        if not self.bb.mid.ready():
            return
        c, pos = self.close[0], self.position
        if pos.is_flat:
            if c < self.bb.lower[0]:
                self.buy()
            elif c > self.bb.upper[0] and self.p.allow_short:
                self.sell()
        elif pos.is_long and c >= self.bb.mid[0]:
            self.exit()
        elif pos.is_short and c <= self.bb.mid[0]:
            self.exit()
