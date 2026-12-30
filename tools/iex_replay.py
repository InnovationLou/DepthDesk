"""Convert iex_extract's filtered IEX DEEP 1.0 records to DepthDesk CSV.

Example (run after the upstream gzip and iex_extract have both succeeded):
    python tools/iex_replay.py both.bin.gz --date 2026-12-28 --extract-log extract.log

Times are Eastern. The CSV labels the start of each half-open 100 ms window.
The source contains just the displayed book and executions on IEX.
https://www.iex.io/resources/trading/market-data
https://www.iex.io/legal/hist-data-terms
"""

import argparse
import gzip
import io
import json
import re
import struct
import sys
from contextlib import ExitStack
from datetime import date, datetime, time, timedelta, timezone
from functools import lru_cache
from pathlib import Path
from tempfile import TemporaryDirectory


HEADER = struct.Struct("<QHcBQ8s")  # sequence and length, then the DEEP common fields
LEVEL = struct.Struct("<Iq")
TRADE = struct.Struct("<IqQ")
STEP_NS = 100_000_000


def eastern_midnight(day):
    # US rules since 2007, for trading days only. Works on Windows without tzdata.
    march = day.replace(month=3, day=8)
    november = day.replace(month=11, day=1)
    start = march + timedelta(days=6 - march.weekday())
    finish = november + timedelta(days=6 - november.weekday())
    offset = -4 if start <= day < finish else -5
    return datetime.combine(day, time(), timezone(timedelta(hours=offset)))


def messages(path):
    # The extractor has already checked continuity on the *unfiltered* stream.
    # Sequence gaps here are expected because other symbols have been removed.
    opener = gzip.open if path.suffix.lower() == ".gz" else open
    with opener(path, "rb") as source, io.BufferedReader(source, 1 << 20) as stream:
        prev = 0
        while head := stream.read(HEADER.size):
            if len(head) != HEADER.size:
                raise ValueError(f"partial record header after sequence {prev}")
            seq, size, kind, flag, stamp, symbol = HEADER.unpack(head)
            if seq <= prev or size < 18:
                raise ValueError(f"invalid sequence or message size at {seq} after {prev}")
            payload = stream.read(size - 18)
            if len(payload) != size - 18:
                raise ValueError(f"truncated DEEP message at {seq}")
            yield seq, kind, flag, stamp, symbol, payload
            prev = seq


@lru_cache(maxsize=8192)
def dollars(cents):
    if not 0 < cents <= 1_000_000_000:
        raise ValueError(f"price out of range: {cents} cents")
    return f"{cents // 100}.{cents % 100:02d}"


def encode_side(book, bids):
    prices = sorted(book, reverse=bids)
    if len(prices) > 4096 and abs(prices[-4097] - prices[0]) >= 128:
        raise ValueError("DepthDesk cannot represent this many remote levels")
    return "|".join(f"{dollars(p)}:{book[p]}" for p in prices)


class Replay:
    def __init__(self, symbol, start, end):
        self.symbol = symbol
        self.start = int(start.timestamp()) * 1_000_000_000
        self.end = int(end.timestamp()) * 1_000_000_000
        self.frames = (self.end - self.start) // STEP_NS
        self.clock = start
        self.trades = {}
        self.prints = {}
        self.breaks = set()
        self.rounded = self.shares = self.ntrades = 0
        self.first = self.last = None
        self.bids, self.asks = {}, {}
        self.pending = []
        self.updates = self.rth_updates = self.frame = 0
        self.last_commit = 0

    def inspect(self, seq, kind, stamp, payload):
        self.first = stamp if self.first is None else min(stamp, self.first)
        self.last = stamp if self.last is None else max(stamp, self.last)
        if kind in (b"T", b"B"):
            if len(payload) != TRADE.size:
                raise ValueError(f"bad trade length at {seq}")
            qty, price, trade_id = TRADE.unpack(payload)
            if not 0 < qty <= 2_147_483_647 or price <= 0:
                raise ValueError(f"bad trade at {seq}")
            if kind == b"T":
                if trade_id in self.trades:
                    raise ValueError(f"duplicate trade {trade_id} at {seq}")
                self.trades[trade_id] = (stamp, qty, price)
            else:
                if trade_id in self.breaks or self.trades.get(trade_id, ())[1:] != (qty, price):
                    raise ValueError(f"unmatched or repeated trade break {trade_id} at {seq}")
                self.breaks.add(trade_id)
        elif kind not in (b"5", b"8", b"D", b"H", b"O", b"P", b"E", b"A", b"I", b"X"):
            raise ValueError(f"unrecognized DEEP message {kind!r} at {seq}")

    def prepare(self, output):
        if self.first is None or self.first > self.start or self.last < self.end:
            raise ValueError(f"{self.symbol}: source does not span requested times")
        # Scan the entire day before writing, including late breaks. Trade and
        # book timestamps need not be monotonic relative to one another.
        for trade_id, (stamp, qty, price) in self.trades.items():
            if trade_id not in self.breaks and self.start <= stamp < self.end:
                index = (stamp - self.start) // STEP_NS
                self.prints.setdefault(index, []).append(f"{dollars((price + 50) // 100)}:{qty}:N")
                self.ntrades += 1
                self.rounded += price % 100 != 0
                self.shares += qty
        self.output = output
        output.write("timestamp,symbol,bids,asks,trades,end\n")

    def advance(self, stop):
        if self.frame >= stop:
            return
        if self.bids and self.asks and max(self.bids) >= min(self.asks):
            raise ValueError(f"{self.symbol}: locked or crossed snapshot at {self.clock}")
        bids = encode_side(self.bids, True)
        asks = encode_side(self.asks, False)
        while self.frame < stop:
            prints = self.prints.pop(self.frame, ())
            if len(prints) > 8192:
                raise ValueError(f"{self.symbol}: too many prints at {self.clock}")
            ts = self.clock.isoformat(" ", timespec="milliseconds")[:23]
            self.output.write(f"{ts},{self.symbol},{bids},{asks},{'|'.join(prints)},OK\n")
            self.frame += 1
            self.clock += timedelta(milliseconds=100)

    def update(self, seq, kind, flag, stamp, payload):
        if flag not in (0, 1) or len(payload) != LEVEL.size:
            raise ValueError(f"invalid price level update at {seq}")
        qty, price = LEVEL.unpack(payload)
        if price <= 0 or price % 100 or qty > 16_777_216:
            raise ValueError(f"unrepresentable level at {seq}: {price}/10000 x {qty}")
        book = self.bids if kind == b"8" else self.asks
        self.pending.append((book, price // 100, qty))
        self.updates += 1
        self.rth_updates += self.start <= stamp < self.end
        if not flag:
            return
        # DEEP v1.08 pp. 17-18: only expose the new book at Event Flags = 1.
        if stamp < self.last_commit:
            raise ValueError(f"out-of-order book event at {seq}")
        self.last_commit = stamp
        self.advance(min(self.frames, (stamp - self.start) // STEP_NS))
        for side, p, q in self.pending:
            if q:
                side[p] = q
            elif side.pop(p, None) is None:
                raise ValueError(f"{self.symbol}: removal of missing level {p} at {seq}")
        self.pending.clear()

    def finish(self):
        if self.pending or not self.rth_updates:
            raise ValueError(f"{self.symbol}: incomplete event or missing depth updates")
        self.advance(self.frames)
        return dict(frames=self.frame, updates=self.rth_updates, daily_updates=self.updates,
                    trades=self.ntrades, shares=self.shares, rounded_trades=self.rounded,
                    daily_reports=len(self.trades), daily_breaks=len(self.breaks))


def convert(args):
    midnight = eastern_midnight(args.date)
    start = midnight.replace(hour=9, minute=30)
    end = midnight.replace(hour=args.end.hour, minute=args.end.minute)
    if args.date.year < 2007 or args.date.weekday() >= 5 or end <= start:
        raise ValueError("expected a trading day since 2007 and an end time after 09:30")
    if any(not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,7}", s) for s in args.symbols):
        raise ValueError("invalid ticker")
    books = {s.encode().ljust(8): Replay(s, start, end) for s in args.symbols}
    count = 0
    day_ns = int(midnight.timestamp()) * 1_000_000_000
    for seq, kind, flag, stamp, ticker, payload in messages(args.input):
        if ticker not in books or not day_ns <= stamp < day_ns + 86_400_000_000_000:
            raise ValueError(f"unexpected date or symbol at {seq}: {ticker!r}")
        books[ticker].inspect(seq, kind, stamp, payload)
        count += 1
    if args.extract_log:
        match = re.search(r"\bselected=(\d+)\b", args.extract_log.read_text(encoding="utf-8"))
        if not match or int(match[1]) != count:
            raise ValueError(f"{count} records do not match extractor log")

    output = args.output or Path("data/iex") / str(args.date)
    output.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=output) as tmp:
        with ExitStack() as files:
            paths = []
            for replay in books.values():
                path = Path(tmp) / f"IEX-{replay.symbol}-{args.date}.csv"
                replay.prepare(files.enter_context(path.open("w", encoding="ascii", newline="")))
                paths.append(path)
            checked = 0
            for seq, kind, flag, stamp, ticker, payload in messages(args.input):
                if kind in (b"8", b"5"):
                    books[ticker].update(seq, kind, flag, stamp, payload)
                checked += 1
            if checked != count:
                raise ValueError("input changed during conversion")
            stats = {b.symbol: b.finish() for b in books.values()}
        for path in paths:
            path.replace(output / path.name)
    return dict(records=count, date=str(args.date), start="09:30", end=end.strftime("%H:%M"),
                symbols=stats)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, help="filtered .bin or .bin.gz from iex_extract")
    parser.add_argument("--date", required=True, type=date.fromisoformat)
    parser.add_argument("--end", type=lambda s: datetime.strptime(s, "%H:%M").time(),
                        default=time(16), help="exclusive ET close, e.g. 13:00 on early-close days")
    parser.add_argument("--symbols", nargs="+", default=["SOXX", "SOXL"])
    parser.add_argument("--output", type=Path, help="directory, default data/iex/YYYY-MM-DD")
    parser.add_argument("--extract-log", type=Path, help="verify record count against iex_extract stderr")
    try:
        print(json.dumps(convert(parser.parse_args()), indent=2))
    except (ValueError, EOFError, OSError) as exc:
        sys.exit(f"ERROR: {exc}")
