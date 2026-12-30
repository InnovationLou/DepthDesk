# Zstandard 1.5.7

The C implementation comes from [facebook/zstd v1.5.7](https://github.com/facebook/zstd/tree/v1.5.7), used under the [BSD license](LICENSE). To reproduce it from that tag, run the following in the upstream checkout.

```sh
cd build/single_file_libs
python3 combine.py -r ../../lib -x legacy/zstd_legacy.h -o zstd.c zstd-in.c
```

The vendored files are that generated `zstd.c`, `lib/zstd.h`, `lib/zstd_errors.h` and the upstream `LICENSE`. The single-file build disables legacy frames. Redistribute the license with binaries.
