"""Independently compare DepthDesk 100 ms prints with Nasdaq TotalView-ITCH 5.0.

Input is itch_extract.cpp's filtered envelope, preserving the original ITCH
payload and global message number. The caller must supply the matching trading
day: ITCH timestamps only count nanoseconds from midnight ET. Compare every
price, share count, direction and position within a frame before publishing
any sidecar. No dependency on the replay exporter or on third-party packages.

python tools/audit_itch.py data/nasdaq/2026-06-12/source/SOXX-SOXL.bin.gz \
    data/nasdaq/2026-06-12/full-depth --output build/audit_raw --window 09:30:32.3 09:31:17.9
"""
import argparse
import csv
import gzip
import heapq
import struct
import tempfile
from collections import Counter, defaultdict
from datetime import datetime, time
from pathlib import Path

SECOND = 1_000_000_000
FRAME = SECOND // 10
HEADER = "timestamp,price,shares,side,bid,ask,type,seq,match,frame,csv_price,symbol"


def stamp(day, ns, digits):
    sec, fraction = divmod(ns, SECOND)
    value = f"{day} {sec // 3600:02}:{sec // 60 % 60:02}:{sec % 60:02}.{fraction:09}"
    return value[:20 + digits]


def px(value):
    return "" if value is None else f"{value // 10000}.{value % 10000:04}"


def frame_index(t):
    if t.microsecond % 100000 or t.tzinfo is not None:
        raise ValueError("Expected an Eastern wall-clock time on a 100 ms boundary")
    return (t.hour * 3600 + t.minute * 60 + t.second) * 10 + t.microsecond // 100000


def integer(buf, start, length):
    return int.from_bytes(buf[start:start + length], "big")


class Orders:
    """Keep each live reference, with price heaps for pre-execution touches."""

    def __init__(self):
        self.live = {}
        self.bids, self.asks = [], []

    def add(self, ref, side, shares, price):
        if ref in self.live or side not in ("B", "S") or shares <= 0 or price <= 0:
            raise ValueError(f"Invalid addition of order {ref}")
        self.live[ref] = (side, shares, price)
        if side == "B":
            heapq.heappush(self.bids, (-price, ref))
        else:
            heapq.heappush(self.asks, (price, ref))

    def best(self, heap):
        while heap and heap[0][1] not in self.live:
            heapq.heappop(heap)
        return abs(heap[0][0]) if heap else None

    def update(self, data, kind):
        # Nasdaq TotalView-ITCH 5.0 sections 1.3 through 1.5.
        ref = integer(data, 11, 8)
        if kind in ("A", "F"):
            self.add(ref, chr(data[19]), integer(data, 20, 4), integer(data, 32, 4))
        elif kind == "D":
            del self.live[ref]
        elif kind == "U":
            side, _, _ = self.live.pop(ref)
            self.add(integer(data, 19, 8), side, integer(data, 27, 4), integer(data, 31, 4))
        elif kind in ("E", "C", "X"):
            passive, balance, price = self.live[ref]
            count = integer(data, 19, 4)
            if not 0 < count <= balance:
                raise ValueError(f"Invalid reduction of order {ref}")
            if count == balance:
                del self.live[ref]
            else:
                self.live[ref] = (passive, balance - count, price)
            if kind == "X" or (kind == "C" and data[31:32] == b"N"):
                return
            if kind == "C":
                if data[31:32] != b"Y":
                    raise ValueError(f"Unexpected printable flag on order {ref}")
                price = integer(data, 32, 4)
            return price, count, "B" if passive == "S" else "S", integer(data, 23, 8)
        elif kind == "P":
            # Non-displayed matches do not update the visible book. The P
            # buy/sell flag is fixed and does not identify the aggressor.
            return integer(data, 32, 4), integer(data, 20, 4), "N", integer(data, 36, 8)
        elif kind == "Q":
            return integer(data, 27, 4), integer(data, 11, 8), "N", integer(data, 31, 8)
        elif kind == "B":
            raise ValueError(f"Broken trade {ref} requires reconciliation")


def decode(source, symbols):
    books = {symbol: Orders() for symbol in symbols}
    by_locate = {}
    prints = defaultdict(list)
    last_seq = last_ns = 0
    with (gzip.open if source.suffix == ".gz" else open)(source, "rb") as f:
        while envelope := f.read(10):
            seq, size = struct.unpack("<QH", envelope)
            msg = f.read(size)
            if seq <= last_seq or len(msg) != size or size < 11:
                raise ValueError(f"Invalid message at sequence {seq}")
            kind, locate, ns = chr(msg[0]), integer(msg, 1, 2), integer(msg, 5, 6)
            last_seq = seq
            last_ns = max(last_ns, ns)
            if kind == "R":
                by_locate[locate] = msg[11:19].decode("ascii").strip()
            symbol = by_locate.get(locate)
            if symbol not in books:
                continue
            orders = books[symbol]
            if kind in ("E", "C", "P", "Q"):
                bid, ask = orders.best(orders.bids), orders.best(orders.asks)
            trade = orders.update(msg, kind)
            if trade:
                price, qty, side, match = trade
                prints[symbol, ns // FRAME].append((ns, price, qty, side, bid, ask, kind, seq, match))
    if not symbols.issubset(by_locate.values()):
        raise ValueError("Missing ITCH stock directory entry")
    return prints, last_ns


def read_identity(path):
    with path.open(encoding="utf-8-sig") as f:
        if f.readline().strip() != "timestamp,symbol,bids,asks,trades,end":
            raise ValueError(f"Not a depth CSV: {path}")
        ts, symbol, _ = f.readline().split(",", 2)
    first = datetime.strptime(ts, "%Y-%m-%d %H:%M:%S.%f")
    return str(first.date()), symbol, frame_index(first)


def inspect_window(stats, end_bid, end_ask, trade):
    _, price, qty, side, bid, ask, kind, _, _ = trade
    stats["trades"] += 1
    stats["shares"] += qty
    stats[side + "_shares"] += qty
    stats[kind] += 1
    stats["rounded"] += int(price % 100 != 0)
    if kind == "E":
        before = ask if side == "B" else bid
        after = end_ask if side == "B" else end_bid
        stats["E_at_pre_trade_touch"] += int(price == before)
        stats["E_away_from_frame_end_touch"] += int(price != after)
    elif kind == "P" and bid and ask:
        stats["P_inside_pre_trade_spread"] += int(bid < price < ask)


def best_price(field):
    if not field:
        return None
    dollars, cents = field.partition(":")[0].split(".")
    return int(dollars) * 10000 + int(cents.ljust(4, "0"))


def compare(path, identity, dest, prints, last_ns, window):
    day, symbol, first = identity
    stats, selected = Counter(), Counter()
    dest.parent.mkdir(parents=True, exist_ok=True)
    with path.open(encoding="utf-8-sig") as f, dest.open("w", encoding="ascii", newline="") as out:
        f.readline()
        writer = csv.writer(out, lineterminator="\n")
        out.write(HEADER + "\n")
        for idx, line in enumerate(f, first):
            ts, stock, bids, asks, actual, end = line.rstrip().split(",")
            if ts != stamp(day, idx * FRAME, 3) or symbol != stock or end != "OK" or (idx+1) * FRAME > last_ns:
                raise ValueError(f"Bad frame or missing source coverage at {path} {ts}")
            expected = []
            trades = prints.get((symbol, idx), ())
            if window and window[0] <= idx < window[1]:
                selected["frames"] += 1
                end_bid, end_ask = best_price(bids), best_price(asks)
                for trade in trades:
                    inspect_window(selected, end_bid, end_ask, trade)
            for ns, price, qty, side, bid, ask, kind, seq, match in trades:
                cents = (price + 50) // 100
                rounded = f"{cents // 100}.{cents % 100:02}"
                expected.append(f"{rounded}:{qty}:{side}")
                writer.writerow((stamp(day, ns, 9), px(price), qty, side, px(bid), px(ask),
                                 kind, seq, match, ts, rounded, symbol))
                stats["trades"] += 1
                stats["shares"] += qty
                stats["rounded"] += int(price % 100 != 0)
                stats[kind] += 1
            if actual != "|".join(expected):
                raise ValueError(f"{path} {ts}: ITCH={expected}, CSV={actual}")
            stats["frames"] += 1
    return dict(stats), dict(selected)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("replays", type=Path, help="Directory containing *-full.csv files")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--window", nargs=2, type=time.fromisoformat, metavar=("START", "END"),
                        help="Also report stats for [START, END) ET, on 100 ms boundaries")
    args = parser.parse_args()
    window = list(map(frame_index, args.window)) if args.window else None
    if window and window[0] >= window[1]:
        parser.error("Expected START < END")
    inputs = {p: read_identity(p) for p in sorted(args.replays.rglob("*-full.csv"))}
    if len({i[0] for i in inputs.values()}) != 1:
        parser.error("Expected full-depth files from one trading day")
    prints, last_ns = decode(args.source, {i[1] for i in inputs.values()})
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as tmp:
        for path, identity in inputs.items():
            relative = path.relative_to(args.replays).with_suffix(".prints.csv")
            stats, selected = compare(path, identity, Path(tmp) / relative, prints, last_ns, window)
            print(relative, stats)
            if selected:
                print("  window", selected)
        for file in Path(tmp).rglob("*.prints.csv"):
            dest = args.output / file.relative_to(tmp)
            dest.parent.mkdir(parents=True, exist_ok=True)
            file.replace(dest)


if __name__ == "__main__":
    main()
