# Quant Studio

Quant Studio is the terminal's strategy workbench. In one screen you can:

- write strategies and custom indicators in Python
- backtest them against several data sources
- stress-test them with a parameter sweep, walk-forward analysis and Monte Carlo
- run the same strategy file live: on a local simulation, or sending orders to any broker account connected in the terminal (paper or live)

Open it from **Navigate › Trading & Portfolio › Quant Studio**, the command bar (`qs`, `quant`, `studio`), or the **Quant Lab** perspective.

```
┌ toolbar: source · symbol · timeframe · range · capital · commission · slippage ─────────────┐
│ ▶ Run   Optimize   Walk-forward   Monte Carlo   ● Go live   Cancel   Import data            │
├──────────────┬──────────────────────────────────────────────────────────┬──────────────────┤
│ WORKSPACE    │ editor tabs (Ctrl+Enter / F5 runs, Ctrl+S saves)         │ PARAMETERS       │
│  Strategies  ├──────────────────────────────────────────────────────────┤  value · sweep   │
│  Indicators  │ Overview · Chart · Trades · Optimize · Walk-forward ·    │ ROBUSTNESS       │
│  Data library│ Monte Carlo · Live · Indicators · Console                │  objective, folds│
│              │                                                          │ LIVE EXECUTION   │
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

### Financing (forex swap)

If the bars have a `carry` column, open positions earn or pay interest every bar, the way a forex broker's overnight swap does. `carry` is the annual % a **long** position earns: the base currency's interest rate minus the quote currency's (EURUSD with euro rates at 2% and dollar rates at 4% has carry -2). Shorts get the opposite. Interest accrues by calendar time, so a position held over a weekend earns three days. `financing_markup_pct` in the config charges the broker's markup (annual %) on any open position. The total appears in the statistics as **financing**; it is in the equity curve but not in each trade's P&L. A CSV in the data library can include the column.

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
| Local data library | any CSV or Parquet with a timestamp and OHLC(V) columns, plus an optional `carry` column (see Financing); **Import data** fills it from another source |
| Yahoo Finance | needs `yfinance` (`pip install yfinance`); live mode polls 1-minute bars |
| LSE Data | London Strategic Edge market data through the `lse-data` client (`pip install "lse-data[frames]"`), keyed by `LSE_API_KEY` |
| Interactive Brokers | real-time and historical prices from IBKR's Client Portal Gateway on this computer; no key (see below) |

For LSE Data, add your key in **Settings › Credentials** as *LSE Data (London Strategic Edge)*. Symbols use the catalogue spelling: `AAPL`, `EUR_USD`, `BTCUSDT`, `ESZ6`.

### Interactive Brokers

Fincept and Quant Studio talk to IBKR through IBKR's **Client Portal Gateway**, a small program from IBKR that runs on your computer (it needs Java).

1. Start the gateway and log in at `https://localhost:5000` in your browser. Log in with your **paper** username to trade paper money, or your real one for real money: the gateway login decides, not Fincept.
2. In **Accounts**, add **IBKR** with your account ID (`U…`, or `DU…` for paper) and the gateway URL. Set the account to LIVE in Equity Trading so its orders go to the gateway; Fincept's own PAPER mode never reaches IBKR.
3. In Quant Studio pick **Interactive Brokers** as the source. Quant Studio uses the gateway URL of the IBKR account picked under LIVE EXECUTION, else of your first IBKR account, else `https://localhost:5000`.

Symbols can be written `RY.TO` (Yahoo style: `.TO` TSX, `.V` TSX Venture), `TSX:RY`, or `RY` with the **Exchange** under LIVE EXECUTION. A symbol listed in more than one place (RY trades on TSX and NYSE) needs the exchange; the error lists the choices.

- **History:** the most recent ~1,000 bars of the timeframe IBKR returns per request (about 2 days of 1m bars, 3 years of daily), regular trading hours. For longer backtests use Yahoo, or **Import data** repeatedly into the library.
- **Live:** the last price is read once a second; quotes marked as a previous close (market shut) are skipped. Real-time prices need IBKR market-data subscriptions on your account; without them IBKR sends delayed data or none.
- **Contract lookup:** IBKR orders need IBKR's contract id. When the execution account is IBKR and the broker symbol has none, **Go live** looks it up through the gateway, shows the company name in the confirmation, and sends orders as `TSX:RY:<conid>`. You can also type `EXCHANGE:SYMBOL:CONID` yourself.
- Only a gateway on this computer (`localhost`, `127.0.0.1`) is accepted, because its certificate is self-signed and is not verified.

Quant Studio runs your code in a Python process that receives only `LSE_API_KEY`. No other stored credential reaches strategy code.

## Forward test (paper trading daily strategies)

A forward test paper trades a strategy on the bars that complete **after** you start it. It suits daily and other slow strategies, where a live session would have to stay open for weeks.

1. Open the strategy, set the source, symbol, timeframe, capital and costs, then choose **Forward test › Update / start forward test**. If none exists for this strategy and instrument, you are asked to start one.
2. Starting locks the code, parameters, instrument, capital and costs. Editing the file afterwards does not change the test; Quant Studio warns you if the file differs, and **Start over** replaces the test with the current version.
3. Choose **Update** whenever you like. It downloads the bars, leaves out the bar still forming, and replays the locked strategy by the backtest's rules: decide at a bar's close, fill at the next open, stops checked within each bar. Bars before the start only warm the indicators up; their signals are not traded.

The results fill the usual Overview, Chart and Trades tabs. The headline gives the paper equity, the open position and the order the strategy wants at the next open, which you can place by hand at a broker if you like. Nothing needs to stay running, and restarts lose nothing.

Each test is a file in `<workspace>/forward/`. Every update that sees a new bar or a different equity adds a line to its history, so if the data source later revises past prices, the change shows up against what was reported before. Synthetic data cannot be forward tested.

## Live

**Go live** does the following:

1. Loads recent history for the source, symbol and timeframe, and replays it through the strategy without trading, so the indicators are warm.
2. Streams ticks and builds bars from them.
3. Runs `next()` on every closed bar.

Where the orders go is set under **LIVE EXECUTION** in the right panel.

### Local simulation (default)

The strategy trades a local paper account with the same fill rules as a backtest: an order placed after a bar closes fills at the next bar's open. Nothing leaves the process.

### A broker account

Pick any account connected in **Accounts**: the built-in paper account, a broker's paper venue, or a live account. Accounts marked **LIVE** trade real money.

| Field | Meaning |
|---|---|
| Broker sym | The broker's symbol, when it differs from the data feed's (e.g. data `RELIANCE.NS`, broker `RELIANCE`). Empty uses the data symbol. For IBKR the contract id is looked up for you. |
| Exchange | The broker exchange for the order (the broker's own list, or type one). |
| Product | Intraday, Delivery, Margin or MTF. |
| Max pos | **Required.** The most units this run may hold, long or short. The strategy sizes from **Capital** as usual and is capped to this. |
| Max orders | Execution halts after this many orders in one run. |
| Fractional qty | Send fractional quantities (only for brokers and instruments that take them). Otherwise quantities are whole units. |

How it works:

- The strategy keeps a **shadow account**. A decision made at a bar's close is acted on at that close (not at the next open), and stop-loss / take-profit levels are checked on **every tick**.
- Each time the shadow position changes, the terminal sends the market orders that take *this run's* position at the broker to the same target. A reversal is sent as a close, then an open.
- Every order goes through the terminal's normal order path: validation, risk gate, rate limits, idempotency and the audit log. Orders carry the source `script:quant_studio/<Strategy>`.
- If the account is in **Semi-Auto**, every order waits for approval in the **Action Center**. If you reject one, the run accepts the difference and does not ask again for the same order.
- The run's position moves only by fills read back from the broker's order book.
- A position the account already held in the symbol is reported when the run starts and is never traded or flattened.

The run **halts**, and sends no more strategy orders, when:

- an order is rejected
- a fill cannot be confirmed within about 30 seconds
- the order limit is reached
- you press Stop

**Flatten** closes exactly the quantity this run opened. It is sent as a kill-switch order, so it is never held for approval, and it works while halted or after the run has stopped. When you press **Stop** while the run holds a position, you are asked whether to flatten it or keep it.

Before starting, a confirmation lists the account, instrument, limits and signal source. For a LIVE account the button reads **Send real orders**, and Enter defaults to Cancel. Synthetic data cannot drive a LIVE account.

The Live tab shows two tables:

- the strategy's own (shadow) fills
- the broker orders with their status: sending, awaiting approval, accepted, filled, rejected or unconfirmed

**Limits to know before trading real money:**

- Stops and targets are market orders sent by the terminal. Nothing rests at the broker. If the terminal, the data feed or the network stops, so does protection, and the position stays open until you close it (here, in the broker's own app, or with the terminal's kill switch).
- Signals come from the data feed you picked. With IBKR as both source and account, signals and fills come from the same broker; with any other pairing fills can differ from the prices the strategy saw, so watch the gap between the two tables.
- Yahoo prices are delayed. For real money, use a real-time feed.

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
