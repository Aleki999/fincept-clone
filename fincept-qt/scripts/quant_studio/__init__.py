"""Quant Studio: write strategies and indicators in Python, backtest them,
stress-test them (optimisation, walk-forward, Monte Carlo) and run them live
on a paper account, all from Fincept Terminal.

    from quant_studio import Strategy, ta, indicator
"""

from quant_studio.indicators import indicator, crossover, crossunder  # noqa: F401
from quant_studio.strategy import Strategy, Line, ta  # noqa: F401
from quant_studio.engine import Config, Engine, run_backtest  # noqa: F401

__version__ = "0.1.0"
__all__ = ["Strategy", "Line", "ta", "indicator", "crossover", "crossunder",
           "Config", "Engine", "run_backtest"]
