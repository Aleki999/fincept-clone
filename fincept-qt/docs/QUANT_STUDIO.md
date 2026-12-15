# Quant Studio

Quant Studio is the terminal's strategy workbench. In one screen you can:

- write strategies and custom indicators in Python
- backtest them against several data sources
- stress-test them with a parameter sweep, walk-forward analysis and Monte Carlo
- run the same strategy file live against a paper account

Open it from **Navigate › Trading & Portfolio › Quant Studio**, the command bar (`qs`, `quant`, `studio`), or the **Quant Lab** perspective.

```
┌ toolbar: source · symbol · timeframe · range · capital · commission · slippage ─────────────┐
│ ▶ Run   Optimize   Walk-forward   Monte Carlo   ● Go live (paper)   Cancel   Import data    │
├──────────────┬──────────────────────────────────────────────────────────┬──────────────────┤
│ WORKSPACE    │ editor tabs (Ctrl+Enter / F5 runs, Ctrl+S saves)         │ PARAMETERS       │
│  Strategies  ├──────────────────────────────────────────────────────────┤  value · sweep   │
│  Indicators  │ Overview · Chart · Trades · Optimize · Walk-forward ·    │ ROBUSTNESS       │
│  Data library│ Monte Carlo · Live · Indicators · Console                │  objective, folds│
└──────────────┴──────────────────────────────────────────────────────────┴──────────────────┘
```

## Where your files live

The workspace is `FINCEPT_DATA_DIR/quant_studio/`. `QUANT_STUDIO_HOME` overrides it, and `~/.fincept/quant_studio` is used when neither is set.

| Folder | Contents |
|---|---|
| `strategies/` | one or more `Strategy` classes per `.py` file |
| `indicators/` | `@indicator` functions, loaded into every run |
| `data/` | the local data library (`<SYMBOL>_<timeframe>.csv` or `.parquet`) |
| `runs/` | every backtest's full result as JSON |

On first use the workspace is seeded with templates:

- strategies: SMA crossover, RSI mean reversion, Donchian breakout with an ATR trailing stop and risk-based sizing, Bollinger reversion, and a squeeze breakout that uses a custom indicator
- indicators: a volatility squeeze, volatility-adjusted momentum, and a high/low midline

## Writing a strategy

```python
from quant_studio import Strategy, ta


class SmaCross(Strategy):
    params = {"fast": 20, "slow": 50}          # shown in the Parameters panel

    def init(self):                            # declare indicators once
        self.fast = self.I(ta.sma, self.data.close, self.p.fast)
        self.slow = self.I(ta.sma, self.data.close, self.p.slow)

    def next(self):                            # after every bar closes
        if self.crossed_above(self.fast, self.slow):
            self.buy()
        elif self.crossed_below(self.fast, self.slow):
            self.exit()
```

### Reading data

| Expression | Meaning |
|---|---|
| `self.data` | the full OHLCV frame (pandas). Use it in `init` to build indicators |
| `self.close[0]`, `self.close[1]` | this bar's close, and the previous bar's. Also `open`, `high`, `low`, `volume` |
| `self.close.last(20)` | the last 20 values, oldest first |
| `line[-1]` | raises `LookaheadError`: future bars cannot be read |
| `self.p.<name>` | a parameter, after the Parameters panel's overrides |
| `self.i`, `self.time` | bar index and timestamp |
| `self.state` | a dict that survives between bars (and live re-inits) |

Lines compare by their current value, so `self.close > self.ma` and `self.rsi[0] < 30` both work.

### Indicators

`self.I(func, *args, name=None, overlay=None, plot=True, **kwargs)` runs `func` once over the whole history and returns a line. For several outputs it returns a group:

```python
self.bb = self.I(ta.bbands, self.data.close, 20, 2.0)
self.bb.upper[0], self.bb.mid[0], self.bb.lower[0]
self.sq = self.I("squeeze", length=20)   # a name feeds the OHLCV columns it declares
```

**Built-in indicators** (`ta.<name>`):

| Group | Indicators |
|---|---|
| Moving averages | `sma`, `ema`, `wma`, `hma`, `vwap` |
| Bands and channels | `bbands`, `donchian`, `keltner`, `supertrend` |
| Momentum | `rsi`, `macd`, `stoch`, `roc`, `cci`, `williams_r`, `adx` |
| Volatility | `true_range`, `atr`, `stdev`, `hist_vol`, `zscore` |
| Volume | `obv`, `mfi` |
| Utility | `highest`, `lowest` |

`ta.crossover(a, b)` and `ta.crossunder(a, b)` return boolean series. The **Indicators** tab lists every indicator with its inputs, parameters and source file.

### Orders

| Call | Effect at the next bar's open |
|---|---|
| `self.buy(size=None, pct=None, sl=None, tp=None, tag="")` | go long, closing any short first |
| `self.sell(...)` | go short, closing any long first (when Shorts is on) |
| `self.exit(tag="")` or `self.position.close()` | flatten |
| `self.set_stops(sl=..., tp=...)` | move the open position's stop and target |

- `size` is a number of units, and `pct` is a share of equity.
- With neither, the order uses all equity.
- A bare `buy()` while you are already long does nothing; pass a size to add to the position.
- `self.position` exposes `qty`, `avg_price`, `is_long`, `is_short`, `is_flat`, `entry_bar`, `sl` and `tp`.
- `self.equity` and `self.cash` are marked at each close.

### Output

- `self.log("text")` writes to the Console. In a backtest these lines also go into the run's JSON.
- `self.plot("name", value, overlay=False)` adds a series to the chart.
- Override `on_fill(fill)` and `on_stop()` to react to fills and to the end of the run.

## Custom indicators

Create one with **+ Indicator**, or drop a `.py` file into `indicators/`:

```python
from quant_studio import indicator, ta


@indicator("hl_mid", overlay=True, inputs=("high", "low"))
def hl_mid(high, low, length=20):
    """Midpoint of the highest high and lowest low."""
    return (high.rolling(length).max() + low.rolling(length).min()) / 2
```

- `inputs` names the OHLCV columns passed in, in order.
- The keyword arguments are the indicator's parameters.
- Return a Series, or a DataFrame for several lines (declare them in `outputs`).
- With the file open, **Run** (or Ctrl+Enter) previews it on the chart.
- Once the file is saved, every strategy can call it as `ta.hl_mid(...)` or `self.I("hl_mid")`.
- A file that fails to load is reported in the Console, and the other files still load.

Keep indicators causal: a value at bar *t* may only use data up to *t*. The built-ins are tested for this.

## How a backtest fills

On each bar:

1. Orders placed after the previous bar closed fill at this bar's **open**.
2. Slippage moves the fill price against you, and commission is charged on the notional.
3. Stop-loss and take-profit are checked against this bar's range:
   - a gap through the level fills at the open
   - otherwise the fill is at the level
   - if the stop and the target are both touched in the same bar, the stop is assumed to fill first
4. Equity is marked at the close, then `next()` runs.

A decision can therefore never trade at a price it has already seen.

**Overview** reports:

- return and CAGR against buy & hold
- Sharpe, Sortino and Calmar
- volatility, maximum drawdown and its length
- per-bar VaR and CVaR (95%)
- alpha and beta against the instrument
- time in market
- trade statistics: win rate, profit factor, expectancy, best and worst trade, losing streak, commission paid

**Trades** lists every trade with its maximum adverse and favourable excursion (MAE and MFE).

## Robustness

- **Optimize** sweeps the ranges in the Parameters panel's *Sweep* column:
  - `5:50:5` means start, stop and step
  - `10,20,50` is a list
  - sweeps are capped at 2,000 combinations, ranked by the chosen objective
  - **Use selected row's parameters** copies a row into the values
- **Walk-forward** splits the history into folds:
  - with sweep ranges set, it re-optimises on each in-sample part and trades the next unseen slice
  - without ranges, it tests your fixed parameters slice by slice
  - each out-of-sample slice is warmed up on earlier bars, but only the out-of-sample part is traded and scored
  - **Walk-forward efficiency** is OOS Sharpe ÷ IS Sharpe; values above about 0.5 suggest the edge survives unseen data
- **Monte Carlo** resamples the backtest's trades:
  - *bootstrap* draws trades with replacement
  - *shuffle* keeps the same trades in a new order, which shows the path and drawdown risk
  - it reports return and drawdown percentiles, the probability of a loss, and the probability of a drawdown beyond the ruin threshold
  - it assumes each trade used the whole account (the default sizing)

## Data sources

| Source | Notes |
|---|---|
| Synthetic | deterministic random walk per symbol, works offline; also has a live feed |
| Local data library | any CSV or Parquet with a timestamp and OHLC(V) columns; **Import data** fills it from another source |
| Yahoo Finance | needs `yfinance` (`pip install yfinance`); live mode polls 1-minute bars |
| LSE Data | London Strategic Edge market data through the `lse-data` client (`pip install "lse-data[frames]"`), keyed by `LSE_API_KEY` |

For LSE Data, add your key in **Settings › Credentials** as *LSE Data (London Strategic Edge)*. Symbols use the catalogue spelling: `AAPL`, `EUR_USD`, `BTCUSDT`, `ESZ6`.

Quant Studio runs your code in a Python process that receives only `LSE_API_KEY`. No other stored credential reaches strategy code.

## Live (paper)

**Go live** does the following:

1. Loads recent history for the source, symbol and timeframe, and replays it through the strategy without trading, so the indicators are warm.
2. Streams ticks and builds bars from them.
3. Runs `next()` on every closed bar against a local paper account, with the same fill rules as a backtest.

The Live tab shows the quote, the candles with your indicators, paper equity, and every fill. **No order reaches a broker.** Routing to a real account goes through the terminal's existing broker integrations.

## Running the engine without the terminal

The engine is a plain Python package (`scripts/quant_studio`) driven by a JSON protocol:

```bash
echo '{"cmd":"backtest","path":"my_strategy.py","data":{"source":"synthetic","symbol":"DEMO","timeframe":"1d"}}' \
  | python scripts/quant_studio_cli.py
```

- Commands: `workspace`, `inspect`, `backtest`, `optimize`, `walkforward`, `montecarlo`, `indicator`, `import`, `live`.
- The result is one JSON object on stdout.
- `live` streams one JSON event per line.
- Progress goes to stderr as `PROGRESS n/total`.

The tests run with:

```bash
python -m pytest scripts/quant_studio/tests -q
```
