"""Volatility squeeze: Bollinger Bands inside the Keltner channel.

Every file in the workspace indicators/ folder is loaded at start-up; each
@indicator function becomes available to strategies as ta.<name>. Open
the file and press Run (Ctrl+Enter) to preview it on the chart.
"""
import pandas as pd

from quant_studio import indicator, ta


@indicator("squeeze", inputs=("high", "low", "close"), outputs=("on", "momentum"))
def squeeze(high, low, close, length=20, bb_mult=2.0, kc_mult=1.5):
    """1 while the Bollinger Bands sit inside the Keltner channel, plus momentum."""
    bb = ta.bbands(close, length, bb_mult)
    kc = ta.keltner(high, low, close, length, kc_mult)
    on = ((bb["upper"] < kc["upper"]) & (bb["lower"] > kc["lower"])).astype(float)
    on[bb["mid"].isna() | kc["mid"].isna()] = float("nan")
    mid = (ta.highest(high, length) + ta.lowest(low, length)) / 2
    momentum = close - (mid + ta.sma(close, length)) / 2
    return pd.DataFrame({"on": on, "momentum": momentum})
