"""Forex intraday: trade the break of the Asian-session range after London opens.

For hourly (or shorter) bars. Each day it marks the high and low from
``range_start`` to ``range_end`` (London time, DST handled), then takes the
first close beyond that range, plus a buffer, before ``entry_end``. The stop
sits at the middle of the range, the target ``tp_mult`` ranges away, and any
open trade is closed by ``exit_hour``. One trade per day; days whose range is
already unusually wide are skipped.

Sizing: ``vol_target`` % annual volatility from the last ``vol_len`` bars
(capped at ``max_lev`` x equity); 0 = whole account, unlevered.
"""
import numpy as np

from quant_studio import Strategy, ta


class FxLondonBreakout(Strategy):
    params = {"range_start": 0, "range_end": 8, "entry_end": 12, "exit_hour": 17,
              "buffer": 0.1, "tp_mult": 1.0, "max_range_x": 1.5, "avg_days": 20,
              "vol_target": 10.0, "vol_len": 480, "max_lev": 4.0, "bars_per_year": 6048}

    def init(self):
        local = self.index.tz_localize("UTC").tz_convert("Europe/London")
        self.hour = np.asarray(local.hour)
        self.day = np.asarray(local.normalize().tz_localize(None).asi8)
        self.vol = self.I(ta.hist_vol, self.data.close, self.p.vol_len, self.p.bars_per_year, plot=False)
        self.cur_day, self.hi, self.lo, self.traded = None, None, None, False
        self.ranges = []                      # past days' range widths

    def size_pct(self):
        if self.p.vol_target <= 0:
            return None
        v = self.vol[0]
        return min(self.p.max_lev, self.p.vol_target / v) if v == v and v > 0 else None

    def next(self):
        i, h = self.i, self.hour[self.i]
        if self.day[i] != self.cur_day:
            if self.hi is not None:
                self.ranges.append(self.hi - self.lo)
            self.cur_day, self.hi, self.lo, self.traded = self.day[i], None, None, False
        if self.p.range_start <= h < self.p.range_end:
            hi, lo = self.high[0], self.low[0]
            self.hi = hi if self.hi is None else max(self.hi, hi)
            self.lo = lo if self.lo is None else min(self.lo, lo)
            return
        pos = self.position
        if not pos.is_flat:
            if h >= self.p.exit_hour - 1:     # this bar ends at exit_hour: close at the next open
                self.exit(tag="time_exit")
            return
        if self.traded or self.hi is None or not (self.p.range_end <= h < self.p.entry_end):
            return
        if self.p.vol_target > 0 and not self.vol.ready():
            return
        rng = self.hi - self.lo
        recent = self.ranges[-self.p.avg_days:]
        if rng <= 0 or (len(recent) >= 5 and rng > self.p.max_range_x * float(np.mean(recent))):
            return
        c, buf, mid = self.close[0], self.p.buffer * rng, (self.hi + self.lo) / 2
        if c > self.hi + buf:
            self.buy(pct=self.size_pct(), sl=mid, tp=c + self.p.tp_mult * rng, tag="break_up")
            self.traded = True
        elif c < self.lo - buf:
            self.sell(pct=self.size_pct(), sl=mid, tp=c - self.p.tp_mult * rng, tag="break_down")
            self.traded = True
