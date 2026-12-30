"""Rebuild Nasdaq displayed depth from the filtered output of itch_extract.cpp."""
import argparse
from bisect import bisect_left, insort
from collections import Counter
from contextlib import ExitStack
from datetime import date, time
from functools import lru_cache
import gzip
import json
from pathlib import Path
from statistics import median
import struct
import tempfile

HEADER = struct.Struct("<QH")
ADD = struct.Struct(">QcI8sI")
REPLACE = struct.Struct(">QQII")
REDUCE = struct.Struct(">QI")
U64 = struct.Struct(">Q")
U32 = struct.Struct(">I")
FRAME_NS = 100_000_000


def frames(text):
    t = time.fromisoformat(text)
    if t.microsecond or t.tzinfo:
        raise ValueError("use HH:MM:SS in Eastern time")
    return (t.hour * 3600 + t.minute * 60 + t.second) * 10


def stamp(frame):
    return f"{frame // 36000:02}:{frame // 600 % 60:02}:{frame // 10 % 60:02}.{frame % 10}00"


def depth_limit(value):
    if value.lower() == "all":
        return None
    return int(value)


@lru_cache(maxsize=65536)
def price(cents):
    return f"{cents // 100}.{cents % 100:02}"


def messages(source):
    last = 0
    while header := source.read(HEADER.size):
        seq, n = HEADER.unpack(header)
        data = source.read(n)
        if seq <= last or len(data) != n or n < 11:
            raise ValueError(f"invalid filtered message at sequence {seq}")
        last = seq
        yield seq, data


class Book:
    def __init__(self, symbol, day, start, stop, levels, output):
        self.symbol = symbol
        self.day = day
        self.start, self.stop, self.next = start, stop, start
        self.levels = levels
        self.output = output
        self.output.write("timestamp,symbol,bids,asks,trades,end\n")
        self.orders = {}
        self.sizes = {b"B": {}, b"S": {}}
        self.prices = {b"B": [], b"S": []}
        self.trades = []
        self.counts = Counter()
        self.previous = -1
        self.locate = None
        self.dirty = True
        self.depths = {"bid": [], "ask": []}
        self.omitted = {"bid": Counter(), "ask": Counter()}
        self.current_depth = {}

    def report(self):
        result = dict(self.counts, locate=self.locate)
        if self.levels is None:
            for side, counts in self.depths.items():
                result[side] = {
                    "min_levels": min(counts),
                    "median_levels": median(counts),
                    "max_levels": max(counts),
                    "omitted_subcent_frames_by_usd": {
                        f"{p // 10000}.{p % 10000:04d}": n for p, n in self.omitted[side].items()
                    },
                }
        return result

    def add(self, order, side, qty, tick):
        # Keep the native 1/10000 USD precision even for very distant levels.
        if order in self.orders or qty <= 0 or tick <= 0:
            raise ValueError(f"duplicate or invalid displayed order {order} {qty} {tick}")
        self.orders[order] = side, tick, qty
        sizes = self.sizes[side]
        if tick not in sizes:
            insort(self.prices[side], tick)
        sizes[tick] = sizes.get(tick, 0) + qty
        self.dirty = True

    def remove(self, order, qty=None):
        side, tick, available = self.orders[order]
        if qty is None:
            qty = available
        if not 0 < qty <= available:
            raise ValueError(f"invalid reduction for order {order}")
        if available == qty:
            del self.orders[order]
        else:
            self.orders[order] = side, tick, available - qty
        sizes = self.sizes[side]
        sizes[tick] -= qty
        if sizes[tick] == 0:
            del sizes[tick]
            prices = self.prices[side]
            prices.pop(bisect_left(prices, tick))
        self.dirty = True
        return side, tick

    def trade(self, p, qty, side="N"):
        if self.previous < self.start or not qty:
            return
        if p <= 0:
            raise ValueError("invalid execution price")
        self.counts["rounded_trades"] += int(p % 100 != 0)
        self.counts["shares"] += qty
        self.counts["trades"] += 1
        self.counts[side] += 1
        self.trades.append(f"{price((p + 50) // 100)}:{qty}:{side}")

    def snapshot(self):
        bids = self.prices[b"B"][::-1] if self.levels is None else self.prices[b"B"][-self.levels:][::-1]
        asks = self.prices[b"S"][:self.levels]
        if bids and asks and bids[0] >= asks[0]:
            raise ValueError(f"{self.symbol} locked/crossed at {stamp(self.next)}")

        def encode(side, ticks, sizes):
            subcent = [t for t in ticks if t % 100]
            if subcent and self.levels is not None:
                raise ValueError(f"sub-cent depth in selected levels at {stamp(self.next)}")
            if self.levels is None:
                # Never round resting orders: an artificial cent level could
                # merge unrelated orders or change the observed spread.
                if subcent:
                    ticks = [t for t in ticks if not t % 100]
                if len(ticks) > 4096 and abs(ticks[-4097] - ticks[0]) >= 12800:
                    raise ValueError(f"{side} exceeds 4096 remote levels at {stamp(self.next)}")
                self.current_depth[side] = (len(ticks), subcent)
            return "|".join(f"{price(t // 100)}:{sizes[t]}" for t in ticks)

        self.cache = encode("bid", bids, self.sizes[b"B"]) + "," + encode("ask", asks, self.sizes[b"S"])
        self.dirty = False

    def flush(self, until):
        while self.next < min(until, self.stop):
            if self.dirty:
                self.snapshot()
            if self.cache == "," and not self.trades:
                raise ValueError(f"no book at {stamp(self.next)}")
            for side, (depth, omitted) in self.current_depth.items():
                self.depths[side].append(depth)
                self.omitted[side].update(omitted)
            self.output.write(f"{self.day} {stamp(self.next)},{self.symbol},{self.cache},"
                              f"{'|'.join(self.trades)},OK\n")
            self.trades.clear()
            self.next += 1
            self.counts["frames"] += 1

    def process(self, d):
        k = d[:1]
        if k == b"B":
            raise ValueError("broken trade requires reconciliation before export")
        if k not in (b"A", b"F", b"D", b"U", b"X", b"E", b"C", b"P", b"Q"):
            return
        frame = int.from_bytes(d[5:11], "big") // FRAME_NS
        if frame < self.previous:
            raise ValueError(f"out of order frame {stamp(frame)} after {stamp(self.previous)}")
        if self.previous >= self.stop:
            return
        self.previous = frame
        if frame >= self.next:
            self.flush(frame)
        if frame >= self.stop:
            return
        if frame >= self.start:
            self.counts["messages_" + k.decode()] += 1
        if k in (b"A", b"F"):
            order, side, qty, symbol, p = ADD.unpack_from(d, 11)
            if symbol.rstrip().decode() != self.symbol:
                raise ValueError("directory / order symbol mismatch")
            self.add(order, side, qty, p)
        elif k == b"D":
            self.remove(U64.unpack_from(d, 11)[0])
        elif k == b"U":
            old, new, qty, p = REPLACE.unpack_from(d, 11)
            side, _ = self.remove(old)
            self.add(new, side, qty, p)
        elif k in (b"X", b"E", b"C"):
            order, qty = REDUCE.unpack_from(d, 11)
            side, tick = self.remove(order, qty)
            # Hidden or auction executions can be reported separately. Never
            # count a non-printable C twice, but always deplete its resting order.
            if k == b"E" or (k == b"C" and d[31:32] == b"Y"):
                p = tick if k == b"E" else U32.unpack_from(d, 32)[0]
                self.trade(p, qty, "S" if side == b"B" else "B")
        elif k == b"P":
            # The P side byte has been a constant 'B' since 2014.
            self.trade(U32.unpack_from(d, 32)[0], U32.unpack_from(d, 20)[0])
        elif k == b"Q":
            self.trade(U32.unpack_from(d, 27)[0], U64.unpack_from(d, 11)[0])


def convert(path, outdir, day, start, stop, levels, symbols):
    if not (0 <= start < stop <= 864000 and (levels is None or 1 <= levels <= 4096)):
        raise ValueError("invalid interval or depth")
    if not symbols or any(not s.isascii() or not s.isalnum() for s in symbols):
        raise ValueError("use alphanumeric tickers")
    outdir.mkdir(parents=True, exist_ok=True)
    by_id, books = {}, {}
    with tempfile.TemporaryDirectory(dir=outdir) as work:
        with ExitStack() as stack:
            for s in symbols:
                suffix = ""
                if levels is None:
                    suffix = "-pre-full" if stop <= frames("09:30") else "-full"
                f = Path(work) / f"NASDAQ-{s}-{day}{suffix}.csv"
                stream = stack.enter_context(f.open("w", encoding="ascii", newline=""))
                books[s] = Book(s, day, start, stop, levels, stream)
            op = gzip.open if path.suffix == ".gz" else open
            with op(path, "rb") as source:
                for seq, data in messages(source):
                    locate = data[1:3]
                    if data[:1] == b"R":
                        s = data[11:19].rstrip().decode()
                        if s in books:
                            by_id[locate] = books[s]
                            books[s].locate = int.from_bytes(locate, "big")
                    if locate in by_id:
                        try:
                            by_id[locate].process(data)
                        except (KeyError, ValueError, struct.error) as e:
                            raise ValueError(f"ITCH sequence {seq} {data[:1]}: {e}") from e
            for book in books.values():
                if book.next != stop:
                    raise ValueError(f"missing coverage for {book.symbol}, stopped at {stamp(book.next)}")
        for f in Path(work).glob("*.csv"):
            f.replace(outdir / f.name)
    return {s: book.report() for s, book in books.items()}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--date", required=True, type=date.fromisoformat)
    parser.add_argument("--start", type=frames, default="09:30")
    parser.add_argument("--end", type=frames, required=True, help="exclusive ET bound, HH:MM")
    parser.add_argument("--levels", type=depth_limit, default=None,
                        help="1 to 4096 per side, or all for every whole-cent price (default)")
    parser.add_argument("--symbols", nargs="+", default=["SOXX", "SOXL"])
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    folder = args.output or Path("data/nasdaq") / str(args.date)
    if not args.output:
        if args.levels is None:
            folder /= "full-depth"
        elif args.levels != 50:
            folder /= f"levels-{args.levels}"
        if args.end <= frames("09:30"):
            folder /= "premarket"
    print(json.dumps(convert(args.source, folder, args.date, args.start, args.end,
                             args.levels, args.symbols), indent=2))
