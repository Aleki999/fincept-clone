"""Momentum divided by realised volatility: a trend signal comparable across assets."""
import numpy as np

from quant_studio import indicator


@indicator("vam")
def vam(close, length=63, vol_len=20):
    """Volatility-adjusted momentum (return over `length` / rolling stdev of returns)."""
    rets = close.pct_change()
    mom = close / close.shift(length) - 1
    vol = rets.rolling(vol_len).std() * np.sqrt(length)
    return mom / vol


@indicator("hl_mid", overlay=True, inputs=("high", "low"))
def hl_mid(high, low, length=20):
    """Midpoint of the highest high and lowest low."""
    return (high.rolling(length).max() + low.rolling(length).min()) / 2
