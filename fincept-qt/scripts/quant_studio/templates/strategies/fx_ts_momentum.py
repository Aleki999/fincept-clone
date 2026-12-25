"""Forex time-series momentum: hold the direction of the past 3 and 12 months.

Long when both the 63-day and 252-day returns are positive, short when both
are negative, flat when they disagree. Re-checked once a week so it trades
rarely. A well-documented effect across currencies (and other assets).
"""
from quant_studio import Strategy, ta


class FxTsMomentum(Strategy):
    params = {"short_len": 63, "long_len": 252, "check_every": 5}

    def init(self):
        c = self.data.close
        self.mom_s = self.I(ta.roc, c, self.p.short_len, name="mom_short", overlay=False)
        self.mom_l = self.I(ta.roc, c, self.p.long_len, name="mom_long", overlay=False)

    def next(self):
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
            self.buy()       # a buy while short reverses
        else:
            self.sell()
