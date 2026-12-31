# chuffle

`chuffle` (chunk + shuffle) is a small C program for shuffling files that are larger than memory, in place and without bias.

It works in two steps:

1. Split the file into chunks that fit in memory, shuffle each chunk with Fisher-Yates, and write it back.
2. Merge the chunks by repeatedly taking the next item from a chunk chosen with probability proportional to the number of items it has left.

Because each output block goes into a disk slot that the merge has already read and freed, no second file is needed. The rule that keeps the in-place merge unbiased is picking the destination slot *before* drawing the block's items, because drawing items is what frees new slots and choosing afterwards would tie a block's position on disk to the chunks its items came from.

With ideal random numbers, every permutation of the file is equally likely. This implementation uses SplitMix64 with a 64-bit seed, so at most 2^64 distinct orders can be generated.

## Build

Building `chuffle` requires a C11 compiler and a POSIX system:

```bash
make
```

Or without `make`:

```bash
cc -O3 -std=c11 -o chuffle chuffle.c
```

## Usage

```bash
./chuffle FILE ITEM_SIZE [CHUNK_SIZE BLOCK_SIZE [SEED]]
```

In the simplest case, you only need the file and the size of one record in bytes. For a file of 64-byte records:

```bash
./chuffle data.bin 64
```

- `ITEM_SIZE`: size of one record in bytes. The file size must be a multiple of it.
- `CHUNK_SIZE`: number of items per chunk, so a chunk uses `CHUNK_SIZE * ITEM_SIZE` bytes of memory. By default, `chuffle` picks enough items to fill about 256 MiB (at least 3 blocks for very large items). Must be a multiple of `BLOCK_SIZE`, and at least 3 blocks when the file has more than one chunk.
- `BLOCK_SIZE`: number of items per disk block (`BLOCK_SIZE * ITEM_SIZE` bytes). By default, `chuffle` picks enough items to fill about 1 MiB (at least 1 item).
- `SEED`: optional unsigned 64-bit integer. If omitted, `chuffle` picks a random seed and prints it to `stderr` so you can repeat the same shuffle later.

For example, with 64-byte records, 256 MiB is `4194304` items and 2 MiB is `32768` items:

```bash
./chuffle data.bin 64 4194304 32768 42
```

Working memory is one chunk plus a single scratch item and a small amount of merge metadata. With the defaults, files up to roughly 64 GiB finish in one merge round, and larger files are merged automatically across multiple rounds. Step 1 and each merge round read and write the file at most once, so a one-round shuffle reads and writes the file twice while using 1x disk space.

The current version expects fixed-size records stored back to back, without a file header (such as `.npy`) or variable-length text lines.

## Data safety

Because `chuffle` overwrites `FILE` in place, an interruption such as `Ctrl-C`, a crash, or power loss can leave the file partially shuffled with some items lost or duplicated, so keep a backup of anything you cannot regenerate. On filesystems with reflinks, you can make that backup instantly before shuffling:

```bash
cp --reflink=always data.bin data.bak   # Linux (GNU cp)
cp -c data.bin data.bak                 # macOS (APFS)
```

Keep in mind that you still need free space for a second copy, since shuffling rewrites every block in the file.

## Benchmark

`bench` creates a temporary file of 64-byte records, times `./chuffle` on it, and verifies with a bitmap that no record was lost, duplicated, or corrupted. It also checks via a neighbour count that the original order was broken up (it is an integrity and speed check, not a statistical uniformity test).

```bash
make bench
./bench                    # 1 GiB file, 64 MiB memory, 1 MiB blocks
./bench 24576 256 2048     # 24 GiB file, 256 MiB memory, 2 MiB blocks
./bench 24576 256 2048 /mnt/disk
```

The arguments are `[FILE_MIB [MEM_MIB [BLK_KIB [DIR]]]]`. To measure actual disk I/O rather than the OS page cache, pass a `FILE_MIB` larger than your machine's RAM.

## Future work

- [ ] Variable-length records (such as newline-delimited text files)
- [ ] Headered binary formats (such as `.npy`)
- [ ] Crash recovery (resuming or rolling back after an interruption)
- [ ] Multi-threaded chunk shuffling and merging

## License

[MIT](LICENSE)
