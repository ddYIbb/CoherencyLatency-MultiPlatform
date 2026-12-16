// JNI bridge that runs the CoherencyLatency matrix for the Android UI.
//
// The measurement core is the same code as src/main.cpp (bounce / owned
// workers, round-based thread pair reuse, min-over-runs statistic, symmetric
// averaging).  The CLI presentation layer is replaced by a blocking call that
// reports every finished core pair to a Java callback, so the activity can
// update its matrix while the measurement is still running.

#include <android/log.h>
#include <jni.h>
#include <sched.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Measurement core
// ---------------------------------------------------------------------------

constexpr std::size_t kAtomicAlignment = 64;
constexpr std::size_t kWorkerStackBytes = 128 * 1024;

struct alignas(kAtomicAlignment) AtomicCell {
    std::atomic<std::uint64_t> value;

    explicit AtomicCell(std::uint64_t initial = 0) : value(initial) {}
};

// round_end[] is filled by the workers themselves, right after their own
// measurement loop returned.  The main thread used to observe the end of the
// window by polling, so its own scheduling delay was added to every sample;
// taking the timestamp where the work actually stops removes that bias.
// round_end[] is plain memory: the release fetch_add on round_done publishes
// it and the acquire load in the waiter is what makes it visible.
struct StartGate {
    std::atomic<int> ready{0};
    std::atomic<int> round_go{0};
    std::atomic<int> round_done{0};
    std::atomic<bool> abort{false};
    std::uint64_t round_end[2] = {0, 0};
    // The waiting thread sleeps here instead of spinning, so a run no longer
    // burns one extra core in sched_yield() calls.
    std::mutex mutex;
    std::condition_variable cv;
};

struct ThreadConfig {
    std::uint64_t start = 0;
    std::uint64_t iterations = 0;
    AtomicCell* target = nullptr;
    AtomicCell* read_target = nullptr;
    int cpu_index = 0;
    int rounds = 0;
    // Index into StartGate::round_end; 0 for the first worker, 1 for the second.
    int slot = 0;
    StartGate* gate = nullptr;
    // Set by the worker after sched_setaffinity.  A false value means this
    // worker could not be pinned, so its pair is reported as N/A instead of
    // pretending the number belongs to the requested CPU pair.
    bool affinity_ok = false;
    // First round in which the in-run placement re-check failed, and the CPU
    // the scheduler had actually placed the worker on at that moment.  -1
    // while the worker keeps its requested placement; used for the explicit
    // placement-loss log, the measurement itself still degrades to N/A.
    int pin_fail_round = -1;
    int pin_fail_cpu = -1;
    // Directional sampling: each successful store records the cycle stamp that
    // follows it.  The stamps are paired with the peer worker's stamps after
    // the round to obtain per-hand-off latencies (see run_pair).
    std::uint64_t* stamps = nullptr;
    std::uint64_t stamp_capacity = 0;
};

std::uint64_t now_ns() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
               static_cast<std::uint64_t>(ts.tv_nsec);
    }
    return 0;
}

// Fine-grained stamp used for directional sampling.  The nanosecond clock is
// too coarse for same-core hand-offs (~25 ns), so stamps use the ARM generic
// timer (a constant-frequency counter shared by all cores) and are converted
// with the nanosecond clock measured over the same round.  On non-ARM hosts
// the TSC plays the same role.
std::uint64_t cl_stamp() {
#if defined(__aarch64__)
    std::uint64_t value = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(value));
    return value;
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_lfence();
    return static_cast<std::uint64_t>(__builtin_ia32_rdtsc());
#else
    return now_ns();
#endif
}

inline void spin_pause();

// How often a single-CPU pin is retried before the pair is reported as N/A.
constexpr int kPinAttempts = 4;

bool configure_current_thread(int cpu_index) {
    // bionic has no pthread_setaffinity_np; sched_setaffinity with the thread
    // id is the Linux equivalent.  A successful call is not enough: a cpuset,
    // offline CPU or vendor scheduler may reject/ignore the request, so verify
    // both the effective mask and the CPU the thread is actually running on.
    // The result decides whether the pair is a real core-to-core sample or
    // N/A.
    if (cpu_index < 0 || cpu_index >= CPU_SETSIZE) {
        char name[32] = {};
        std::snprintf(name, sizeof(name), "cl-%d", cpu_index);
        pthread_setname_np(pthread_self(), name);
        return false;
    }
    bool pinned = false;
    // A pin request can fail transiently (the CPU is busy with the thread being
    // migrated, a governor is reshuffling tasks), so retry a few times before
    // declaring the pair unmeasurable.
    for (int attempt = 0; attempt < kPinAttempts && !pinned; ++attempt) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu_index, &set);
        if (sched_setaffinity(gettid(), sizeof(set), &set) != 0) {
            continue;
        }
        cpu_set_t effective;
        CPU_ZERO(&effective);
        if (sched_getaffinity(gettid(), sizeof(effective), &effective) != 0 ||
            !CPU_ISSET(cpu_index, &effective)) {
            continue;
        }
        // setaffinity normally migrates a running task before it returns; a
        // short pause loop covers a slow scheduler.  A pause is better than
        // sched_yield() here: yielding lets the scheduler move the thread away
        // again, which is the opposite of what this loop waits for.
        for (int spin = 0; spin < 64; ++spin) {
            if (sched_getcpu() == cpu_index) {
                pinned = true;
                break;
            }
            spin_pause();
        }
        // Fall back to real yields in case the CPU is still busy with the
        // thread we replaced.
        if (!pinned) {
            for (int spin = 0; spin < 16; ++spin) {
                if (sched_getcpu() == cpu_index) {
                    pinned = true;
                    break;
                }
                sched_yield();
            }
        }
        if (!pinned && attempt + 1 < kPinAttempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    char name[32] = {};
    std::snprintf(name, sizeof(name), "cl-%d", cpu_index);
    pthread_setname_np(pthread_self(), name);
    return pinned;
}

[[maybe_unused]] inline void yield_current_thread() {
    std::this_thread::yield();
}

// A short user-space pause for the handshake spin loops.  sched_yield() is a
// system call and it also hands the CPU to whatever else is runnable, which is
// the opposite of what a microsecond handshake needs: on the Android targets it
// accounted for roughly a third of the total CPU time of a matrix run.
inline void spin_pause() {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause" ::: "memory");
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

void bounce_worker(ThreadConfig* config) {
    std::atomic<std::uint64_t>& target = config->target->value;
    std::uint64_t current = config->start;
    const std::uint64_t limit = 2 * config->iterations;
    // A worker whose peer never shows up (aborted round, stalled scheduler)
    // would spin here forever, and the join() after a timeout would hang the
    // UI.  Checking the abort flag lets the pair unwind instead.
    const std::atomic<bool>& abort = config->gate->abort;
    std::uint32_t spins = 0;

    while (current <= limit) {
        std::uint64_t expected = current - 1;
        if (target.compare_exchange_strong(expected, current,
                                           std::memory_order_seq_cst,
                                           std::memory_order_seq_cst)) {
            // Stamp immediately after the successful store: the difference to
            // the peer worker's stamp is the time the peer needed to complete
            // its own hand-off, which pairs into directional latencies.
            if (config->stamps != nullptr && config->stamp_capacity != 0) {
                const std::uint64_t stored = (current - config->start) / 2;
                if (stored < config->stamp_capacity) {
                    config->stamps[stored] = cl_stamp();
                }
            }
            current += 2;
        } else if ((++spins & 0x3FFu) == 0 &&
                   abort.load(std::memory_order_acquire)) {
            return;
        }
    }
}

void owned_worker(ThreadConfig* config) {
    std::atomic<std::uint64_t>& read_target = config->read_target->value;
    std::atomic<std::uint64_t>& target = config->target->value;
    std::uint64_t current = config->start;
    const std::uint64_t limit = 2 * config->iterations;
    // Same reasoning as bounce_worker: never spin past an abort.
    const std::atomic<bool>& abort = config->gate->abort;
    std::uint32_t spins = 0;

    while (current <= limit) {
        if (read_target.load(std::memory_order_acquire) == current - 1) {
            target.store(current, std::memory_order_release);
            if (config->stamps != nullptr && config->stamp_capacity != 0) {
                const std::uint64_t stored = (current - config->start) / 2;
                if (stored < config->stamp_capacity) {
                    config->stamps[stored] = cl_stamp();
                }
            }
            current += 2;
        } else if ((++spins & 0x3FFu) == 0 &&
                   abort.load(std::memory_order_acquire)) {
            return;
        }
    }
}

using WorkerFunction = void (*)(ThreadConfig*);

class WorkerThread {
public:
    WorkerThread() = default;
    ~WorkerThread() { join(); }

    WorkerThread(const WorkerThread&) = delete;
    WorkerThread& operator=(const WorkerThread&) = delete;

    void start(WorkerFunction function, ThreadConfig* config) {
        start_data_.function = function;
        start_data_.config = config;

        pthread_attr_t attributes;
        if (pthread_attr_init(&attributes) != 0) {
            throw std::runtime_error("failed to create benchmark thread");
        }
        pthread_attr_setstacksize(&attributes, kWorkerStackBytes);
        const int result = pthread_create(&thread_, &attributes,
                                          &WorkerThread::entry, &start_data_);
        pthread_attr_destroy(&attributes);
        if (result != 0) {
            throw std::runtime_error("failed to create benchmark thread");
        }
        started_ = true;
    }

    void join() {
        if (started_) {
            pthread_join(thread_, nullptr);
            started_ = false;
        }
    }

    bool joinable() const { return started_; }

private:
    struct StartData {
        WorkerFunction function = nullptr;
        ThreadConfig* config = nullptr;
    };

    static void run(StartData* data) {
        ThreadConfig* config = data->config;
        StartGate* gate = config->gate;
        config->affinity_ok = configure_current_thread(config->cpu_index);
        {
            std::lock_guard<std::mutex> lock(gate->mutex);
            gate->ready.fetch_add(1, std::memory_order_acq_rel);
        }
        gate->cv.notify_all();

        for (int round = 0; round < config->rounds; ++round) {
            while (gate->round_go.load(std::memory_order_acquire) <= round) {
                if (gate->abort.load(std::memory_order_acquire)) {
                    gate->cv.notify_all();
                    return;
                }
                spin_pause();
            }
            if (gate->abort.load(std::memory_order_acquire)) {
                gate->cv.notify_all();
                return;
            }
            // Re-check after every round: a vendor scheduler or cpuset change
            // can silently move the thread even when the initial pin worked.
            // The first in-run re-check failure is recorded so the pair
            // reports the broken placement explicitly instead of failing
            // silently.
            if (config->affinity_ok && sched_getcpu() != config->cpu_index) {
                if (config->pin_fail_round < 0) {
                    config->pin_fail_round = round;
                    config->pin_fail_cpu = sched_getcpu();
                }
                config->affinity_ok = false;
            }
            data->function(config);
            if (config->affinity_ok && sched_getcpu() != config->cpu_index) {
                if (config->pin_fail_round < 0) {
                    config->pin_fail_round = round;
                    config->pin_fail_cpu = sched_getcpu();
                }
                config->affinity_ok = false;
            }
            // The sample ends where the work ends, not where the main thread
            // gets around to noticing it.  Publishing the timestamp here keeps
            // the main thread's own wake-up delay out of the measurement.
            gate->round_end[config->slot] = now_ns();
            // The counter is bumped under the mutex so a notify cannot slip
            // into the window between the waiter's predicate check and its
            // registration.  The timestamp above is already written, so the
            // lock never sits inside the measured window.
            {
                std::lock_guard<std::mutex> lock(gate->mutex);
                gate->round_done.fetch_add(1, std::memory_order_acq_rel);
            }
            gate->cv.notify_all();
        }
    }

    static void* entry(void* parameter) {
        run(static_cast<StartData*>(parameter));
        return nullptr;
    }

    pthread_t thread_{};
    bool started_ = false;
    StartData start_data_{};
};

// Set when the user presses Stop (or the activity goes away).
std::atomic<bool> g_abort{false};

bool abort_requested() {
    return g_abort.load(std::memory_order_acquire);
}

void abort_pair(StartGate& gate, int rounds) {
    gate.abort.store(true, std::memory_order_release);
    gate.round_go.store(rounds, std::memory_order_release);
}

struct PairOutcome {
    float latency_ns = std::numeric_limits<float>::quiet_NaN();
    bool affinity_ok = false;
    // True only when the user pressed Stop: the matrix ends here.
    bool aborted = true;
    // True when this pair alone failed (no pin, stalled round, thread that
    // never started).  The pair becomes N/A and the matrix keeps going.
    bool failed = false;
    // Directional latencies from the stamp pairs: forward_ns is the hand-off
    // time from processor1 to processor2, backward_ns the reverse.  NaN means
    // the stamps could not be paired reliably for that direction.
    float forward_ns = std::numeric_limits<float>::quiet_NaN();
    float backward_ns = std::numeric_limits<float>::quiet_NaN();
};

PairOutcome failed_pair() {
    PairOutcome outcome;
    outcome.aborted = false;
    outcome.failed = true;
    return outcome;
}

// Round-sample estimators ported from the fixed HarmonyOS implementation
// (entry/src/main/cpp/cl_bench.cpp): every disturbance can only lengthen a
// round, so the minimum over short rounds estimates the undisturbed hand-off,
// but a same-core pair and a cross-core pair fail in opposite directions and
// need different guards around that minimum.

float median_of(const std::vector<float>& values);
float low_quantile_of(const std::vector<float>& values, double quantile);

float minimum_of(std::vector<float>& values) {
    if (values.empty()) {
        return std::numeric_limits<float>::quiet_NaN();
    }
    return *std::min_element(values.begin(), values.end());
}

// Both helpers below report the fastest round of a sample set, which is the
// estimate of the undisturbed hand-off: every disturbance on this platform - a
// preemption, a migration, a frequency dip - can only lengthen a window.  They
// differ in the guard around that minimum, because a same-core pair and a
// cross-core pair fail in opposite directions.
//
// Same-core (SMT sibling) pair: the quiet value *is* the hand-off through the
// shared L1D, so a guard below it is meaningless - the true value is the
// smallest legal sample and pollution can only move it up.  If most rounds of
// such a pair land on other cores, the median is lifted to 143 ns while the
// rounds that did land on the sibling sit at 28.6 ns, and any cut below the
// median decapitates exactly the value being measured.  This path therefore
// takes the plain minimum.
float sample_minimum_of(std::vector<float>& values) {
    return minimum_of(values);
}
// Cross-core pair: no branch, but the placement monitor can miss the instant a
// worker shares a physical core with its partner.  The line is then handed over
// through L1 instead of L2 and the round reports a same-core latency, roughly a
// third of the true value - not noise, but a different measurement, and one of
// them drags a whole cell (a cross-cluster pair printed 26.6 ns while all of its
// other rounds sat at 86-110 ns).  Such a round must fall below a good part of
// the cell's own median, so rounds under this fraction of the median are
// discarded: 0.5 was loose enough to keep a 62.5 ns round in a cell whose
// median was 107.8 ns, 0.65 removes it and is still far below the 0.72-0.76
// that legitimate rounds of a disturbed cell reach.
constexpr float kCrossCoreFloorOfMedian = 0.65f;
// A sample sits 10% under the 5th percentile only if it belongs to a different
// population - the same-core cluster - and not to the fast end of this one.
// A cell whose rounds are all legitimate therefore keeps its fastest round: on
// the two devices the 5th percentile guard left every cell untouched, while the
// median guard alone would have raised two legitimately fast cells by 3-7%.
constexpr float kCrossCoreFloorOfP5 = 0.90f;
// Floor of a cross-core cell: the tighter of the two guards.  The median guard
// carries the rule, the 5th percentile guard only limits it when the cell
// itself is bimodal, so a clean cell never loses a round to the floor.
float cross_core_floor_ns(std::vector<float>& values) {
    float floor_ns = kCrossCoreFloorOfMedian * median_of(values);
    if (!values.empty()) {
        const float p5_floor_ns = kCrossCoreFloorOfP5 * low_quantile_of(values, 0.05);
        if (p5_floor_ns < floor_ns) {
            floor_ns = p5_floor_ns;
        }
    }
    return floor_ns;
}
// Cross-core minimum: the minimum over the rounds that clear the floor.
float robust_minimum_of(std::vector<float>& values) {
    if (values.empty()) {
        return std::numeric_limits<float>::quiet_NaN();
    }
    const float floor_ns = cross_core_floor_ns(values);
    float best = std::numeric_limits<float>::infinity();
    for (const float value : values) {
        if (value >= floor_ns && value < best) {
            best = value;
        }
    }
    if (!std::isfinite(best)) {
        return *std::min_element(values.begin(), values.end());
    }
    return best;
}

// Low quantile of the round samples.  The minimum is the unbiased estimator
// for additive noise, but with hundreds of short rounds it is a single lucky
// round: one round that happened to start while the cache line was still
// exclusive can report 20% below the plateau and drag the whole cell with it.
// The 5th percentile sits on the plateau (the samples pile up just above the
// true value) yet still ignores the disturbed tail, so it keeps the accuracy
// of the minimum and loses its run-to-run lottery.
float low_quantile_of(const std::vector<float>& values, double quantile) {
    if (values.empty()) {
        return std::numeric_limits<float>::quiet_NaN();
    }
    std::vector<float> copy = values;
    // Small-sample guard.  quantile * size truncates to zero while
    // size < 1 / quantile, so the 5th percentile of a run shorter than 20
    // rounds would be the minimum sample itself: the floor then collapses to
    // min(0.65 * median, 0.90 * minimum) < minimum, every round clears it, and
    // robust_minimum_of() silently falls back to a plain minimum - the guard
    // this function exists to feed is gone.  Taking the second smallest sample
    // instead keeps it alive on short runs: for size >= 20 the index is >= 1
    // anyway, so the result is bit-for-bit the old one, while below 20 the 5th
    // percentile degrades to the 2nd smallest sample and the 0.65 * median
    // guard can still reject a collapsed round.  A single sample keeps
    // index 0 through the clamp below.
    std::size_t index = std::max<std::size_t>(
        1, static_cast<std::size_t>(quantile * copy.size()));
    if (index >= copy.size()) {
        index = copy.size() - 1;
    }
    std::nth_element(copy.begin(), copy.begin() + index, copy.end());
    return copy[index];
}

float median_of(const std::vector<float>& values) {
    if (values.empty()) {
        return std::numeric_limits<float>::quiet_NaN();
    }
    std::vector<float> copy = values;
    const std::size_t middle = copy.size() / 2;
    std::nth_element(copy.begin(), copy.begin() + middle, copy.end());
    float median = copy[middle];
    if ((copy.size() & 1U) == 0U) {
        const float lower =
            *std::max_element(copy.begin(), copy.begin() + middle);
        median = (median + lower) / 2.0f;
    }
    return median;
}


// Sleeps on the gate until the predicate is true.  The wait is sliced so a
// Stop request from the UI is still noticed while the main thread sleeps; the
// slice is short enough to be invisible to the user and long enough that the
// main thread no longer burns a core in sched_yield() polling.
constexpr std::chrono::milliseconds kWaitSlice(20);

// Number of pause/yield instructions the main thread spends on a round before
// it falls back to the cv wait above.  It only removes latency from the
// measurement thread's wait; the workers and the timed region are unchanged.
constexpr int kRoundSpinLimit = 20000;

// Time budget for the very first round of a pair and the floor for the later
// rounds (see run_pair): big.LITTLE parts can need well over a second for one
// million handoffs on a slow pair.
constexpr std::uint64_t kFirstRoundTimeoutMs = 20000;
constexpr std::uint64_t kMinimumRoundTimeoutMs = 5000;

template <typename Predicate>
bool wait_for_condition(StartGate& gate, std::chrono::milliseconds timeout,
                        Predicate predicate) {
    std::unique_lock<std::mutex> lock(gate.mutex);
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (predicate()) {
            return true;
        }
        if (gate.abort.load(std::memory_order_acquire) || abort_requested()) {
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        gate.cv.wait_for(lock, kWaitSlice);
    }
}

// Runs one core pair and returns both its fastest sample and whether both
// workers really stayed on the requested CPUs.  A failed pin is not an abort:
// the pair is still measured, but its result is reported as N/A.  A pair on
// one physical core takes the plain minimum over the round samples; every
// other pair takes the floor-guarded minimum instead.
PairOutcome run_pair(int processor1, int processor2, std::uint64_t iterations,
                     std::uint64_t runs, bool owned_mode, bool same_physical) {
    AtomicCell target1(owned_mode ? 1u : 0u);
    AtomicCell target2(0);

    StartGate gate;

    ThreadConfig config1;
    config1.start = owned_mode ? 3 : 1;
    config1.iterations = iterations;
    config1.target = &target1;
    config1.read_target = &target2;
    config1.cpu_index = processor1;
    config1.rounds = static_cast<int>(runs);
    config1.slot = 0;
    config1.gate = &gate;

    ThreadConfig config2;
    config2.start = 2;
    config2.iterations = iterations;
    config2.target = owned_mode ? &target2 : &target1;
    config2.read_target = &target1;
    config2.cpu_index = processor2;
    config2.rounds = static_cast<int>(runs);
    config2.slot = 1;
    config2.gate = &gate;

    // Directional sampling is only useful when a round has enough hand-offs
    // for the mean to be stable, and the buffer must stay small enough for
    // huge iteration counts.
    // The one-way split needs a stamp counter that both cores read from the
    // same time base.  ARM64's CNTVCT_EL0 is a system counter, so there the
    // split is a real one-way measurement.  x86 RDTSC is per core and the
    // firmware is not required to synchronise the cores' TSCs: when it does
    // not, every hop carries a fixed per-core offset, which shows up as an
    // impossible 1.6 ns cell in one direction and an inflated 43 ns cell in
    // the other for the very same pair (i5-8500, 6C6T, 2026-12-02: both
    // directions of every pair summed to a constant 47 ns).  Two
    // unsynchronised clocks cannot recover a one-way delay, so x86 keeps the
    // round-trip sample, whose two ends are timed by one clock.
    // The per-hand-off stamps are read inside the timed window: the worker
    // reads CNTVCT_EL0 immediately after its successful store, i.e. between
    // 'start' and 'end' of the round.  That read is instrument overhead paid
    // on every hand-off (38-42 ns on a Kirin 9000SL class SoC, more than the
    // ~24 ns same-core hand-off it is meant to measure) and it happens
    // 2 * iterations times per sample -- 2,000,000 reads at the default
    // iteration count.  On real ARM devices the directional values it feeds
    // are discarded anyway: the ns_per_tick guard below rejects a 19.2/24/25
    // MHz arch timer, so every round is thrown away and the cell keeps the
    // window latency.  HarmonyOS 1.0 switched the same stamps off for the same
    // reason.  With them off round_window stays empty, forward/backward keep
    // their NaN and the callers fall back to latency_ns -- no cell becomes N/A.
    constexpr bool kPerHandoffStamps = false;
    constexpr bool kStampSharesOneTimeBase =
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
        false;
#else
        true;
#endif
    const bool use_stamps = kPerHandoffStamps && kStampSharesOneTimeBase &&
                            iterations >= 8 && iterations <= (1ULL << 22);
    std::vector<std::uint64_t> stamps1;
    std::vector<std::uint64_t> stamps2;
    if (use_stamps) {
        stamps1.assign(static_cast<std::size_t>(iterations), 0);
        stamps2.assign(static_cast<std::size_t>(iterations), 0);
    }
    config1.stamps = use_stamps ? stamps1.data() : nullptr;
    config1.stamp_capacity = use_stamps ? iterations : 0;
    config2.stamps = use_stamps ? stamps2.data() : nullptr;
    config2.stamp_capacity = use_stamps ? iterations : 0;

    WorkerThread thread1;
    WorkerThread thread2;
    const WorkerFunction worker = owned_mode ? owned_worker : bounce_worker;

    try {
        thread1.start(worker, &config1);
        thread2.start(worker, &config2);

        if (!wait_for_condition(gate, std::chrono::milliseconds(2000),
                                [&gate] {
                                    return gate.ready.load(
                                               std::memory_order_acquire) >= 2;
                                })) {
            abort_pair(gate, config1.rounds);
            gate.cv.notify_all();
            thread1.join();
            thread2.join();
            // Stop press or a failed pair start: both end this pair only.
            if (abort_requested()) {
                return PairOutcome{};
            }
            return failed_pair();
        }

        // A worker that could not be pinned is reported as N/A no matter what
        // the measurement returns, and measuring anyway is not just wasted
        // time: both workers then share one CPU and every handoff waits for a
        // scheduler turn, which takes minutes for a million iterations.  Bail
        // out before the first round instead.
        if (!config1.affinity_ok || !config2.affinity_ok) {
            abort_pair(gate, config1.rounds);
            gate.cv.notify_all();
            thread1.join();
            thread2.join();
            // The broken placement is reported explicitly: a silent N/A could
            // be mistaken for a skipped cell, while this state means the
            // requested pair cannot be measured on this device at all.
            __android_log_print(ANDROID_LOG_WARN, "clbench",
                                "pair %d->%d: worker could not be pinned to "
                                "CPU %d before the first round",
                                processor1, processor2,
                                !config1.affinity_ok ? config1.cpu_index
                                                     : config2.cpu_index);
            return failed_pair();
        }

        // One sample per round; the estimator over these samples (plain
        // minimum for a same-physical-core pair, floor-guarded minimum for a
        // cross-core pair) replaces the old running minimum, which a collapsed
        // round could drag below the true latency.
        std::vector<float> samples;
        samples.reserve(static_cast<std::size_t>(config1.rounds));
        // Per-round directional means and their window values; the final
        // directional latency comes only from rounds whose window value is
        // close to the best round, so noisy rounds cannot decide the mean.
        std::vector<double> round_forward;
        std::vector<double> round_backward;
        std::vector<float> round_window;
        // A round takes 2 * iterations handoffs, so its duration depends on the
        // device and on the pair.  A fixed 500 ms budget used to abort the whole
        // matrix on big.LITTLE parts where a slow pair needs longer than that;
        // the first round gets a generous ceiling and later rounds are budgeted
        // from the measured first round.
        std::chrono::milliseconds round_timeout(kFirstRoundTimeoutMs);
        for (int round = 0; round < config1.rounds; ++round) {
            if (abort_requested()) {
                abort_pair(gate, config1.rounds);
                thread1.join();
                thread2.join();
                return PairOutcome{};
            }

            target1.value.store(owned_mode ? 1u : 0u, std::memory_order_relaxed);
            target2.value.store(0u, std::memory_order_relaxed);
            gate.round_end[0] = 0;
            gate.round_end[1] = 0;

            const std::uint64_t begin = now_ns();
            const std::uint64_t ticks_begin = use_stamps ? cl_stamp() : 0;
            gate.round_go.store(round + 1, std::memory_order_release);
            // A round normally needs far less than kWaitSlice (20 ms): spin
            // with pause/yield first so the handoff loop itself is not held up
            // by a sleep, then fall back to the interruptible cv wait, which
            // still honours Stop and the round timeout.
            const auto round_finished = [&gate, round] {
                return gate.round_done.load(std::memory_order_acquire) >=
                       2 * (round + 1);
            };
            bool finished = false;
            for (int spin = 0; spin < kRoundSpinLimit; ++spin) {
                if (round_finished()) {
                    finished = true;
                    break;
                }
                spin_pause();
            }
            if (!finished) {
                finished = wait_for_condition(gate, round_timeout,
                                              round_finished);
            }
            if (!finished) {
                abort_pair(gate, config1.rounds);
                gate.cv.notify_all();
                thread1.join();
                thread2.join();
                if (abort_requested()) {
                    return PairOutcome{};
                }
                // A stalled round is a failed pair, not a failed matrix: the
                // result is reported as N/A and the remaining pairs still run.
                return failed_pair();
            }
            // The workers publish their own end timestamps; the window closes
            // where the slower of the two stopped working.
            const std::uint64_t end =
                gate.round_end[0] > gate.round_end[1] ? gate.round_end[0]
                                                      : gate.round_end[1];
            if (end <= begin) {
                abort_pair(gate, config1.rounds);
                thread1.join();
                thread2.join();
                return failed_pair();
            }

            const std::uint64_t elapsed_ms = (end - begin) / 1000000ULL;
            round_timeout = std::chrono::milliseconds(
                std::max<std::uint64_t>(kMinimumRoundTimeoutMs,
                                        elapsed_ms * 4 + 2000));

            const std::uint64_t ticks_end = use_stamps ? cl_stamp() : 0;
            const double latency_ns = static_cast<double>(end - begin) /
                                      static_cast<double>(iterations) / 2.0;
            const float value = static_cast<float>(latency_ns);
            samples.push_back(value);
            // Directional samples.  The hand-off chain is fixed per mode, so
            // the k-th store of one worker is paired with the store of the
            // other worker it caused:
            //   bounce: w1 stores 1,3,5... and w2 stores 2,4,6...
            //           w1[k] -> w2[k] -> w1[k+1]
            //   owned:  w2 stores 2,4,6... and w1 stores 3,5,7...
            //           w2[k] -> w1[k] -> w2[k+1]
            // Both stamps follow their store, so the difference is the time
            // the peer needed to observe it.
            if (round > 0 && use_stamps && ticks_end > ticks_begin && end > begin) {
                const double ns_per_tick = static_cast<double>(end - begin) /
                                           static_cast<double>(ticks_end - ticks_begin);
                // Resolution guard: an ARM arch timer at ~19.2 MHz ticks
                // every ~52 ns, coarser than an SMT hop; means built from
                // such stamps carry heavy quantization noise, so the whole
                // directional path stays off and the window value keeps
                // filling every cell.
                if (ns_per_tick <= 10.0) {
                double sum_forward = 0.0;
                double sum_backward = 0.0;
                std::uint64_t count_forward = 0;
                std::uint64_t count_backward = 0;
                const auto add_hop = [ns_per_tick](std::uint64_t later,
                                                   std::uint64_t earlier,
                                                   double* sum,
                                                   std::uint64_t* count) {
                    if (later <= earlier) {
                        return;
                    }
                    const double hop =
                        static_cast<double>(later - earlier) * ns_per_tick;
                    // Anything above 100 us is a descheduled worker, not a
                    // hand-off; one such sample must not decide the mean.
                    if (hop < 100000.0) {
                        *sum += hop;
                        ++*count;
                    }
                };
                if (!owned_mode) {
                    for (std::uint64_t k = 0; k < iterations; ++k) {
                        add_hop(stamps2[k], stamps1[k], &sum_forward,
                                &count_forward);
                    }
                    for (std::uint64_t k = 0; k + 1 < iterations; ++k) {
                        add_hop(stamps1[k + 1], stamps2[k], &sum_backward,
                                &count_backward);
                    }
                } else {
                    for (std::uint64_t k = 0; k < iterations; ++k) {
                        add_hop(stamps1[k], stamps2[k], &sum_backward,
                                &count_backward);
                    }
                    for (std::uint64_t k = 0; k + 1 < iterations; ++k) {
                        add_hop(stamps2[k + 1], stamps1[k], &sum_forward,
                                &count_forward);
                    }
                }
                if (count_forward > iterations / 2 &&
                    count_backward > iterations / 2) {
                    const double forward =
                        sum_forward / static_cast<double>(count_forward);
                    const double backward =
                        sum_backward / static_cast<double>(count_backward);
                    const double average = 0.5 * (forward + backward);
                    // The stamps must describe the same hand-offs as the
                    // window sample.  A mean far away from it means the clock
                    // cannot resolve a hop or a worker was descheduled, so the
                    // round is dropped and the window sample stays in charge.
                    if (average > 0.25 * static_cast<double>(value) &&
                        average < 4.0 * static_cast<double>(value)) {
                        round_forward.push_back(forward);
                        round_backward.push_back(backward);
                        round_window.push_back(value);
                    }
                }
            }
        }
        } // end resolution-guard scope

        thread1.join();
        thread2.join();
        PairOutcome outcome;
        // Estimator of the pair: the plain minimum over the round samples for
        // a same-physical-core pair (pollution can only lengthen a round, so
        // the smallest legal sample is the true hand-off), and the
        // floor-guarded minimum for a cross-core pair (a round that silently
        // shared a core reports a same-core latency a third of the true value
        // and must be discarded).  Pairs with unknown topology take the
        // guarded path.
        const float landing =
            same_physical ? sample_minimum_of(samples)
                          : robust_minimum_of(samples);
        outcome.latency_ns = landing;
        outcome.affinity_ok = config1.affinity_ok && config2.affinity_ok;
        outcome.aborted = false;
        // A placement loss detected by the in-run re-check is reported
        // explicitly; the cell itself still degrades to N/A.
        if (!outcome.affinity_ok && config1.pin_fail_round >= 0) {
            __android_log_print(ANDROID_LOG_WARN, "clbench",
                                "pair %d->%d: worker left CPU %d in round %d "
                                "(scheduler placed it on CPU %d)",
                                processor1, processor2, config1.cpu_index,
                                config1.pin_fail_round, config1.pin_fail_cpu);
        }
        if (!outcome.affinity_ok && config2.pin_fail_round >= 0) {
            __android_log_print(ANDROID_LOG_WARN, "clbench",
                                "pair %d->%d: worker left CPU %d in round %d "
                                "(scheduler placed it on CPU %d)",
                                processor1, processor2, config2.cpu_index,
                                config2.pin_fail_round, config2.pin_fail_cpu);
        }
        if (!round_forward.empty()) {
            // Only rounds whose window value is close to the best round decide
            // the directional latency; a round with background load would
            // otherwise inflate the mean of its hops.
            float best_window = round_window[0];
            for (const float window : round_window) {
                if (window < best_window) {
                    best_window = window;
                }
            }
            const float window_limit =
                best_window <= 0.0f ? best_window : best_window * 1.35f;
            double best_forward = std::numeric_limits<double>::infinity();
            double best_backward = std::numeric_limits<double>::infinity();
            for (std::size_t k = 0; k < round_forward.size(); ++k) {
                if (round_window[k] <= window_limit) {
                    if (round_forward[k] < best_forward) {
                        best_forward = round_forward[k];
                    }
                    if (round_backward[k] < best_backward) {
                        best_backward = round_backward[k];
                    }
                }
            }
            if (best_forward < std::numeric_limits<double>::infinity() &&
                best_backward < std::numeric_limits<double>::infinity()) {
                outcome.forward_ns = static_cast<float>(best_forward);
                outcome.backward_ns = static_cast<float>(best_backward);
            }
        }
        return outcome;
    } catch (...) {
        // Thread creation failed: N/A for this pair instead of a dead matrix.
        abort_pair(gate, config1.rounds);
        gate.cv.notify_all();
        thread1.join();
        thread2.join();
        return failed_pair();
    }
}

// ---------------------------------------------------------------------------
// Java callback sink
// ---------------------------------------------------------------------------

struct ProgressSink {
    JNIEnv* env = nullptr;
    jobject callback = nullptr;
    jmethodID on_pair = nullptr;
    bool failed = false;
};

void emit_pair(ProgressSink& sink, int first, int second, float latency_ns,
               int done, int total) {
    if (sink.failed || sink.env == nullptr || sink.callback == nullptr ||
        sink.on_pair == nullptr) {
        return;
    }
    sink.env->CallVoidMethod(sink.callback, sink.on_pair, first, second,
                             latency_ns, done, total);
    if (sink.env->ExceptionCheck()) {
        sink.env->ExceptionClear();
        sink.failed = true;
    }
}

// ---------------------------------------------------------------------------
// Device information
// ---------------------------------------------------------------------------

std::string read_property(const char* name) {
    char value[PROP_VALUE_MAX] = {};
    if (__system_property_get(name, value) > 0) {
        return std::string(value);
    }
    return std::string();
}

std::string architecture_name() {
#if defined(__aarch64__)
    return "arm64-v8a";
#elif defined(__arm__)
    return "armeabi-v7a";
#elif defined(__x86_64__)
    return "x86_64";
#elif defined(__i386__)
    return "x86";
#else
    return "unknown";
#endif
}

std::string read_topology_text(const std::string& path) {
    std::FILE* file = std::fopen(path.c_str(), "r");
    if (file == nullptr) {
        return {};
    }
    char buffer[128] = {};
    const bool ok = std::fgets(buffer, sizeof(buffer), file) != nullptr;
    std::fclose(file);
    if (!ok) {
        return {};
    }
    std::string value(buffer);
    while (!value.empty() &&
           (value.back() == '\n' || value.back() == '\r' ||
            value.back() == ' ' || value.back() == '\t')) {
        value.pop_back();
    }
    return value;
}

int read_topology_int(const std::string& path) {
    const std::string text = read_topology_text(path);
    if (text.empty()) {
        return -1;
    }
    char* end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0') {
        return -1;
    }
    return static_cast<int>(value);
}

// Physical-core key of one logical CPU: package * 100000 + core_id from
// sysfs, or -1 when the kernel does not expose the topology (never guessed).
int physical_core_key(int cpu) {
    const std::string base =
        "/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/";
    const int package = read_topology_int(base + "topology/physical_package_id");
    const int core = read_topology_int(base + "topology/core_id");
    if (package < 0 || core < 0) {
        return -1;
    }
    return package * 100000 + core;
}

// Informational only: the matrix still uses logical slots.  Returns 0 when the
// kernel does not expose the topology, never a guessed number.
int physical_core_count(int logical) {
    std::vector<int> keys;
    keys.reserve(static_cast<std::size_t>(logical));
    for (int cpu = 0; cpu < logical; ++cpu) {
        const int key = physical_core_key(cpu);
        if (key < 0) {
            continue;
        }
        bool duplicate = false;
        for (const int previous : keys) {
            if (previous == key) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            keys.push_back(key);
        }
    }
    return static_cast<int>(keys.size());
}

// "model|logical cores|cache line|abi|physical cores (0 = unknown)"
std::string device_info() {
    std::string model = read_property("ro.soc.model");
    if (model.empty()) {
        model = read_property("ro.board.platform");
    }
    if (model.empty()) {
        model = read_property("ro.product.model");
    }
    if (model.empty()) {
        model = "Android";
    }

    // Android 4.x bionic reports 1 for _SC_NPROCESSORS_CONF, so take the
    // larger of the two counters instead of trusting CONF alone.
    long configured = sysconf(_SC_NPROCESSORS_CONF);
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online > configured) {
        configured = online;
    }
    if (configured <= 0) {
        configured = 1;
    }

    long line_size = sysconf(_SC_LEVEL1_DCACHE_LINESIZE);
    if (line_size < 32 || line_size > 4096) {
        line_size = 64;
    }

    const int physical = physical_core_count(static_cast<int>(configured));

    // SMT sibling pairs: logical slots that share a physical core.  0 when the
    // kernel does not expose topology (physical unknown), matching the
    // "never a guessed number" rule above.
    const int smt_pairs = (physical > 0 && configured > physical)
                              ? static_cast<int>(configured) - physical
                              : 0;

    char buffer[256] = {};
    std::snprintf(buffer, sizeof(buffer), "%s|%ld|%ld|%s|%d|%d", model.c_str(),
                  configured, line_size, architecture_name().c_str(), physical,
                  smt_pairs);
    return std::string(buffer);
}

// ---------------------------------------------------------------------------
// CSV
// ---------------------------------------------------------------------------

// task-28: final latency values are quantised to 0.25 ns,
// floor(v*4 + 0.5)/4 -- the same definition as HarmonyOS cl_quant_ns().
// NaN and the negative "not available" placeholder pass through untouched so
// N/A cannot turn into a number.  Raw samples and intermediate estimators
// never go through here.
float cl_quant_ns(float value) {
    if (!std::isfinite(value) || value < 0.0f) {
        return value;
    }
    return std::floor(value * 4.0f + 0.5f) / 4.0f;
}

// task-28: export format.  A final value can only appear as 50 / 50.25 / 50.5
// / 50.75: print two decimals, then drop trailing zeros and the trailing dot.
std::string format_ns_final(float value) {
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "%.2f",
                  static_cast<double>(cl_quant_ns(value)));
    std::string text(buffer);
    while (!text.empty() && text.back() == '0') {
        text.pop_back();
    }
    if (!text.empty() && text.back() == '.') {
        text.pop_back();
    }
    return text;
}

std::string build_csv(const std::vector<float>& matrix, int n) {
    std::string output;
    output.reserve(static_cast<std::size_t>(n) * (n * 12 + 8) + 16);

    char buffer[64] = {};

    // Preserve the CLI layout: leading ';' then the column headers.
    output.push_back(';');
    for (int column = 0; column < n; ++column) {
        if (column != 0) {
            output.push_back(';');
        }
        std::snprintf(buffer, sizeof(buffer), "Core %d", column);
        output += buffer;
    }
    output.push_back('\n');

    for (int row = 0; row < n; ++row) {
        std::snprintf(buffer, sizeof(buffer), "Core %d;", row);
        output += buffer;
        for (int column = 0; column < n; ++column) {
            if (column != 0) {
                output.push_back(';');
            }
            if (row == column) {
                output.push_back('x');
            } else {
                const float value =
                    matrix[static_cast<std::size_t>(row) * n + column];
                if (std::isnan(value)) {
                    output += "N/A";
                } else {
                    // task-28: quantised export form: 50 / 50.25 / 50.5 /
                    // 50.75.
                    output += format_ns_final(value);
                }
            }
        }
        output.push_back('\n');
    }

    return output;
}

// ---------------------------------------------------------------------------
// Result state shared with the Java side
// ---------------------------------------------------------------------------

struct ResultState {
    std::mutex mutex;
    std::vector<float> matrix;
    int n = 0;
    std::string csv;
    std::string error;
    bool valid = false;
};

ResultState g_result;

void store_result(std::vector<float> matrix, int n) {
    std::string csv = build_csv(matrix, n);
    std::lock_guard<std::mutex> lock(g_result.mutex);
    g_result.matrix = std::move(matrix);
    g_result.n = n;
    g_result.csv = std::move(csv);
    g_result.valid = true;
}

void store_error(const std::string& message) {
    std::lock_guard<std::mutex> lock(g_result.mutex);
    g_result.error = message;
    g_result.valid = false;
}

// ---------------------------------------------------------------------------
// JNI entry points
// ---------------------------------------------------------------------------

jstring to_java_string(JNIEnv* env, const std::string& value) {
    return env->NewStringUTF(value.c_str());
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_ddyibb_coherencylatency_NativeBench_deviceInfo(JNIEnv* env, jclass) {
    return to_java_string(env, device_info());
}

extern "C" JNIEXPORT jint JNICALL
Java_com_ddyibb_coherencylatency_NativeBench_runMatrix(JNIEnv* env, jclass,
                                                       jint cores,
                                                       jlong iterations,
                                                       jint runs,
                                                       jboolean owned_mode,
                                                       jobject callback) {
    if (cores < 1) {
        return 2;
    }
    if (iterations < 1 || iterations > 100000000LL) {
        return 3;
    }
    if (runs < 1 || runs > 1000) {
        return 4;
    }

    g_abort.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(g_result.mutex);
        g_result.valid = false;
        g_result.error.clear();
    }

    const int n = static_cast<int>(cores);
    const int total_pairs = n * n - n;

    ProgressSink sink;
    if (callback != nullptr) {
        sink.env = env;
        sink.callback = callback;
        jclass callback_class = env->GetObjectClass(callback);
        sink.on_pair = env->GetMethodID(callback_class, "onPair", "(IIFII)V");
        if (sink.on_pair == nullptr) {
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
            store_error("progress callback is missing onPair(IIFII)V");
            return 5;
        }
    }

    // -1.0f marks "not measured yet" so a fresh cell can be told from a real
    // 0; the diagonal is restored to 0.0f at the end.
    std::vector<float> matrix(static_cast<std::size_t>(n) * n, -1.0f);
    bool aborted = false;
    // task-28: ONE pass over the matrix.  Every ordered pair (row, column) is
    // measured exactly once, so a round is n*(n-1) measurements (4 threads:
    // 12, not 24).  The old second pass and the per-cell minimum are gone;
    // the inner per-pair repetition (runs) is unchanged.  Progress increases
    // by one per ordered pair and never exceeds pass_total.
    const int pass_total = total_pairs;
    int pass_pass = 0;

    // Physical-core key per logical CPU (-1 when the kernel does not expose
    // the topology).  A pair whose two CPUs share a key takes the
    // plain-minimum estimator; every other pair, including one with unknown
    // topology, takes the guarded path.
    std::vector<int> physical_keys;
    physical_keys.reserve(static_cast<std::size_t>(n));
    for (int cpu = 0; cpu < n; ++cpu) {
        physical_keys.push_back(physical_core_key(cpu));
    }

    try {
        for (int row = 0; row < n && !aborted; ++row) {
            for (int column = 0; column < n; ++column) {
                if (row == column) {
                    continue;
                }
                if (abort_requested()) {
                    aborted = true;
                    break;
                }
                const bool same_physical =
                    physical_keys[static_cast<std::size_t>(row)] >= 0 &&
                    physical_keys[static_cast<std::size_t>(row)] ==
                        physical_keys[static_cast<std::size_t>(column)];
                PairOutcome pair =
                    run_pair(row, column,
                             static_cast<std::uint64_t>(iterations),
                             static_cast<std::uint64_t>(runs),
                             owned_mode == JNI_TRUE, same_physical);
                if (pair.aborted) {
                    aborted = true;
                    break;
                }
                if (pair.failed) {
                    // A stalled round is usually transient (frequency ramp,
                    // governor or thermal event): give the pair one more try
                    // before reporting N/A.
                    pair = run_pair(row, column,
                                    static_cast<std::uint64_t>(iterations),
                                    static_cast<std::uint64_t>(runs),
                                    owned_mode == JNI_TRUE, same_physical);
                    if (pair.aborted) {
                        aborted = true;
                        break;
                    }
                }
                // A pair whose workers could not really be pinned, or whose
                // round stalled twice, is still consumed so the remaining pairs
                // finish; its value is NaN and the Java layer renders/export it
                // as N/A.  Cell [row][column] is the hand-off from thread row
                // to thread column: the directional sample is used when it
                // survived the guard in run_pair.
                const float raw_value =
                    (!pair.failed && pair.affinity_ok)
                        ? (pair.forward_ns == pair.forward_ns
                               ? pair.forward_ns
                               : pair.latency_ns)
                        : std::numeric_limits<float>::quiet_NaN();
                // task-28: the cell holds a final value, so it is quantised
                // at the moment it is produced.  The callback and the stored
                // matrix / CSV all read this one value; raw samples stay raw.
                const float value = cl_quant_ns(raw_value);
                matrix[static_cast<std::size_t>(row) * n + column] = value;
                ++pass_pass;

                emit_pair(sink, row, column, value, pass_pass, pass_total);
                if (sink.failed) {
                    aborted = true;
                    break;
                }
            }
        }
    } catch (const std::exception& error) {
        store_error(error.what());
        return 6;
    } catch (...) {
        store_error("unknown native error");
        return 6;
    }

    if (aborted) {
        return 1;
    }

    // No averaging and no mirroring: matrix[row * n + column] is the
    // measurement of thread row signalling thread column, so the two directions
    // of a pair stay independent (the matrix may legitimately be asymmetric).

    // The diagonal is never measured; restore the neutral zero after the
    // -1.0f "unmeasured" sentinel.
    for (int i = 0; i < n; ++i) {
        matrix[static_cast<std::size_t>(i) * n + i] = 0.0f;
    }

    store_result(std::move(matrix), n);
    return 0;
}

extern "C" JNIEXPORT jfloatArray JNICALL
Java_com_ddyibb_coherencylatency_NativeBench_matrix(JNIEnv* env, jclass) {
    std::lock_guard<std::mutex> lock(g_result.mutex);
    const jsize length = static_cast<jsize>(g_result.matrix.size());
    jfloatArray array = env->NewFloatArray(length);
    if (array != nullptr && length > 0) {
        env->SetFloatArrayRegion(array, 0, length, g_result.matrix.data());
    }
    return array;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_ddyibb_coherencylatency_NativeBench_csv(JNIEnv* env, jclass) {
    std::lock_guard<std::mutex> lock(g_result.mutex);
    if (!g_result.valid) {
        return nullptr;
    }
    return to_java_string(env, g_result.csv);
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_ddyibb_coherencylatency_NativeBench_lastError(JNIEnv* env, jclass) {
    std::lock_guard<std::mutex> lock(g_result.mutex);
    return to_java_string(env, g_result.error);
}

extern "C" JNIEXPORT void JNICALL
Java_com_ddyibb_coherencylatency_NativeBench_abort(JNIEnv*, jclass) {
    g_abort.store(true, std::memory_order_release);
}
