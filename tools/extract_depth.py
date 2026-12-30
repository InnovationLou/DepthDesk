"""Filter one local .gz capture with itch_extract or iex_extract (C++20)."""
import argparse
import gzip
import hashlib
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory
import zlib


def extract(args):
    exe = args.exe or Path("build/depth-study") / f"{args.feed}_extract.exe"
    command = [str(exe.resolve())]
    if args.prefix_bytes is not None:
        if args.feed != "itch" or args.prefix_bytes < 1:
            raise ValueError("only Nasdaq ITCH accepts a positive compressed prefix length")
        command.append("--prefix")
    command.extend(args.symbols)
    destination = args.output
    if not destination.name.endswith(".bin.gz") or destination.resolve() == args.input.resolve():
        raise ValueError("choose a separate .bin.gz output")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=destination.parent) as tmp:
        events, log = Path(tmp) / "events.bin", Path(tmp) / "extract.log"
        with events.open("wb") as out, log.open("wb") as err:
            with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=out, stderr=err) as proc:
                try:
                    if args.prefix_bytes is not None:
                        # Only a deliberate partial ITCH download may omit the gzip trailer.
                        digest = hashlib.sha256()
                        remaining = args.prefix_bytes
                        decoder = zlib.decompressobj(31)
                        with args.input.open("rb") as source:
                            while remaining:
                                chunk = source.read(min(remaining, 256 * 1024))
                                if not chunk:
                                    raise EOFError("shorter than the requested prefix")
                                digest.update(chunk)
                                remaining -= len(chunk)
                                while chunk:
                                    if decoder.eof:
                                        decoder = zlib.decompressobj(31)
                                    proc.stdin.write(decoder.decompress(chunk))
                                    chunk = decoder.unused_data
                        print("Compressed prefix SHA256", digest.hexdigest())
                    else:
                        with gzip.open(args.input, "rb") as source:
                            shutil.copyfileobj(source, proc.stdin, 1 << 20)
                    proc.stdin.close()
                except BrokenPipeError:
                    proc.wait()
                    raise RuntimeError(log.read_text(encoding="ascii")) from None
                if proc.wait():
                    raise RuntimeError(log.read_text(encoding="ascii"))
        packed = Path(tmp) / destination.name
        with events.open("rb") as src, gzip.open(packed, "wb", compresslevel=3) as dst:
            shutil.copyfileobj(src, dst, 1 << 20)
        print(log.read_text(encoding="ascii").strip())
        packed.replace(destination)
        log.replace(destination.with_suffix(".log"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("feed", choices=("itch", "iex"))
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--exe", type=Path)
    parser.add_argument("--symbols", nargs="+", default=["SOXX", "SOXL"])
    parser.add_argument("--prefix-bytes", type=int, help="compressed Nasdaq bytes from offset zero")
    extract(parser.parse_args())
