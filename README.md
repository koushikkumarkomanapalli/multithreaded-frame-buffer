# Multithreaded Frame Buffer

A producer thread generates dummy video frames (id, timestamp, pixel
buffer, checksum) at a configurable rate. A consumer thread takes frames
out at a configurable rate (30 fps by default) through a fixed-size
bounded queue protected by a `std::mutex` and a `std::condition_variable`.

Drop policy: **drop oldest**. When the queue is full, the oldest queued
frame is discarded to make room for the newest one, and the drop is
counted. At exit the program checks
`produced == consumed + dropped + remaining` and that every consumed
frame's checksum still matches its pixel data.

## Build

No dependencies beyond a C++17 compiler and CMake.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## Run

```sh
# Normal mode: producer and consumer both at 30 fps
./build/frame_buffer --producer-fps 30 --consumer-fps 30 --seconds 3 --capacity 8

# Slow consumer: producer at 120 fps, consumer at 30 fps, frames drop
./build/frame_buffer --producer-fps 120 --consumer-fps 30 --seconds 2 --capacity 8
```

Options: `--producer-fps`, `--consumer-fps`, `--seconds`, `--capacity`,
`--width`, `--height`.

## Measured results

Ubuntu 24.04, g++ 13.3. Full logs are in `results/`.

Normal mode (30 fps in, 30 fps out, capacity 8, 3 s):

```text
elapsed_s=3.000 produced=90 consumed=90 dropped=0 remaining=0
max_queue_depth=1 avg_latency_ms=0.026 checksum_errors=0
check produced == consumed + dropped + remaining : PASS
```

Slow consumer (120 fps in, 30 fps out, capacity 8, 2 s):

```text
elapsed_s=2.267 produced=240 consumed=68 dropped=172 remaining=0
max_queue_depth=8 avg_latency_ms=71.328 checksum_errors=0
check produced == consumed + dropped + remaining : PASS
```

Memory/debugging checks, all clean:

- AddressSanitizer + UndefinedBehaviorSanitizer build: no errors in
  normal mode (60/60 consumed, 0 dropped) or slow-consumer mode
  (120 produced, 34 consumed, 86 dropped).
- Valgrind memcheck (slow consumer): 0 errors, all heap blocks freed,
  no leaks.
- GDB batch run with a breakpoint at `main`: both threads started and
  exited normally, counts check PASS.
