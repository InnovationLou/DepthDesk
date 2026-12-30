"""Compare each visible price level and each trade to original Nasdaq messages.

Run after audit_itch.py. The replay CSV, its .prints.csv and the filtered input
are read-only. Rebuild closing depth by summing all remaining order references.
"""
import argparse
from collections import Counter
import csv
from datetime import time
from decimal import Decimal
import gzip
from pathlib import Path
import struct

from audit_itch import FRAME, Orders, frame_index, integer, px, read_identity, stamp


def ladder(field):
    levels = {}
    for level in field.split("|") if field else ():
        price, qty = level.split(":")
        units = int(Decimal(price) * 10000)
        if units in levels:
            raise ValueError(f"Duplicate price {price}")
        levels[units] = int(qty)
    return levels


def closing_books(source, symbol, first, stop):
    book, locate = Orders(), None
    with gzip.open(source, "rb") as src:
        while header := src.read(10):
            seq, size = struct.unpack("<QH", header)
            msg = src.read(size)
            if size < 11 or len(msg) != size:
                raise ValueError(f"Incomplete ITCH message {seq}")
            kind = chr(msg[0])
            if kind == "R" and msg[11:19].strip().decode("ascii") == symbol:
                locate = msg[1:3]
            if msg[1:3] != locate:
                continue
            current = integer(msg, 5, 6) // FRAME
            while first < current:
                sides, omitted = {"B": Counter(), "S": Counter()}, 0
                for side, qty, price in book.live.values():
                    if price % 100:
                        omitted += 1
                    else:
                        sides[side][price] += qty
                yield first, sides["B"], sides["S"], omitted
                first += 1
                if first == stop:
                    return
            book.update(msg, kind)
    raise ValueError(f"ITCH input does not cover requested interval for {symbol}")


def check(args):
    date, symbol, start = read_identity(args.csv)
    first, stop = frame_index(args.start), frame_index(args.end)
    if not start <= first < stop:
        raise ValueError("Use an interval within this replay")
    levels = [int(p * 10000) for p in args.prices]
    ledger = {}
    with args.csv.with_suffix(".prints.csv").open(encoding="ascii") as f:
        for row in csv.DictReader(f):
            ledger.setdefault(row["frame"], []).append(row)
    summaries, trades = [], []
    total = 0
    with args.csv.open(encoding="utf-8-sig") as f:
        rows = csv.DictReader(f)
        for _ in range(first - start):
            next(rows)
        for frame, bids, asks, omitted in closing_books(args.source, symbol, first, stop):
            ts = stamp(date, frame * FRAME, 3)
            row = next(rows)
            if (row["timestamp"] != ts or row["symbol"] != symbol or
                    ladder(row["bids"]) != bids or ladder(row["asks"]) != asks):
                raise ValueError(f"{ts}: CSV and closing order book disagree")
            bid, ask = max(bids, default=None), min(asks, default=None)
            total += len(bids) + len(asks)
            summaries.append([ts, frame - start, len(bids), len(asks), px(bid), px(ask), omitted,
                              *(bids[p]+asks[p] for p in levels)])
            records = ledger.get(ts, [])
            if row["trades"] != "|".join(f"{r['csv_price']}:{r['shares']}:{r['side']}" for r in records):
                raise ValueError(f"{ts}: run audit_itch.py to regenerate execution ledger")
            for r in records:
                trades.append([r[k] for k in ("timestamp","price","shares","side","type","bid","ask")] +
                              [px(bid), px(ask), ts, r["csv_price"], r["seq"], r["match"]])
    args.output.mkdir(parents=True, exist_ok=True)
    for key, columns, data in (
        ("depth", ["frame_et","frame_index","bid_levels","ask_levels","bid","ask","omitted_subcent_orders",
                   *(f"shares_at_{p:.2f}" for p in args.prices)], summaries),
        ("executions", ["timestamp_et","price","shares","side","type","bid_before","ask_before",
                        "bid_end","ask_end","frame_et","csv_price","sequence","match"], trades)):
        name = f"{symbol}-{date}-{args.start:%H%M%S}-{args.end:%H%M%S}-{key}.csv"
        with (args.output/name).open("w", encoding="ascii", newline="") as out:
            writer = csv.writer(out)
            writer.writerow(columns)
            writer.writerows(data)
    print(f"{symbol} {len(summaries)} frames, {total} price levels, {len(trades)} trades, 0 differences")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("csv", type=Path)
    parser.add_argument("start", type=time.fromisoformat)
    parser.add_argument("end", type=time.fromisoformat)
    parser.add_argument("--prices", nargs="*", type=Decimal, default=[])
    parser.add_argument("--output", type=Path, required=True)
    check(parser.parse_args())
