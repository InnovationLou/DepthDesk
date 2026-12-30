"""Build verified DDEVT001 event streams for DepthDesk Nasdaq full-depth replays.

    python tools/itch_events.py data/nasdaq/2026-06-12/source/SOXX-SOXL.bin.gz \
        data/nasdaq/2026-06-12/full-depth --output build/event-export

The original order references are resolved from the day's first message even
for excerpts. Each 100 ms frame is only a storage boundary. Event timestamps
are nanoseconds from the start of that frame, in original tape order.
"""
import argparse
from bisect import bisect_left, insort
from collections import Counter
import csv
from datetime import date
import gzip
from pathlib import Path
import struct
import tempfile

from audit_itch import FRAME, HEADER, Orders, integer, px, read_identity, stamp
from itch_replay import messages, price

FILE = struct.Struct("<8s8sB")
BLOCK = struct.Struct("<qiiii")
EVENT = struct.Struct("<iQiiiiBq")
CHANGE = struct.Struct("<iiiB")
SOURCE_NASDAQ = 1


def tape(source, symbol):
    locate = None
    previous = -1
    with (gzip.open if source.suffix == ".gz" else open)(source, "rb") as stream:
        for sequence, msg in messages(stream):
            kind = chr(msg[0])
            if kind == "R" and msg[11:19].rstrip().decode("ascii") == symbol:
                locate = msg[1:3]
            if msg[1:3] != locate or kind not in "AFDUXECPQB":
                continue
            ns = integer(msg, 5, 6)
            if ns < previous:
                raise ValueError(f"{symbol}: time reversed at sequence {sequence}")
            previous = ns
            yield ns, sequence, kind, msg


class Ladder:
    """Track aggregate whole-cent levels. Keep subcent orders in Orders.live."""

    def __init__(self, bid):
        self.bid = bid
        self.prices = []
        self.sizes = {}
        self.cache = None

    def best(self):
        return self.prices[-1 if self.bid else 0] if self.prices else 0

    def update(self, tick, delta):
        before = self.sizes.get(tick, 0)
        after = before + delta
        if not 0 <= after <= 16777216:
            raise ValueError(f"Invalid aggregate at {tick}: {before} + {delta}")
        if after:
            if not before:
                insort(self.prices, tick)
            self.sizes[tick] = after
        else:
            self.prices.pop(bisect_left(self.prices, tick))
            del self.sizes[tick]
        self.cache = None
        return CHANGE.pack(tick, before, after, self.bid)

    def encoded(self):
        if self.cache is None:
            ticks = reversed(self.prices) if self.bid else self.prices
            self.cache = "|".join(f"{price(p)}:{self.sizes[p]}" for p in ticks)
        return self.cache


class Book:
    def __init__(self):
        self.orders = Orders()
        self.bid, self.ask = Ladder(True), Ladder(False)
        self.omitted = 0

    def update(self, kind, msg):
        # A replacement is one atomic event. Its old and new references may
        # point to the same price, which requires just one before/after pair.
        ref = integer(msg, 11, 8)
        old = self.orders.live[ref] if kind in "DUXEC" else None
        trade = self.orders.update(msg, kind)
        if kind == "U":
            ref = integer(msg, 19, 8)
        new = self.orders.live.get(ref) if kind in "AFUXEC" else None
        deltas = Counter()
        for record, sign in ((old, -1), (new, 1)):
            if record:
                side, shares, raw = record
                deltas[side, raw] += sign * shares
        changes = bytearray()
        for (side, raw), delta in deltas.items():
            if raw % 100:
                self.omitted += 1
                continue
            ladder = self.bid if side == "B" else self.ask
            changes.extend(ladder.update(raw // 100, delta))
        return trade, changes


def write_replay(source, path, out):
    day, symbol, first = read_identity(path)
    epoch = (date.fromisoformat(day) - date(1970, 1, 1)).days * 86400000
    if not 1 <= len(symbol) <= 8:
        raise ValueError(f"Invalid symbol {symbol}")
    book = Book()
    source_rows = tape(source, symbol)
    pending = next(source_rows, None)
    while pending and pending[0] < first * FRAME:
        book.update(pending[2], pending[3])
        pending = next(source_rows, None)
    stats = Counter()
    book.omitted = 0
    out.parent.mkdir(parents=True, exist_ok=True)
    with path.open(encoding="ascii") as main, path.with_suffix(".prints.csv").open(
            encoding="ascii", newline="") as ledger, out.open("wb") as dest:
        main.readline()
        if ledger.readline().rstrip() != HEADER:
            raise ValueError(f"{symbol}: unexpected prints header")
        prints = csv.reader(ledger)
        dest.write(FILE.pack(b"DDEVT001", symbol.encode("ascii"), SOURCE_NASDAQ))
        for frame, row in enumerate(main, first):
            begin = frame * FRAME
            ts = stamp(day, begin, 3)
            bid, ask = book.bid.best(), book.ask.best()
            events, changes, trades = bytearray(), bytearray(), []
            while pending and pending[0] < begin + FRAME:
                ns, seq, kind, msg = pending
                before_bid, before_ask = book.bid.best(), book.ask.best()
                if kind in "ECPQ":
                    raw_bid = book.orders.best(book.orders.bids)
                    raw_ask = book.orders.best(book.orders.asks)
                trade, delta = book.update(kind, msg)
                changes.extend(delta)
                trade_index = -1
                if trade:
                    raw, size, direction, match = trade
                    rounded = price((raw + 50) // 100)
                    expected = [stamp(day, ns, 9), px(raw), str(size), direction, px(raw_bid),
                                px(raw_ask), kind, str(seq), str(match), ts, rounded, symbol]
                    if next(prints, None) != expected:
                        raise ValueError(f"{symbol}: prints mismatch at sequence {seq}")
                    trade_index = len(trades)
                    trades.append(f"{rounded}:{size}:{direction}")
                    stats["trades"] += 1
                after_bid, after_ask = book.bid.best(), book.ask.best()
                if after_bid and after_ask and after_bid >= after_ask:
                    raise ValueError(f"{symbol}: locked or crossed book at sequence {seq}")
                events.extend(EVENT.pack(ns - begin, seq, after_bid, after_ask, trade_index,
                                         len(changes) // CHANGE.size, ord(kind), 0))
                stats["quotes"] += (before_bid, before_ask) != (after_bid, after_ask)
                stats[kind] += 1
                pending = next(source_rows, None)
            if not pending:
                raise ValueError(f"{symbol}: incomplete message coverage at {ts}")
            expected = (f"{ts},{symbol},{book.bid.encoded()},{book.ask.encoded()},"
                        f"{'|'.join(trades)},OK")
            if row.rstrip() != expected:
                raise ValueError(f"{symbol}: closing depth or trade mismatch at {ts}")
            ne, nc = len(events) // EVENT.size, len(changes) // CHANGE.size
            dest.write(BLOCK.pack(epoch + frame * 100, bid, ask, ne, nc))
            dest.write(events)
            dest.write(changes)
            stats["frames"] += 1
            stats["events"] += ne
            stats["changes"] += nc
            stats["peak_events"] = max(stats["peak_events"], ne)
            stats["peak_changes"] = max(stats["peak_changes"], nc)
        if next(prints, None) is not None:
            raise ValueError(f"{symbol}: extra rows in prints ledger")
    source_rows.close()
    stats["subcent_changes_omitted"] = book.omitted
    return dict(stats)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("replays", type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    paths = sorted(args.replays.rglob("*-full.csv"))
    if len({read_identity(p)[0] for p in paths}) != 1:
        parser.error("Expected *-full.csv replays for a single trading day")
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as tmp:
        for path in paths:
            relative = path.relative_to(args.replays).with_suffix(".events")
            stats = write_replay(args.source, path, Path(tmp) / relative)
            print(relative, stats, flush=True)
        for result in Path(tmp).rglob("*.events"):
            target = args.output / result.relative_to(tmp)
            target.parent.mkdir(parents=True, exist_ok=True)
            result.replace(target)


if __name__ == "__main__":
    main()
