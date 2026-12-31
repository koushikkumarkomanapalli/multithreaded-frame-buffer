// Multithreaded frame buffer
// --------------------------
// A producer thread creates dummy video frames at a configurable rate.
// A consumer thread takes frames out at a configurable rate (30 fps by
// default, like a display refreshing 30 times per second).
//
// The two threads share a fixed-size queue. Two tools keep that queue safe:
//   * std::mutex            - only one thread touches the queue at a time.
//   * std::condition_variable - the consumer sleeps (instead of spinning)
//                             while the queue is empty, and the producer
//                             wakes it up when a frame arrives.
//
// Drop policy: DROP OLDEST. If the producer is faster than the consumer and
// the queue is full, the oldest queued frame is thrown away to make room
// for the newest one. For live video this is usually right: showing a
// stale frame late is worse than skipping it. Every dropped frame is
// counted, so at the end:
//     produced == consumed + dropped + remaining_in_queue
// The program checks that identity and exits non-zero if it does not hold.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Frame {
    uint64_t id = 0;                                   // 0, 1, 2, ...
    std::chrono::steady_clock::time_point created;     // when produced
    std::vector<uint8_t> pixels;                       // dummy pixel data
    uint32_t checksum = 0;                             // sum of pixels
};

// Fixed-size queue shared between producer and consumer.
class BoundedFrameQueue {
  public:
    explicit BoundedFrameQueue(size_t capacity) : capacity_(capacity) {}

    // Add a frame. If full, drop the oldest frame first (counted).
    void push(Frame&& frame) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (queue_.size() >= capacity_) {
                queue_.pop_front();  // drop oldest
                ++dropped_;
            }
            queue_.push_back(std::move(frame));
            if (queue_.size() > max_depth_) max_depth_ = queue_.size();
        }
        not_empty_.notify_one();  // wake the consumer if it is sleeping
    }

    // Take the oldest frame. Blocks while empty until a frame arrives or
    // close() is called. Returns false when closed and empty.
    bool pop(Frame& out) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_empty_.wait(lock, [this] { return !queue_.empty() || closed_; });
        if (queue_.empty()) return false;  // closed and drained
        out = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        not_empty_.notify_all();
    }

    uint64_t dropped() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }
    size_t max_depth() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return max_depth_;
    }
    size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }

  private:
    const size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable not_empty_;
    std::deque<Frame> queue_;
    bool closed_ = false;
    uint64_t dropped_ = 0;
    size_t max_depth_ = 0;
};

struct Options {
    double producer_fps = 30.0;
    double consumer_fps = 30.0;
    double seconds = 3.0;
    size_t capacity = 8;
    int width = 64;
    int height = 64;
};

void usage(const char* prog) {
    std::printf(
        "Usage: %s [--producer-fps N] [--consumer-fps N] [--seconds N]\n"
        "          [--capacity N] [--width N] [--height N]\n"
        "Examples:\n"
        "  %s                                  normal: 30 fps in, 30 fps out\n"
        "  %s --producer-fps 120 --seconds 2   slow consumer: frames drop\n",
        prog, prog, prog);
}

bool parse_options(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](double& v) {
            if (i + 1 >= argc) return false;
            v = std::atof(argv[++i]);
            return true;
        };
        if (a == "--producer-fps") { if (!next(o.producer_fps)) return false; }
        else if (a == "--consumer-fps") { if (!next(o.consumer_fps)) return false; }
        else if (a == "--seconds") { if (!next(o.seconds)) return false; }
        else if (a == "--capacity") { double v; if (!next(v)) return false; o.capacity = (size_t)v; }
        else if (a == "--width") { double v; if (!next(v)) return false; o.width = (int)v; }
        else if (a == "--height") { double v; if (!next(v)) return false; o.height = (int)v; }
        else if (a == "--help" || a == "-h") { usage(argv[0]); std::exit(0); }
        else { std::fprintf(stderr, "Unknown option: %s\n", a.c_str()); return false; }
    }
    return o.producer_fps > 0 && o.consumer_fps > 0 && o.seconds > 0 && o.capacity > 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse_options(argc, argv, opt)) { usage(argv[0]); return 2; }

    const uint64_t total_frames = (uint64_t)(opt.producer_fps * opt.seconds);
    BoundedFrameQueue queue(opt.capacity);

    std::atomic<uint64_t> produced{0};
    std::atomic<uint64_t> consumed{0};
    std::atomic<uint64_t> checksum_errors{0};
    std::atomic<double> latency_ms_total{0.0};

    std::printf("producer %.1f fps, consumer %.1f fps, capacity %zu, frames %llu (%dx%d)\n",
                opt.producer_fps, opt.consumer_fps, opt.capacity,
                (unsigned long long)total_frames, opt.width, opt.height);

    auto start = std::chrono::steady_clock::now();

    // Producer: create frames on a steady schedule. Sleeping until an
    // absolute deadline (start + n * interval) avoids drift building up.
    std::thread producer([&] {
        auto interval = std::chrono::duration<double>(1.0 / opt.producer_fps);
        for (uint64_t id = 0; id < total_frames; ++id) {
            Frame f;
            f.id = id;
            f.created = std::chrono::steady_clock::now();
            f.pixels.resize((size_t)opt.width * opt.height);
            uint32_t sum = 0;
            for (size_t i = 0; i < f.pixels.size(); ++i) {
                f.pixels[i] = (uint8_t)((id + i) & 0xFF);
                sum += f.pixels[i];
            }
            f.checksum = sum;
            queue.push(std::move(f));
            produced.fetch_add(1);
            std::this_thread::sleep_until(start + interval * (id + 1));
        }
        queue.close();  // tell the consumer no more frames are coming
    });

    // Consumer: take one frame per display tick (30 fps by default).
    std::thread consumer([&] {
        auto interval = std::chrono::duration<double>(1.0 / opt.consumer_fps);
        uint64_t tick = 0;
        Frame f;
        while (queue.pop(f)) {
            // Verify the pixel data survived the queue intact.
            uint32_t sum = 0;
            for (uint8_t p : f.pixels) sum += p;
            if (sum != f.checksum) checksum_errors.fetch_add(1);

            double latency_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - f.created).count();
            double prev = latency_ms_total.load();
            while (!latency_ms_total.compare_exchange_weak(prev, prev + latency_ms)) {}

            consumed.fetch_add(1);
            ++tick;
            std::this_thread::sleep_until(start + interval * tick);
        }
    });

    producer.join();
    consumer.join();
    double elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start).count();

    uint64_t dropped = queue.dropped();
    uint64_t remaining = queue.size();
    double avg_latency = consumed.load() ? latency_ms_total.load() / consumed.load() : 0.0;

    std::printf("elapsed_s=%.3f produced=%llu consumed=%llu dropped=%llu remaining=%llu\n",
                elapsed, (unsigned long long)produced.load(),
                (unsigned long long)consumed.load(),
                (unsigned long long)dropped, (unsigned long long)remaining);
    std::printf("max_queue_depth=%zu avg_latency_ms=%.3f checksum_errors=%llu\n",
                queue.max_depth(), avg_latency,
                (unsigned long long)checksum_errors.load());

    // Automated check: every produced frame is accounted for.
    bool ok = (produced.load() == consumed.load() + dropped + remaining) &&
              checksum_errors.load() == 0;
    std::printf("check produced == consumed + dropped + remaining : %s\n",
                ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
