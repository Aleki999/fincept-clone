"""Forex carry: hold the higher-yielding currency, with a trend filter against carry crashes.

Needs a ``carry`` column in the data: the annual % a LONG position in the pair
earns (base-currency interest rate minus quote-currency rate). The engine then
also credits/charges that interest every bar, like a broker's overnight swap.

Long when carry is above ``min_carry`` %, short when below -``min_carry`` %, but
only when price is on the same side of its ``trend_len``-day average: carry
trades unwind violently (2008, 2015), and the filter steps aside when the
market turns against the position. Re-checked weekly.

Sizing: each position targets ``vol_target`` % annual volatility from the last
``vol_len`` days (capped at ``max_lev`` x equity). Set vol_target to 0 to use the
whole account, unlevered.
"""
from quant_studio import Strategy, ta


class FxCarry(Strategy):
    params = {"min_carry": 1.0, "trend_len": 100, "use_trend": True, "check_every": 5,
              "vol_target": 10.0, "vol_len": 60, "max_lev": 4.0}

    def init(self):
        if "carry" not in self.data.columns:
            raise ValueError("FxCarry needs a 'carry' column (annual % a long earns: base rate minus quote rate)")
        c = self.data.close
        self.carry = self.I(lambda x: x, self.data["carry"], name="carry", overlay=False)
        self.trend = self.I(ta.sma, c, self.p.trend_len, name="trend")
        self.vol = self.I(ta.hist_vol, c, self.p.vol_len, plot=False)

    def size_pct(self):
        if self.p.vol_target <= 0:
            return None
        v = self.vol[0]
        return min(self.p.max_lev, self.p.vol_target / v) if v == v and v > 0 else None

    def next(self):
        if not (self.trend.ready() and self.vol.ready()) or self.i % self.p.check_every:
            return
        k, price = self.carry[0], self.close[0]
        want = 1 if k > self.p.min_carry else -1 if k < -self.p.min_carry else 0
        if self.p.use_trend and want and (price > self.trend[0]) != (want > 0):
            want = 0
        pos = self.position
        have = 1 if pos.is_long else -1 if pos.is_short else 0
        if want == have:
            return
        if want == 0:
            self.exit(tag="no_carry" if abs(k) <= self.p.min_carry else "trend_against")
        elif want == 1:
            self.buy(pct=self.size_pct(), tag="carry_long")
        else:
            self.sell(pct=self.size_pct(), tag="carry_short")
