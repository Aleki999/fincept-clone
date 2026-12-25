"""Forex time-series momentum: hold the direction of the past 3 and 12 months.

Long when both the 63-day and 252-day returns are positive, short when both
are negative, flat when they disagree. Re-checked once a week so it trades
rarely. A well-documented effect across currencies (and other assets).

Sizing: each position targets ``vol_target`` % annual volatility from the last
``vol_len`` days (capped at ``max_lev`` x equity), so quiet and jumpy pairs carry
the same risk. Set vol_target to 0 to use the whole account, unlevered.
"""
from quant_studio import Strategy, ta


class FxTsMomentum(Strategy):
    params = {"short_len": 63, "long_len": 252, "check_every": 5, "vol_target": 10.0, "vol_len": 60, "max_lev": 4.0}

    def init(self):
        c = self.data.close
        self.mom_s = self.I(ta.roc, c, self.p.short_len, name="mom_short", overlay=False)
        self.mom_l = self.I(ta.roc, c, self.p.long_len, name="mom_long", overlay=False)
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
        if not self.mom_l.ready() or self.i % self.p.check_every:
            return
        s, l = self.mom_s[0], self.mom_l[0]
        want = 1 if (s > 0 and l > 0) else -1 if (s < 0 and l < 0) else 0
        pos = self.position
        have = 1 if pos.is_long else -1 if pos.is_short else 0
        if want == have:
            return
        if want == 0:
            self.exit(tag="signals_disagree")
        elif want == 1:
            self.buy(pct=self.size_pct())   # a buy while short reverses
        else:
            self.sell(pct=self.size_pct())
