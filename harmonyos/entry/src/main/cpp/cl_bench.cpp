// NAPI measurement core for CoherencyLatency on HarmonyOS.
//
// The measurement core is the same code as the Android JNI bridge
// (bounce / owned workers, round-based thread pair reuse, min-over-runs
// statistic, symmetric averaging).  JNI callbacks are replaced by a small
// state machine that ArkTS polls, so the UI can keep redrawing while the
// matrix is being measured.

#include <napi/native_api.h>
#include <hilog/log.h>
#include <qos/qos.h>
#include <dlfcn.h>

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <ctime>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
int fast_sched_hint(int scene, int state, int duration, const int* tids,
                    int tid_count);
}

namespace {

constexpr const char* kTag = "CLBench";
constexpr unsigned int kDomain = 0x0C1B;

// ---------------------------------------------------------------------------
// Measurement core
// ---------------------------------------------------------------------------

// HarmonyOS on aarch64 has 128 byte cache lines on some SoCs and 64 on others;
// 128 keeps the two atomics of owned mode apart on either of them.
constexpr std::size_t kAtomicAlignment = 128;
constexpr std::size_t kWorkerStackBytes = 128 * 1024;

struct alignas(kAtomicAlignment) AtomicCell {
    std::atomic<std::uint64_t> value;

    explicit AtomicCell(std::uint64_t initial = 0) : value(initial) {}
};

// round_start[]/round_end[] are filled by the workers themselves: the start
// right after the worker observed round_go, the end right after its own
// measurement loop returned.  Timing the window from the main thread would add
// its scheduling delay to an edge of every sample.
// A hand-off value no round can ever produce: a worker's expected value is
// always current - 1, which is below 2 * iterations.  Parking it in the cell
// tells a worker that is spinning inside a window that the run was aborted.
constexpr std::uint64_t kAbortSentinel = ~static_cast<std::uint64_t>(0);

struct StartGate {
    std::atomic<int> ready{0};
    std::atomic<int> round_go{0};
    std::atomic<int> round_done{0};
    std::atomic<bool> abort{false};
    // Both edges of every sample are stamped by the workers themselves.
    std::uint64_t round_start[2] = {0, 0};
    std::uint64_t round_end[2] = {0, 0};
    // Stamp-counter window around the round, taken by the main thread on both
    // sides of the round_go release (spec 9A).  cntvct is global, so the ratio
    // of the worker window to this window converts stamp ticks to nanoseconds.
    std::uint64_t round_ticks_begin[2] = {0, 0};
    std::uint64_t round_ticks_end[2] = {0, 0};
    // Per-round core clock of each worker, measured before the round starts
    // (spec ②).  Rounds recorded while a cluster is still ramping are dropped.
    std::uint32_t round_mhz[2] = {0, 0};
    // Where each worker really ran during that round (kernel CPU number).
    int round_landing[2] = {-1, -1};
    // Core clock measured immediately before and immediately after the round.
    std::uint32_t round_mhz_before[2] = {0, 0};
    std::uint32_t round_mhz_after[2] = {0, 0};
    // Hand-off cells of the pair being measured (task-250).  abort_pair()
    // parks kAbortSentinel in them so a worker that is inside a bounce window
    // when the abort lands can leave instead of waiting for a partner that has
    // already left the round for good.
    std::atomic<std::uint64_t>* abort_cell[2] = {nullptr, nullptr};
    std::mutex mutex;
    std::condition_variable cv;
};

struct ThreadConfig {
    std::uint64_t start = 0;
    std::uint64_t iterations = 0;
    AtomicCell* target = nullptr;
    AtomicCell* read_target = nullptr;
    // The physical core key shown in the matrix (lowest CPU of its SMT group) ...
    int physical_core = 0;
    // ... and the affinity mask that makes the vendor scheduler land on it.
    int affinity_mask = 0;
    // >= 0 requests one exact logical CPU inside the mask (used for SMT
    // sibling pairs); -1 keeps the physical-core identity check.
    int exact_cpu = -1;
    // SMT fallback: use the group mask as-is and accept either sibling, then
    // verify that the two workers landed on different hardware threads.
    bool group_pin = false;
    // Recovery passes give both workers interactive QoS and a longer pin
    // window, which is the only lever left when the vendor scheduler parks a
    // prime core under load.
    bool high_qos = false;
    int patient_polls = 80;
    int rounds = 0;
    int slot = 0;
    StartGate* gate = nullptr;
    // Set by the worker after pinning and kept up to date by the placement
    // monitor.  A false value means this pair is reported as N/A instead of
    // pretending the number belongs to the requested CPU pair.
    std::atomic<bool> affinity_ok{false};
    std::atomic<bool> placement_ok{true};
    std::atomic<int> tid{0};
    // Spec 9A: per-hand-off stamp buffer for this round and its capacity.
    // Null disables stamping; the worker writes one entry per successful
    // store, so the capacity must be at least the round's iteration count.
    std::uint64_t* stamps = nullptr;
    std::uint64_t stamp_capacity = 0;
    // Where the worker actually ended up, plus why the pin failed.
    int landing_cpu = -1;
    int pin_attempts = 0;
    int pin_errno = 0;
    char pin_allowed[64] = {};
};

std::uint64_t now_ns() {
    struct timespec ts {};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
               static_cast<std::uint64_t>(ts.tv_nsec);
    }
    return 0;
}

// Fine-grained timestamp used to pair individual hand-offs inside a round
// (spec 9A).  On ARM the architected virtual counter is global - every core
// reads the same value - so stamps taken on two different cores can be
// subtracted directly.  Its resolution depends on the SoC counter frequency;
// run_pair converts a full round of stamps into nanoseconds and keeps the
// direction values only when the counter is fine enough to resolve a single
// hand-off.  A coarser counter simply leaves the feature off and the cell
// falls back to the window value, exactly like before this change.
inline std::uint64_t cl_stamp() {
#if defined(__aarch64__) || defined(__arm__)
    std::uint64_t value = 0;
    __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(value));
    return value;
#elif defined(__x86_64__) || defined(__i386__)
    std::uint32_t lo = 0;
    std::uint32_t hi = 0;
    __asm__ __volatile__("lfence; rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<std::uint64_t>(hi) << 32) | lo;
#else
    return now_ns();
#endif
}

// Pause/yield instructions the main thread spends on a round before it falls
// back to the cv wait.  Only the wait of the measurement thread is affected;
// the workers and the timed window are unchanged.
constexpr int kRoundSpinLimit = 20000;

inline void spin_pause() {
#if defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause" ::: "memory");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

// Clock of the core this thread is running on, in cycles per microsecond
// (= MHz), measured with a dependent add chain.
//
// A cache-line hand-off is answered by the responding core, so what this tool
// reports is really "cycles spent divided by the clock of the core that
// answered".  A phone cluster ramps its clock over tens of milliseconds, so two
// otherwise identical rounds can differ by a factor of two just because one of
// them ran before the ramp finished.  Measuring the clock on both sides of
// every round makes that term observable instead of leaving it inside the
// result.
//
// One dependent add costs one cycle on every ARMv8 core in this class, so the
// duration of N adds is N cycles: MHz = N * 1000 / nanoseconds.  The chain is
// unrolled so the loop overhead stays a constant, and the best of several
// repetitions is kept because an interrupt can only make the window longer.
std::uint32_t measure_core_mhz() {
#if defined(__aarch64__) || defined(__arm__)
    constexpr int kAddsPerRep = 4096;
    constexpr int kReps = 5;
    constexpr int kUnroll = 16;
    std::uint64_t best = ~0ULL;
    for (int rep = 0; rep < kReps; ++rep) {
        std::uint64_t value = 1;
        const std::uint64_t start = now_ns();
        for (int index = 0; index < kAddsPerRep / kUnroll; ++index) {
            __asm__ __volatile__(
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1\n\t"
                "add %0, %0, #1"
                : "+r"(value));
        }
        const std::uint64_t end = now_ns();
        if (end > start && end - start < best) {
            best = end - start;
        }
    }
    if (best == 0 || best == ~0ULL) {
        return 0;
    }
    return static_cast<std::uint32_t>(kAddsPerRep * 1000ULL / best);
#else
    return 0;
#endif
}

// Read one integer from a sysfs attribute.  Returns -1 when the file is not
// present or the process is not allowed to read it.
int read_sysfs_int(const char* path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    char buffer[64] = {};
    const ssize_t length = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (length <= 0) {
        return -1;
    }
    buffer[length] = '\0';
    return static_cast<int>(std::strtol(buffer, nullptr, 10));
}

int read_sysfs_int_attr(int cpu, const char* name) {
    char path[160] = {};
    std::snprintf(path, sizeof(path),
                  "/sys/devices/system/cpu/cpu%d/%s", cpu, name);
    return read_sysfs_int(path);
}

// Real hot-plug state of one logical CPU.  The presence of the "online" file
// is not the state: a core that was hot-unplugged keeps its file with a "0" in
// it, and only cpu0 lacks the attribute (it cannot be unplugged).  Reading the
// file content is therefore the only way to tell a parked core from a live one;
// the old check treated every core with a readable file as online, which made
// the enumeration include hot-plugged-down thread numbers.
bool cpu_online_state(int cpu) {
    char path[160] = {};
    std::snprintf(path, sizeof(path),
                  "/sys/devices/system/cpu/cpu%d/online", cpu);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return cpu == 0;
    }
    char text[64] = {};
    const ssize_t length = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (length <= 0) {
        return false;
    }
    text[length] = '\0';
    for (const char* p = text; *p != '\0'; ++p) {
        if (*p >= '0' && *p <= '9') {
            return *p != '0';
        }
    }
    return false;
}

// Diagnostic only: the vendor kernel normally denies cpufreq to app processes,
// but if it is readable it is an independent check on measure_core_mhz().
int read_cpufreq_mhz(int cpu) {
    char path[128] = {};
    std::snprintf(path, sizeof(path),
                  "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    char buffer[32] = {};
    const ssize_t length = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (length <= 0) {
        return -1;
    }
    buffer[length] = '\0';
    return static_cast<int>(std::strtol(buffer, nullptr, 10) / 1000);
}

// Which CPU is this thread really running on?
//
// Three kernel interfaces disagree on this platform, so keep all of them
// visible during diagnosis.  /proc/thread-self/stat names the calling thread
// without going through gettid(), which rules out a wrong-tid read.
int parse_processor_from_stat(const char* buffer) {
    // Field 2 (comm) may contain spaces and is wrapped in parentheses, so the
    // token count starts after the last ')'.
    const char* cursor = std::strrchr(buffer, ')');
    if (cursor == nullptr) {
        return -1;
    }
    ++cursor;
    // Fields 3..38 follow; the processor field is number 39.
    int field = 2;
    while (*cursor != '\0') {
        while (*cursor == ' ') {
            ++cursor;
        }
        if (*cursor == '\0') {
            break;
        }
        ++field;
        if (field == 39) {
            return static_cast<int>(std::strtol(cursor, nullptr, 10));
        }
        while (*cursor != '\0' && *cursor != ' ') {
            ++cursor;
        }
    }
    return -1;
}

int read_processor_from_stat(const char* path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    char buffer[1024] = {};
    const ssize_t length = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (length <= 0) {
        return -1;
    }
    buffer[length] = '\0';
    return parse_processor_from_stat(buffer);
}

// /proc/<tid>/stat is regenerated on every read, so the processor field can be
// sampled repeatedly through one descriptor.  Opening the file for every
// monitor tick cost two open/read/close sequences per millisecond, which is
// pure overhead in the placement watchdog and needless scheduler noise.
class ProcStatReader {
public:
    explicit ProcStatReader(const char* path) {
        std::snprintf(path_, sizeof(path_), "%s", path);
        fd_ = open(path_, O_RDONLY | O_CLOEXEC);
    }
    ~ProcStatReader() {
        if (fd_ >= 0) {
            close(fd_);
        }
    }
    ProcStatReader(const ProcStatReader&) = delete;
    ProcStatReader& operator=(const ProcStatReader&) = delete;

    int processor() {
        if (fd_ < 0) {
            return -1;
        }
        char buffer[1024] = {};
        ssize_t length = pread(fd_, buffer, sizeof(buffer) - 1, 0);
        if (length < 0) {
            // A few proc files reject pread(); seek back and use read().
            if (lseek(fd_, 0, SEEK_SET) < 0) {
                return -1;
            }
            length = read(fd_, buffer, sizeof(buffer) - 1);
        }
        if (length <= 0) {
            return -1;
        }
        buffer[length] = '\0';
        return parse_processor_from_stat(buffer);
    }

private:
    char path_[96] = {};
    int fd_ = -1;
};

int probe_current_cpu_threadself() {
    thread_local ProcStatReader reader("/proc/thread-self/stat");
    return reader.processor();
}

int probe_current_cpu_tid() {
    char path[64] = {};
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat",
                  static_cast<int>(gettid()));
    return read_processor_from_stat(path);
}

int probe_task_cpu(int tid) {
    if (tid <= 0) {
        return -1;
    }
    char path[64] = {};
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    return read_processor_from_stat(path);
}

int probe_current_cpu() {
    int value = probe_current_cpu_threadself();
    if (value >= 0) {
        return value;
    }
    value = probe_current_cpu_tid();
    if (value >= 0) {
        return value;
    }
    return sched_getcpu();
}

// ---------------------------------------------------------------------------
// Per-thread performance request (QoS + uclamp)
// ---------------------------------------------------------------------------
//
// The vendor scheduler treats the prime core specially.  Interactive QoS alone
// is enough for the discovery probe, but a measurement worker can still be
// moved to a mid core after the other worker of the pair starts.  Linux 5.3+
// exposes uclamp through sched_setattr(); raising util_min to 1024 tells the
// vendor scheduler that this thread needs the highest capacity and, unlike a
// plain affinity call, the clamp survives the scheduler's own rebalancing.
// The attributes are captured so a failed request is visible in the log rather
// than silently ignored.
constexpr std::uint64_t kSchedFlagResetOnFork = 0x01;
constexpr std::uint64_t kSchedFlagUtilClampMin = 0x20;
constexpr std::uint64_t kSchedFlagUtilClampMax = 0x40;
constexpr unsigned int kUclampMax = 1024;

// Layout of Linux struct sched_attr (SCHED_ATTR_SIZE_VER1).  The sysroot's
// linux/sched/types.h cannot be included next to <sched.h> because both define
// struct sched_param, so the kernel ABI is mirrored locally.
struct ClSchedAttr {
    std::uint32_t size;
    std::uint32_t sched_policy;
    std::uint64_t sched_flags;
    std::int32_t sched_nice;
    std::uint32_t sched_priority;
    std::uint64_t sched_runtime;
    std::uint64_t sched_deadline;
    std::uint64_t sched_period;
    std::uint32_t sched_util_min;
    std::uint32_t sched_util_max;
};
static_assert(sizeof(ClSchedAttr) == 56, "sched_attr ABI must stay 56 bytes");

struct ThreadPerfState {
    bool qos_captured = false;
    QoS_Level qos = QOS_DEFAULT;
    bool attr_captured = false;
    ClSchedAttr attr {};
    int qos_set_rc = -1;
    int qos_get_rc = -1;
    QoS_Level qos_effective = QOS_DEFAULT;
    int attr_rc = -1;
    int attr_errno = 0;
    bool clamp_verified = false;
    int nice_rc = -1;
    int nice_errno = 0;
    int nice_value = 0;
};

int sched_getattr_raw(pid_t tid, ClSchedAttr* attr) {
    return static_cast<int>(
        syscall(SYS_sched_getattr, tid, attr, static_cast<unsigned int>(sizeof(*attr)), 0U));
}

int sched_setattr_raw(pid_t tid, const ClSchedAttr* attr) {
    return static_cast<int>(syscall(SYS_sched_setattr, tid, attr, 0U));
}

void capture_thread_perf(ThreadPerfState* state) {
    if (state == nullptr) {
        return;
    }
    state->qos_get_rc = OH_QoS_GetThreadQoS(&state->qos);
    state->qos_captured = state->qos_get_rc == 0;
    state->attr.size = static_cast<unsigned int>(sizeof(state->attr));
    state->attr_rc = sched_getattr_raw(0, &state->attr);
    state->attr_captured = state->attr_rc == 0;
    if (!state->attr_captured) {
        state->attr_errno = errno;
    }
}

// Raise the calling worker to interactive QoS and request uclamp 1024/1024.
// The kernel may reject the clamp on older builds; the return value and the
// readback are logged so the next run can distinguish "not applied" from
// "applied but the scheduler still migrated the thread".
void apply_thread_perf(ThreadPerfState* state, int physical, bool high_qos) {
    if (state == nullptr) {
        return;
    }
    const QoS_Level requested_qos =
        high_qos ? QOS_USER_INTERACTIVE
                 : (state->qos_captured ? state->qos : QOS_DEFAULT);
    state->qos_set_rc = OH_QoS_SetThreadQoS(requested_qos);
    state->qos_get_rc =
        state->qos_captured ? OH_QoS_GetThreadQoS(&state->qos_effective) : -1;
    // Only the prime-core workers need the clamp.  Mid/low cores already pin
    // reliably at their inherited QoS; adding a performance request there just
    // invites the scheduler to pull them into the big cluster.
    if (state->attr_captured && high_qos) {
        ClSchedAttr request = state->attr;
        request.size = static_cast<unsigned int>(sizeof(request));
        request.sched_flags =
            (state->attr.sched_flags & kSchedFlagResetOnFork) |
            kSchedFlagUtilClampMin | kSchedFlagUtilClampMax;
        request.sched_util_min = kUclampMax;
        request.sched_util_max = kUclampMax;
        state->attr_rc = sched_setattr_raw(0, &request);
        state->attr_errno = state->attr_rc == 0 ? 0 : errno;
        ClSchedAttr readback {};
        readback.size = static_cast<unsigned int>(sizeof(readback));
        state->clamp_verified =
            sched_getattr_raw(0, &readback) == 0 &&
            readback.sched_util_min == kUclampMax &&
            readback.sched_util_max == kUclampMax;
    }
    // The vendor kernel accepts the uclamp flags but discards them (clamp=0),
    // so try the other documented performance request as well: nice -20.  If
    // the app lacks CAP_SYS_NICE this fails with EPERM and is harmless.
    if (high_qos) {
        errno = 0;
        state->nice_rc = setpriority(PRIO_PROCESS, 0, -20);
        state->nice_errno = state->nice_rc == 0 ? 0 : errno;
        errno = 0;
        state->nice_value = getpriority(PRIO_PROCESS, 0);
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                 "PERF physical=%{public}d high=%{public}d qosCap=%{public}d qosSet=%{public}d qosGet=%{public}d effective=%{public}d attrCap=%{public}d attrSet=%{public}d errno=%{public}d clamp=%{public}d niceRc=%{public}d niceErr=%{public}d nice=%{public}d",
                 physical, high_qos ? 1 : 0, state->qos_captured ? 1 : 0,
                 state->qos_set_rc, state->qos_get_rc,
                 static_cast<int>(state->qos_effective),
                 state->attr_captured ? 1 : 0, state->attr_rc,
                 state->attr_errno, state->clamp_verified ? 1 : 0,
                 state->nice_rc, state->nice_errno, state->nice_value);
}

void read_allowed_list(char* out, std::size_t size) {
    out[0] = '\0';
    const int fd = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    char buffer[4096] = {};
    const ssize_t length = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (length <= 0) {
        return;
    }
    const char* found = std::strstr(buffer, "Cpus_allowed_list:");
    if (found == nullptr) {
        return;
    }
    found += std::strlen("Cpus_allowed_list:");
    while (*found == '\t' || *found == ' ') {
        ++found;
    }
    std::size_t index = 0;
    while (*found != '\0' && *found != '\n' && index + 1 < size) {
        out[index++] = *found++;
    }
    out[index] = '\0';
}

int read_physical_core_key(int cpu);

// exact == false compares the physical-core key (the normal matrix); exact ==
// true compares the kernel CPU number itself (SMT sibling pairs).
bool landing_matches(int actual_cpu, int expected_cpu, bool exact) {
    if (actual_cpu < 0 || expected_cpu < 0) {
        return expected_cpu < 0;
    }
    if (exact) {
        return actual_cpu == expected_cpu;
    }
    return read_physical_core_key(actual_cpu) == expected_cpu;
}

struct PinResult {
    bool ok = false;
    int attempts = 0;
    int last_errno = 0;
    int mask_cpu = -1;
    int actual_cpu = -1;
    char allowed[64] = {};
};

// P10-B: record the kernel's own affinity readback every time a pin is
// attempted, not only on the final failure.  The 72/72 null allowedA/B came
// from this function returning success before the readback line below.
void pin_record_allowed(PinResult* result) {
    read_allowed_list(result->allowed, sizeof(result->allowed));
    if (result->allowed[0] == '\0') {
        std::snprintf(result->allowed, sizeof(result->allowed), "[-1]");
    }
}

// Is the calling thread restricted to exactly one CPU?
bool mask_is_single_cpu(int cpu_index) {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(gettid(), sizeof(set), &set) != 0) {
        return false;
    }
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        const bool present = CPU_ISSET(cpu, &set) != 0;
        if (present != (cpu == cpu_index)) {
            return false;
        }
    }
    return true;
}

// Some vendor kernels rewrite a one-CPU mask into the whole SMT group of that
// physical core (e.g. mask 7 -> CPUs 7+8).  That is still a valid pin for a
// physical-core matrix: every CPU in the readback set belongs to one core.
bool mask_binding_acceptable(int mask_cpu) {
    if (mask_is_single_cpu(mask_cpu)) {
        return true;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(gettid(), sizeof(set), &set) != 0) {
        return false;
    }
    int physical = -1;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &set) == 0) {
            continue;
        }
        const int key = read_physical_core_key(cpu);
        if (physical < 0) {
            physical = key;
        } else if (physical != key) {
            return false;
        }
    }
    return physical >= 0;
}

// Pin the calling thread to one affinity mask and verify where it really runs.
//
// On this vendor kernel sched_getcpu() and the raw getcpu syscall are
// virtualised: after binding to mask 4 they both report CPU 4 while the
// thread is actually executing on CPU 5.  The "processor" field of
// /proc/thread-self/stat is the only interface that agrees with measured
// cross-core latency, so it is the sole landing check here.  The mask readback
// is kept as a second, independent fact because some masks are silently
// rewritten to a whole cluster while sched_setaffinity() still returns 0.
//
bool abort_requested();

// expected_cpu < 0 means "accept whatever stable CPU this mask yields" and is
// used by the discovery pass; otherwise the thread must land on that exact
// kernel CPU or the pin is considered failed.
PinResult pin_current_thread(int mask_cpu, int expected_cpu, int patient_polls = 20,
                            bool exact = false) {
    PinResult result;
    result.mask_cpu = mask_cpu;
    cpu_set_t set;
    CPU_ZERO(&set);
    if (mask_cpu <= -100) {
        // Encoded SMT-group mask: -100-first_cpu covers first_cpu and its
        // sibling.  Some vendor kernels only honour a core when both of its
        // threads are in the affinity set.
        const int first = -mask_cpu - 100;
        if (first < 0 || first + 1 >= CPU_SETSIZE) {
            result.last_errno = EINVAL;
            return result;
        }
        CPU_SET(first, &set);
        CPU_SET(first + 1, &set);
    } else {
        if (mask_cpu < 0 || mask_cpu >= CPU_SETSIZE) {
            result.last_errno = EINVAL;
            return result;
        }
        CPU_SET(mask_cpu, &set);
    }

    for (int attempt = 0; attempt < 24; ++attempt) {
        if (abort_requested()) {
            return result;
        }
        ++result.attempts;
        result.last_errno = sched_setaffinity(gettid(), sizeof(set), &set) == 0
                                ? 0
                                : errno;
        for (int spin = 0; spin < 256; ++spin) {
            spin_pause();
        }
        result.actual_cpu = probe_current_cpu_threadself();
        if (result.last_errno == 0 && result.actual_cpu >= 0 &&
            landing_matches(result.actual_cpu, expected_cpu, exact)) {
            result.ok = true;
            pin_record_allowed(&result);
            return result;
        }
    }

    for (int attempt = 0; attempt < patient_polls; ++attempt) {
        if (abort_requested()) {
            return result;
        }
        ++result.attempts;
        result.last_errno = sched_setaffinity(gettid(), sizeof(set), &set) == 0
                                ? 0
                                : errno;
        struct timespec pause_time {};
        pause_time.tv_nsec = patient_polls > 20 ? 5000000 : 500000;  // 5 ms when patient
        nanosleep(&pause_time, nullptr);
        result.actual_cpu = probe_current_cpu_threadself();
        if (result.last_errno == 0 && result.actual_cpu >= 0 &&
            landing_matches(result.actual_cpu, expected_cpu, exact)) {
            result.ok = true;
            pin_record_allowed(&result);
            return result;
        }
    }

    pin_record_allowed(&result);
    return result;
}

// Pins accepted on the kernel's affinity readback instead of on sampling.  The
// device log ('WORKER group pin failed ... actual=7') showed sched_setaffinity()
// returning 0 with the thread already on the right physical core while the
// 24-sample window still missed min_hits, so a failing sampler was being
// reported as a failing pin.
std::atomic<int> g_pin_soft_accepts{0};

// True when the kernel's own readback restricts this thread to CPUs that all
// belong to the requested physical core.  Affinity readback is authoritative
// about the restriction; sampling under load is not.
bool affinity_readback_covers_core(int physical) {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(gettid(), sizeof(set), &set) != 0) {
        return false;
    }
    int seen = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &set) == 0) {
            continue;
        }
        ++seen;
        if (read_physical_core_key(cpu) != physical) {
            return false;
        }
    }
    return seen > 0;
}

// Pin like the discovery probe: apply the mask once, then let the thread
// settle before sampling.  Repeatedly calling sched_setaffinity() in a tight
// loop makes the vendor scheduler keep rewriting the mask; one application
// followed by a short sampling window is what made discovery reliable.
PinResult pin_group_verified(int mask_cpu, int physical, int patient_polls,
                            int min_hits = 18) {
    PinResult result = pin_current_thread(mask_cpu, -1, patient_polls);
    if (!result.ok) {
        return result;
    }
    constexpr int kSamples = 24;
    int hits = 0;
    int last_cpu = result.actual_cpu;
    int stable_cpu = -1;
    for (int sample = 0; sample < kSamples; ++sample) {
        for (int spin = 0; spin < 40000; ++spin) {
            spin_pause();
        }
        const int cpu = probe_current_cpu_threadself();
        if (cpu >= 0) {
            last_cpu = cpu;
            if (read_physical_core_key(cpu) == physical) {
                ++hits;
                stable_cpu = cpu;
            }
        }
    }
    // P8-F: the last sample of the window is often a drifted one (the vendor
    // scheduler moves the thread off its mask and back).  Reporting it made a
    // correctly pinned worker look misplaced ("group pinned physical=7 ...
    // actual=5") and the pair check then rejected a pair that was fine, so the
    // landing handed upwards is a CPU that was really observed on the core.
    result.actual_cpu = stable_cpu >= 0 ? stable_cpu : last_cpu;
    if (hits >= min_hits) {
        result.ok = true;
        return result;
    }
    // Second chance: the mask readback proves the thread is confined to this
    // physical core even though this sampling window drifted (a busy sibling
    // and the vendor scheduler can starve the sampler without the affinity
    // being lost).  Per-round placement monitoring still catches real
    // migration afterwards, so this is a signal, not a blank cheque.
    //
    // The readback only proves which CPUs are *allowed*, never where the
    // thread actually runs, so the landing is checked as well (P0-B).  The
    // device log shows "WORKER group pin soft-accepted physical=3
    // mask=-103 actual=6": sched_setaffinity() reported success while the
    // worker ran on another physical core, so that pair was measured against
    // the wrong core and retried 86 times without ever keeping a round.  A
    // landing outside the target core is a failed pin, not a soft accept.
    // P8-F: the second chance needs real evidence.  A worker that spent 21 of
    // 24 samples on another core is not "sampled at a bad moment", it is not
    // pinned; accepting it produced pairs whose workers drifted away and whose
    // rounds were all discarded.
    if (result.last_errno == 0 && affinity_readback_covers_core(physical) &&
        last_cpu >= 0 && read_physical_core_key(last_cpu) == physical &&
        hits * 4 >= kSamples) {
        g_pin_soft_accepts.fetch_add(1, std::memory_order_relaxed);
        OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                     "WORKER group pin soft-accepted physical=%{public}d mask=%{public}d actual=%{public}d hits=%{public}d/%{public}d",
                     physical, mask_cpu, last_cpu, hits, kSamples);
        result.ok = true;
        return result;
    }
    return result;
}

// ---------------------------------------------------------------------------
// Pinnable core detection
// ---------------------------------------------------------------------------
//
// The vendor scheduler does not preserve CPU numbering: binding to mask 4 may
// land on kernel CPU 5, while sched_getcpu() keeps reporting 4.  A CPU is
// usable only when the real "processor" field stays on one value over several
// samples.  Discovery tries every mask in its own thread and records the
// mask -> actual-CPU mapping used later by Start().

struct CoreBinding {
    // Lowest CPU number of the SMT group; this is the stable physical identity.
    int physical = 0;
    // Preferred affinity CPU number that reaches this physical core.
    int mask = 0;
    // One real CPU observed there (CPU numbers within an SMT group are aliases).
    int sample_cpu = -1;
    // All masks that reached this physical core during discovery, best first.
    std::vector<int> masks;
};

std::vector<CoreBinding> g_core_bindings;

int mask_candidates_for_core(int physical, int* out, int capacity);
int mask_candidates_for_thread(int thread, int* out, int capacity);

constexpr int kTopologyCacheSize = 256;
constexpr unsigned long long kUnknownSiblings = ~0ULL;

// The SMT topology is fixed for the lifetime of the process.  Reading sysfs
// for every placement sample was the second-largest syscall source after the
// /proc monitor, so cache the per-CPU masks once.
struct SiblingMaskCache {
    std::atomic<unsigned long long> values[kTopologyCacheSize];
    SiblingMaskCache() {
        for (auto& value : values) {
            value.store(kUnknownSiblings, std::memory_order_relaxed);
        }
    }
};
SiblingMaskCache g_sibling_mask_cache;

unsigned long long read_thread_siblings_mask(int cpu) {
    if (cpu < 0 || cpu >= CPU_SETSIZE) {
        return 0;
    }
    if (cpu < kTopologyCacheSize) {
        const unsigned long long cached =
            g_sibling_mask_cache.values[cpu].load(std::memory_order_relaxed);
        if (cached != kUnknownSiblings) {
            return cached;
        }
    }
    char path[160] = {};
    std::snprintf(path, sizeof(path),
                  "/sys/devices/system/cpu/cpu%d/topology/thread_siblings", cpu);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }
    char buffer[64] = {};
    const ssize_t length = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (length <= 0) {
        return 0;
    }
    buffer[length] = '\0';
    const unsigned long long mask = std::strtoull(buffer, nullptr, 16);
    if (cpu < kTopologyCacheSize && mask != 0) {
        g_sibling_mask_cache.values[cpu].store(mask, std::memory_order_relaxed);
    }
    return mask;
}

// Lowest CPU of the thread_siblings mask is a stable physical-core key on
// this platform (0x60 for CPU5+CPU6 -> core 5, 0x18 for CPU3+CPU4 -> core 3).
int read_physical_core_key(int cpu) {
    const unsigned long long mask = read_thread_siblings_mask(cpu);
    if (mask == 0) {
        return cpu;
    }
    return __builtin_ctzll(mask);
}

// Fill out[] with the logical CPUs that share one physical core.  Returns the
// number of siblings (0 when sysfs is unavailable).
int read_smt_siblings(int physical, int* out, int capacity) {
    const unsigned long long mask = read_thread_siblings_mask(physical);
    int count = 0;
    for (int bit = 0; bit < 64 && count < capacity; ++bit) {
        if ((mask & (1ULL << bit)) != 0) {
            out[count++] = bit;
        }
    }
    return count;
}

// P8-C: the other logical CPU that shares this one's physical core, -1 when the
// core has no SMT sibling or sysfs is unreadable.  The same-core SMT pair needs
// exactly this number to split its two workers onto two hardware threads.
int smt_peer_of(int cpu) {
    if (cpu < 0) {
        return -1;
    }
    int siblings[8] = {};
    const int count = read_smt_siblings(read_physical_core_key(cpu), siblings, 8);
    for (int index = 0; index < count; ++index) {
        if (siblings[index] != cpu) {
            return siblings[index];
        }
    }
    return -1;
}

// P8-C: move an already-running benchmark worker (never the caller) onto one
// logical CPU and read its real placement back from /proc/<tid>/stat, which is
// the only interface that tells the truth about placement on this kernel.
// Returns the CPU the thread really ran on (== cpu when the move took effect),
// or -1 when it could not be sampled at all.
int rebind_worker_tid(int tid, int cpu) {
    if (tid <= 0 || cpu < 0 || cpu >= CPU_SETSIZE) {
        return -1;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(tid, sizeof(set), &set) != 0) {
        return -1;
    }
    char path[64] = {};
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    ProcStatReader reader(path);
    int last = -1;
    for (int sample = 0; sample < 48; ++sample) {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        const int landed = reader.processor();
        if (landed >= 0) {
            last = landed;
            if (landed == cpu) {
                return cpu;
            }
        }
    }
    return last;
}

// P8-D: run_pair() call counter.  A direction records the delta it observed, so
// the diag report can prove the direction wrapper really invoked run_pair
// instead of only sleeping (the old pinAttempts=0 next to a 12 s wall).
std::atomic<int> g_pair_calls{0};
// P8-C: same-core SMT pairs whose two workers were found on one hardware
// thread.  Counted per detection so a report can see the fallback fire.
std::atomic<int> g_smt_collisions{0};
// P8-E: "still conflicting" bookkeeping.  pin_conflict_cells counted every
// direction that *ended* a pass on a shared hardware thread, but a later pass
// or the recovery sweep usually pins the same direction cleanly, so the note
// claimed N/A cells on runs whose matrix was complete.  The map holds only the
// directions whose final state is still a landing conflict.
std::mutex g_conflict_mutex;
std::map<long long, int> g_conflict_final;  // guarded by g_conflict_mutex

long long conflict_key(int row, int column, bool reverse) {
    return (static_cast<long long>(row) << 20) |
           (static_cast<long long>(column) << 8) | (reverse ? 1 : 0);
}
void mark_final_conflict(int row, int column, bool reverse, bool conflict) {
    std::lock_guard<std::mutex> lock(g_conflict_mutex);
    const long long key = conflict_key(row, column, reverse);
    if (conflict) {
        g_conflict_final[key] = 1;
    } else {
        g_conflict_final.erase(key);
    }
}
int final_conflict_cells() {
    std::lock_guard<std::mutex> lock(g_conflict_mutex);
    return static_cast<int>(g_conflict_final.size());
}
void clear_final_conflicts() {
    std::lock_guard<std::mutex> lock(g_conflict_mutex);
    g_conflict_final.clear();
}

// ---------------------------------------------------------------------------
// Device topology
// ---------------------------------------------------------------------------
//
// CPU numbering is not portable: a four-cluster phone can put its prime core
// on CPU 0, another puts it on CPU 7, and physical_package_id is sometimes the
// cluster id and sometimes 0 for every cluster.  The matrix therefore keys
// "prime" off measured topology, never off a CPU number.

struct CpuTopology {
    int cpu_count = 0;
    int capacity[256] = {};
    int package_id[256] = {};
    int max_freq[256] = {};
    int physical[256] = {};
    int cluster_of[256] = {};
    // Average capacity (or max frequency when capacity is unavailable) of
    // every cluster, and the physical cores in the highest-performance one.
    std::vector<int> cluster_capacity;
    std::vector<int> prime_cores;
    int prime_cluster = -1;

    bool is_prime_physical(int physical_core) const {
        return std::find(prime_cores.begin(), prime_cores.end(),
                         physical_core) != prime_cores.end();
    }
    bool is_prime_thread(int cpu) const {
        return cpu >= 0 && cpu < cpu_count &&
               is_prime_physical(physical[cpu]);
    }
};

CpuTopology build_cpu_topology() {
    CpuTopology topo;
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    topo.cpu_count = (online > 0 && online < 256) ? static_cast<int>(online) : 1;
    bool package_known = topo.cpu_count > 0;
    bool capacity_known = topo.cpu_count > 0;
    bool freq_known = topo.cpu_count > 0;
    for (int cpu = 0; cpu < topo.cpu_count; ++cpu) {
        topo.capacity[cpu] = read_sysfs_int_attr(cpu, "cpu_capacity");
        char path[160] = {};
        std::snprintf(path, sizeof(path),
                      "/sys/devices/system/cpu/cpu%d/topology/physical_package_id",
                      cpu);
        topo.package_id[cpu] = read_sysfs_int(path);
        topo.max_freq[cpu] =
            read_sysfs_int_attr(cpu, "cpufreq/cpuinfo_max_freq");
        topo.physical[cpu] = read_physical_core_key(cpu);
        topo.cluster_of[cpu] = -1;
        if (topo.capacity[cpu] <= 0) {
            capacity_known = false;
        }
        if (topo.package_id[cpu] < 0) {
            package_known = false;
        }
        if (topo.max_freq[cpu] <= 0) {
            freq_known = false;
        }
    }
    const auto distinct_values = [](const int* values, int count) {
        std::vector<int> found;
        for (int index = 0; index < count; ++index) {
            if (values[index] >= 0 &&
                std::find(found.begin(), found.end(), values[index]) ==
                    found.end()) {
                found.push_back(values[index]);
            }
        }
        return static_cast<int>(found.size());
    };
    // Prefer physical_package_id: on HarmonyOS phones it is normally the
    // cluster id.  Some vendors report 0 for every CPU, in which case the
    // static cpu_capacity (or the maximum frequency as a weaker fallback)
    // gives the same grouping.
    const bool use_package =
        package_known && distinct_values(topo.package_id, topo.cpu_count) > 1;
    const bool use_capacity =
        !use_package && capacity_known &&
        distinct_values(topo.capacity, topo.cpu_count) > 1;
    const bool use_freq =
        !use_package && !use_capacity && freq_known &&
        distinct_values(topo.max_freq, topo.cpu_count) > 1;

    std::vector<int> keys;
    for (int cpu = 0; cpu < topo.cpu_count; ++cpu) {
        int key = 0;
        if (use_package) {
            key = topo.package_id[cpu];
        } else if (use_capacity) {
            key = topo.capacity[cpu];
        } else if (use_freq) {
            key = topo.max_freq[cpu];
        }
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
            keys.push_back(key);
        }
    }
    std::sort(keys.begin(), keys.end());
    topo.cluster_capacity.assign(keys.size(), 0);
    std::vector<int> cluster_counts(keys.size(), 0);
    for (int cpu = 0; cpu < topo.cpu_count; ++cpu) {
        int key = 0;
        if (use_package) {
            key = topo.package_id[cpu];
        } else if (use_capacity) {
            key = topo.capacity[cpu];
        } else if (use_freq) {
            key = topo.max_freq[cpu];
        }
        const int cluster = static_cast<int>(
            std::lower_bound(keys.begin(), keys.end(), key) - keys.begin());
        topo.cluster_of[cpu] = cluster;
        const int weight = topo.capacity[cpu] > 0 ? topo.capacity[cpu]
                           : topo.max_freq[cpu] > 0 ? topo.max_freq[cpu] / 1000
                                                     : 0;
        topo.cluster_capacity[cluster] += weight;
        ++cluster_counts[cluster];
    }
    int prime = -1;
    for (std::size_t cluster = 0; cluster < keys.size(); ++cluster) {
        if (cluster_counts[cluster] > 0) {
            topo.cluster_capacity[cluster] /= cluster_counts[cluster];
        }
        if (topo.cluster_capacity[cluster] > 0 &&
            (prime < 0 || topo.cluster_capacity[cluster] >
                              topo.cluster_capacity[prime])) {
            prime = static_cast<int>(cluster);
        }
    }
    // A single homogeneous cluster has no prime tier: do not give every core
    // the interactive-QoS treatment that is meant only for the fastest one.
    topo.prime_cluster = keys.size() > 1 ? prime : -1;
    // A package id is not always one performance tier: some vendors group
    // several clusters under the same package.  Pick the fastest physical
    // cores by their own capacity (or maximum frequency), not by every core in
    // the winning cluster, so a mid core that shares the package is not given
    // the prime-core treatment.
    int prime_weight = 0;
    for (int cpu = 0; cpu < topo.cpu_count; ++cpu) {
        const int weight = topo.capacity[cpu] > 0 ? topo.capacity[cpu]
                           : topo.max_freq[cpu] > 0 ? topo.max_freq[cpu] / 1000
                                                     : 0;
        if (weight > prime_weight) {
            prime_weight = weight;
        }
    }
    if (topo.prime_cluster >= 0 && prime_weight > 0) {
        for (int cpu = 0; cpu < topo.cpu_count; ++cpu) {
            const int weight = topo.capacity[cpu] > 0 ? topo.capacity[cpu]
                               : topo.max_freq[cpu] > 0 ? topo.max_freq[cpu] / 1000
                                                         : 0;
            if (weight == prime_weight &&
                std::find(topo.prime_cores.begin(), topo.prime_cores.end(),
                          topo.physical[cpu]) == topo.prime_cores.end()) {
                topo.prime_cores.push_back(topo.physical[cpu]);
            }
        }
        std::sort(topo.prime_cores.begin(), topo.prime_cores.end());
    }
    char prime_text[96] = {};
    int used = 0;
    for (std::size_t index = 0;
         index < topo.prime_cores.size() && used < 80; ++index) {
        used += std::snprintf(prime_text + used, sizeof(prime_text) - used,
                              index == 0 ? "%d" : ",%d",
                              topo.prime_cores[index]);
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                 "TOPO3 cpus=%{public}d clusters=%{public}d prime=%{public}d primeCores=%{public}s package=%{public}d capacity=%{public}d freq=%{public}d",
                 topo.cpu_count, static_cast<int>(keys.size()),
                 topo.prime_cluster, prime_text, use_package ? 1 : 0,
                 use_capacity ? 1 : 0, use_freq ? 1 : 0);
    return topo;
}

const CpuTopology& cpu_topology() {
    static const CpuTopology topology = build_cpu_topology();
    return topology;
}

// Task-128 landing policy (AL00U/AL10U device evidence): the vendor kernel
// widens a narrow affinity mask to the whole cluster, so a cross-core worker
// can land on either sibling of either core.  What a cross-core cell must
// still prove is that the two threads sat on two *different* physical cores
// belonging to the two labelled clusters; a thread that drifted out of its
// cluster measured another cluster and is dropped.
bool landing_in_cluster(int landing, int cpu) {
    if (landing < 0 || cpu < 0) {
        return false;
    }
    const CpuTopology& topology = cpu_topology();
    if (landing >= topology.cpu_count || cpu >= topology.cpu_count) {
        return false;
    }
    return topology.cluster_of[landing] == topology.cluster_of[cpu];
}

// Affinity encoding for a whole SMT group.  A thread-mode cross-core worker
// only has to land somewhere on its own physical core, so give the scheduler
// both siblings instead of one logical CPU.  This is what makes a full 9x9
// thread matrix possible on SoCs whose scheduler refuses a single-thread mask.
int group_mask_for_cpu(int cpu) {
    int siblings[8] = {};
    const int count =
        read_smt_siblings(read_physical_core_key(cpu), siblings, 8);
    if (count >= 2) {
        return -100 - siblings[0];
    }
    return cpu;
}

// "3/4" for a physical core with two SMT threads, "0" for a single-thread core.
std::string physical_threads_string(int physical) {
    const unsigned long long mask = read_thread_siblings_mask(physical);
    if (mask == 0) {
        return std::to_string(physical);
    }
    std::string out;
    for (int cpu = 0; cpu < 64; ++cpu) {
        if ((mask & (1ULL << cpu)) != 0) {
            if (!out.empty()) {
                out.push_back('/');
            }
            out += std::to_string(cpu);
        }
    }
    return out.empty() ? std::to_string(physical) : out;
}

struct ProbeContext {
    int mask = 0;
    int physical = -1;
    int sample_cpu = -1;
    int hits = 0;
    bool stable = false;
    char detail[512] = {};
};

// Count which *physical core* a freshly pinned thread really runs on.  The
// vendor scheduler may alternate between the SMT thread numbers of one core;
// those numbers are aliases.  A majority vote on the physical key is much
// more reliable than requiring one exact CPU number.
struct ProbeVote {
    int physical = -1;
    int sample_cpu = -1;
    int hits = 0;
};

std::vector<int> probe_pinnable_cores() {
    g_core_bindings.clear();
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    const int count = (online > 0 && online < 256) ? static_cast<int>(online) : 1;
    // Number of logical CPUs the kernel exposes, online or not.  Enumeration
    // walks this range and filters by real online state, because after a
    // hot-plug the online count no longer matches the CPU numbering.
    const long configured = sysconf(_SC_NPROCESSORS_CONF);
    const int nr_cpus =
        (configured > 0 && configured < 256) ? static_cast<int>(configured) : count;
    {
        cpu_set_t allowed;
        CPU_ZERO(&allowed);
        sched_getaffinity(gettid(), sizeof(allowed), &allowed);
        char list[128] = {};
        int used = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && used < 120; ++cpu) {
            if (CPU_ISSET(cpu, &allowed) != 0) {
                used += std::snprintf(list + used, sizeof(list) - used,
                                      used == 0 ? "%d" : ",%d", cpu);
            }
        }
        OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                     "AFFINITY current=%{public}s", list);
        for (int cpu = 0; cpu < nr_cpus; ++cpu) {
            const bool is_online = cpu_online_state(cpu);
            OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                         "TOPO cpu=%{public}d sib=0x%{public}llx key=%{public}d onlineFile=%{public}d",
                         cpu, read_thread_siblings_mask(cpu),
                         read_physical_core_key(cpu), is_online ? 1 : 0);
            char cluster_path[160] = {};
            char core_path[160] = {};
            char package_path[160] = {};
            std::snprintf(cluster_path, sizeof(cluster_path),
                          "/sys/devices/system/cpu/cpu%d/topology/cluster_id", cpu);
            std::snprintf(core_path, sizeof(core_path),
                          "/sys/devices/system/cpu/cpu%d/topology/core_id", cpu);
            std::snprintf(package_path, sizeof(package_path),
                          "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
            OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                         "TOPO2 cpu=%{public}d cluster=%{public}d core=%{public}d pkg=%{public}d cap=%{public}d maxK=%{public}d curM=%{public}d",
                         cpu, read_sysfs_int(cluster_path),
                         read_sysfs_int(core_path), read_sysfs_int(package_path),
                         read_sysfs_int_attr(cpu, "cpu_capacity"),
                         read_sysfs_int_attr(cpu, "cpufreq/cpuinfo_max_freq"),
                         read_cpufreq_mhz(cpu));
        }
    }
    std::vector<int> mask_codes;
    {
        cpu_set_t allowed;
        CPU_ZERO(&allowed);
        sched_getaffinity(gettid(), sizeof(allowed), &allowed);
        for (int cpu = 0; cpu < nr_cpus; ++cpu) {
            // Both conditions matter: an offline core cannot be bound even if
            // the affinity mask still lists it, and a core outside the mask
            // cannot be bound even though it is online.
            if (!cpu_online_state(cpu) || CPU_ISSET(cpu, &allowed) == 0) {
                continue;
            }
            mask_codes.push_back(cpu);
        }
    }
    // Also try each SMT pair as one affinity set (encoded as -100-first_cpu).
    // Only pairs whose two thread numbers were both enumerated above are
    // offered: a group mask naming an offline sibling is rejected by the
    // scheduler and cost a probe attempt on every run.
    const int enumerated = static_cast<int>(mask_codes.size());
    for (int index = 0; index < enumerated; ++index) {
        const int cpu = mask_codes[static_cast<std::size_t>(index)];
        const unsigned long long siblings = read_thread_siblings_mask(cpu);
        int first = -1;
        int bits = 0;
        for (int bit = 0; bit < 64; ++bit) {
            if ((siblings & (1ULL << bit)) != 0) {
                if (first < 0) {
                    first = bit;
                }
                ++bits;
            }
        }
        if (bits != 2 || first != cpu) {
            continue;
        }
        const int sibling = cpu + 1;
        const bool sibling_available =
            sibling < nr_cpus &&
            std::find(mask_codes.begin(),
                      mask_codes.begin() + enumerated, sibling) !=
                mask_codes.begin() + enumerated;
        if (sibling_available) {
            mask_codes.push_back(-100 - cpu);
        }
    }
    for (const int mask : mask_codes) {
        ProbeContext best;
        best.mask = mask;
        int probe_attempts = 0;
        for (int pass = 0; pass < 3; ++pass) {
        ++probe_attempts;
        ProbeContext context;
        context.mask = mask;
        pthread_t thread{};
        const int created = pthread_create(
            &thread, nullptr,
            [](void* arg) -> void* {
                auto* ctx = static_cast<ProbeContext*>(arg);
                OH_QoS_SetThreadQoS(QOS_USER_INTERACTIVE);
                const PinResult pin = pin_current_thread(ctx->mask, -1);
                if (!pin.ok) {
                    ctx->sample_cpu = pin.actual_cpu;
                    std::snprintf(ctx->detail, sizeof(ctx->detail),
                                  "pin_errno=%d attempts=%d allowed=%s",
                                  pin.last_errno, pin.attempts, pin.allowed);
                    return nullptr;
                }
                ProbeVote votes[8] = {};
                constexpr int kSamples = 24;
                int distinct = 0;
                for (int sample = 0; sample < kSamples; ++sample) {
                    for (int spin = 0; spin < 40000; ++spin) {
                        spin_pause();
                    }
                    const int cpu = probe_current_cpu_threadself();
                    if (cpu < 0) {
                        continue;
                    }
                    const int physical = read_physical_core_key(cpu);
                    int slot = -1;
                    for (int index = 0; index < distinct; ++index) {
                        if (votes[index].physical == physical) {
                            slot = index;
                            break;
                        }
                    }
                    if (slot < 0 && distinct < 8) {
                        slot = distinct++;
                        votes[slot].physical = physical;
                        votes[slot].sample_cpu = cpu;
                    }
                    if (slot >= 0) {
                        ++votes[slot].hits;
                    }
                }
                int best = -1;
                for (int index = 0; index < distinct; ++index) {
                    if (best < 0 || votes[index].hits > votes[best].hits) {
                        best = index;
                    }
                }
                ctx->physical = best >= 0 ? votes[best].physical : -1;
                ctx->sample_cpu = best >= 0 ? votes[best].sample_cpu : -1;
                ctx->hits = best >= 0 ? votes[best].hits : 0;
                // Require a clear majority: at most one quarter of the samples
                // may be elsewhere.  This tolerates one scheduler hiccup but
                // never mistakes a migrating thread for a pinned one.
                ctx->stable = ctx->physical >= 0 &&
                              votes[best].hits * 4 >= kSamples * 3;
                int used = 0;
                for (int index = 0; index < distinct && used < 480; ++index) {
                    used += std::snprintf(
                        ctx->detail + used, sizeof(ctx->detail) - used,
                        index == 0 ? "p%d:%d/%d" : ",p%d:%d/%d",
                        votes[index].physical, votes[index].sample_cpu,
                        votes[index].hits);
                }
                return nullptr;
            },
            &context);
        if (created == 0) {
            pthread_join(thread, nullptr);
        }
        if (context.stable && !best.stable) {
            best = context;
        } else if (context.stable == best.stable && context.hits > best.hits) {
            best = context;
        }
        if (best.stable && best.hits >= 20) {
            break;
        }
        }
        ProbeContext context = best;
        OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                     "PROBE mask=%{public}d physical=%{public}d sample=%{public}d votes=%{public}d/24 stable=%{public}d tries=%{public}d [%{public}s]",
                     context.mask, context.physical, context.sample_cpu,
                     context.hits, context.stable ? 1 : 0, probe_attempts,
                     context.detail);
        if (!context.stable || context.physical < 0) {
            continue;
        }
        bool found = false;
        for (CoreBinding& binding : g_core_bindings) {
            if (binding.physical == context.physical) {
                found = true;
                if (std::find(binding.masks.begin(), binding.masks.end(),
                              context.mask) == binding.masks.end()) {
                    binding.masks.push_back(context.mask);
                }
                // Prefer the mask that lands on the exact CPU it names;
                // otherwise keep the first mask that reaches this core.
                if (context.mask == context.sample_cpu &&
                    binding.mask != binding.sample_cpu) {
                    binding.mask = context.mask;
                    binding.sample_cpu = context.sample_cpu;
                }
                break;
            }
        }
        if (!found) {
            CoreBinding binding;
            binding.physical = context.physical;
            binding.mask = context.mask;
            binding.sample_cpu = context.sample_cpu;
            binding.masks.push_back(context.mask);
            g_core_bindings.push_back(binding);
        }
    }
    std::sort(g_core_bindings.begin(), g_core_bindings.end(),
              [](const CoreBinding& first, const CoreBinding& second) {
                  return first.physical < second.physical;
              });
    std::vector<int> cores;
    for (const CoreBinding& binding : g_core_bindings) {
        cores.push_back(binding.physical);
    }
    return cores;
}


void bounce_worker(ThreadConfig* config) {
    std::atomic<std::uint64_t>& target = config->target->value;
    std::uint64_t* const stamps = config->stamps;
    const std::uint64_t stamp_capacity = config->stamp_capacity;
    std::uint64_t current = config->start;
    const std::uint64_t limit = 2 * config->iterations;

    while (current <= limit) {
        std::uint64_t expected = current - 1;
        if (target.compare_exchange_strong(expected, current,
                                           std::memory_order_seq_cst,
                                           std::memory_order_seq_cst)) {
            // Spec 9A: stamp right after the successful store.  The store
            // index (current-start)/2 pairs with the partner's store of the
            // same exchange, so the per-hand-off delay can be reconstructed.
            if (stamps != nullptr) {
                const std::uint64_t stored = (current - config->start) / 2;
                if (stored < stamp_capacity) {
                    stamps[stored] = cl_stamp();
                }
            }
            current += 2;
        } else if (expected == kAbortSentinel) {
            // task-250: the run was aborted while this window was open and the
            // partner is not going to store again.  compare_exchange already
            // loaded the cell, so leaving costs one register compare on the
            // branch that was going to spin anyway; the successful hand-off
            // path is byte for byte what it was.
            break;
        }
    }
}

void owned_worker(ThreadConfig* config) {
    std::atomic<std::uint64_t>& read_target = config->read_target->value;
    std::atomic<std::uint64_t>& target = config->target->value;
    std::uint64_t* const stamps = config->stamps;
    const std::uint64_t stamp_capacity = config->stamp_capacity;
    std::uint64_t current = config->start;
    const std::uint64_t limit = 2 * config->iterations;

    while (current <= limit) {
        const std::uint64_t observed =
            read_target.load(std::memory_order_acquire);
        if (observed == kAbortSentinel) {
            // task-250: same release as the bounce worker; the value was
            // loaded anyway, so the measuring path keeps its single load.
            break;
        }
        if (observed == current - 1) {
            target.store(current, std::memory_order_release);
            if (stamps != nullptr) {
                const std::uint64_t stored = (current - config->start) / 2;
                if (stored < stamp_capacity) {
                    stamps[stored] = cl_stamp();
                }
            }
            current += 2;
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

private:
    struct StartData {
        WorkerFunction function = nullptr;
        ThreadConfig* config = nullptr;
    };

    static void run(StartData* data) {
        ThreadConfig* config = data->config;
        StartGate* gate = config->gate;
        // Capture the inherited QoS/sched_attr first, then raise the thread to
        // interactive QoS and uclamp 1024/1024.  The clamp is what keeps a
        // prime-core worker from being rebalanced to a mid core after its
        // partner starts; plain sched_setaffinity() is rewritten by the vendor
        // scheduler under that load.
        ThreadPerfState perf;
        capture_thread_perf(&perf);
        apply_thread_perf(&perf, config->physical_core, config->high_qos);
        if (config->high_qos) {
            // Tell FASTKit that this prime-core worker is part of a
            // performance-sensitive scene before the pin is attempted; the
            // vendor scheduler otherwise rewrites the prime affinity mask.
            const int hint_tid = static_cast<int>(gettid());
            const int hint_rc = fast_sched_hint(7, 1, 1, &hint_tid, 1);
            OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                         "FASTHINT worker tid=%{public}d rc=%{public}d",
                         hint_tid, hint_rc);
        }
        config->tid.store(static_cast<int>(gettid()), std::memory_order_release);
        PinResult pin;
        int candidate_count = 1;
        if (config->exact_cpu >= 0) {
            // Thread matrix: try every mask that can reach this exact logical
            // CPU.  The landing check remains exact, so a sibling alias is
            // rejected and the next candidate is tried.
            int candidates[16] = {};
            candidate_count =
                mask_candidates_for_thread(config->exact_cpu, candidates, 16);
            if (candidate_count == 0) {
                candidates[candidate_count++] = config->affinity_mask;
            }
            for (int index = 0; index < candidate_count; ++index) {
                pin = pin_current_thread(candidates[index], config->exact_cpu,
                                         config->patient_polls, true);
                if (pin.ok) {
                    config->affinity_mask = candidates[index];
                    break;
                }
            }
        } else if (config->group_pin) {
            // Cross-core thread pair: any hardware thread of the requested
            // physical core is acceptable.  Try the single-CPU masks that
            // reached this core during discovery first, then the whole SMT
            // group.  The vendor scheduler sometimes rewrites the group mask
            // to a mid core under load, while one of the single masks still
            // lands on the requested core.
            int candidates[16] = {};
            int count = 0;
            int core_masks[8] = {};
            const int core_count =
                mask_candidates_for_core(config->physical_core, core_masks, 8);
            for (int index = 0; index < core_count && count < 16; ++index) {
                bool duplicate = false;
                for (int used = 0; used < count; ++used) {
                    if (candidates[used] == core_masks[index]) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate) {
                    candidates[count++] = core_masks[index];
                }
            }
            if (count == 0) {
                candidates[count++] = config->affinity_mask;
            }
            candidate_count = count;
            for (int index = 0; index < count; ++index) {
                const int min_hits =
                    cpu_topology().is_prime_physical(config->physical_core) ? 12 : 18;
                pin = pin_group_verified(candidates[index], config->physical_core, 20,
                                         min_hits);
                if (pin.ok) {
                    config->affinity_mask = candidates[index];
                    OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                 "WORKER group pinned physical=%{public}d mask=%{public}d actual=%{public}d",
                                 config->physical_core, candidates[index],
                                 pin.actual_cpu);
                    break;
                }
            }
            if (!pin.ok) {
                OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                             "WORKER group pin failed physical=%{public}d candidates=%{public}d last_mask=%{public}d actual=%{public}d",
                             config->physical_core, candidate_count,
                             config->affinity_mask, pin.actual_cpu);
            }
        } else {
            int candidates[8] = {};
            candidate_count =
                mask_candidates_for_core(config->physical_core, candidates, 8);
            if (candidate_count == 0) {
                candidates[candidate_count++] = config->affinity_mask;
            }
            for (int index = 0; index < candidate_count; ++index) {
                pin = pin_current_thread(candidates[index], config->physical_core,
                                         config->patient_polls);
                if (pin.ok) {
                    config->affinity_mask = candidates[index];
                    break;
                }
                // Same second chance as the group path: sched_setaffinity()
                // returned 0 and the kernel readback confines us to this
                // physical core, so the pin holds even if the sampler drifted.
                // The landing check is mandatory (P0-B): an accepted pin whose
                // worker actually runs on another physical core measures the
                // wrong core and is retried until the budget is gone.
                if (pin.last_errno == 0 &&
                    affinity_readback_covers_core(config->physical_core) &&
                    pin.actual_cpu >= 0 &&
                    read_physical_core_key(pin.actual_cpu) ==
                        config->physical_core) {
                    g_pin_soft_accepts.fetch_add(1, std::memory_order_relaxed);
                    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                                 "WORKER pin soft-accepted physical=%{public}d mask=%{public}d actual=%{public}d",
                                 config->physical_core, candidates[index],
                                 pin.actual_cpu);
                    config->affinity_mask = candidates[index];
                    pin.ok = true;
                    break;
                }
            }
        }
        config->affinity_ok.store(pin.ok, std::memory_order_release);
        config->landing_cpu = pin.actual_cpu;
        config->pin_attempts = pin.attempts;
        config->pin_errno = pin.last_errno;
        std::memcpy(config->pin_allowed, pin.allowed, sizeof(config->pin_allowed));
        if (!pin.ok) {
            OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                         "WORKER pin failed physical=%{public}d candidates=%{public}d last_mask=%{public}d actual=%{public}d attempts=%{public}d errno=%{public}d allowed=%{public}s",
                         config->physical_core, candidate_count, config->affinity_mask,
                         pin.actual_cpu, pin.attempts, pin.last_errno, pin.allowed);
        }
        {
            char name[16] = {};
            std::snprintf(name, sizeof(name), "cl-%d", config->physical_core);
            pthread_setname_np(pthread_self(), name);
            std::lock_guard<std::mutex> lock(gate->mutex);
            gate->ready.fetch_add(1, std::memory_order_acq_rel);
        }
        gate->cv.notify_all();

        // Diagnostic: record the clock this worker runs at just before and just
        // after the measurement window.  A cluster ramps its clock over tens of
        // milliseconds, so a window that starts before the ramp finishes shows
        // up as a low MHz reading here.
        gate->round_mhz_before[config->slot] = measure_core_mhz();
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
            // The sample starts where the work starts and ends where the work
            // ends, so the main thread's own scheduling delay never enters the
            // measurement.
            // Spec ②: read this core's clock before the window so rounds that
            // ran on a still-ramping cluster can be dropped during aggregation.
            // The read (~7 µs) happens outside the timed window on purpose.
            gate->round_mhz[config->slot] = measure_core_mhz();
            gate->round_start[config->slot] = now_ns();
            data->function(config);
            gate->round_end[config->slot] = now_ns();
            const int landing = probe_current_cpu_threadself();
            gate->round_landing[config->slot] = landing;
            const bool placed =
                config->exact_cpu >= 0
                    ? landing == config->exact_cpu
                    : (landing >= 0 &&
                       read_physical_core_key(landing) == config->physical_core);
            if (!placed) {
                // One line per misplaced round floods the device log buffer and
                // evicts the per-pair summaries, so keep only the first one.
                if (config->placement_ok.exchange(false, std::memory_order_acq_rel)) {
                    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                                 "WORKER misplaced physical=%{public}d exact=%{public}d landing=%{public}d",
                                 config->physical_core, config->exact_cpu, landing);
                }
            }
            {
                std::lock_guard<std::mutex> lock(gate->mutex);
                gate->round_done.fetch_add(1, std::memory_order_acq_rel);
            }
            gate->cv.notify_all();
        }
        gate->round_mhz_after[config->slot] = measure_core_mhz();
    }

    static void* entry(void* parameter) {
        run(static_cast<StartData*>(parameter));
        return nullptr;
    }

    pthread_t thread_{};
    bool started_ = false;
    StartData start_data_{};
};

// ---------------------------------------------------------------------------
// Run state shared with ArkTS
// ---------------------------------------------------------------------------

enum RunState : int {
    kIdle = 0,
    kRunning = 1,
    kFinished = 2,
    kAborted = 3,
    kFailed = 4,
};

// Why a result may not describe an undisturbed hand-off (P0-4).  A run is
// flagged as untrusted when any of these fires; the individual bits are kept
// so the UI can say what happened instead of a bare "untrusted".
constexpr int kQualityNaRatio = 1 << 0;       // too many N/A cells
constexpr int kQualitySingleSided = 1 << 1;   // one direction of a cell lost
constexpr int kQualityClockDip = 1 << 2;      // rounds ran on an unramped clock
constexpr int kQualitySlowCell = 1 << 3;      // one cell far slower than the rest
constexpr int kQualityDiscard = 1 << 4;       // too many rounds rejected
constexpr int kQualityViolation = 1 << 5;     // placement monitor fired
constexpr int kQualityBudget = 1 << 6;        // wall-clock budget truncated the run
constexpr int kQualityThin = 1 << 7;          // pinned but too few usable rounds
constexpr int kQualityRecovery = 1 << 8;      // recovery sweep threw, cell skipped

struct SharedState {
    std::mutex mutex;
    std::vector<float> matrix;
    std::vector<int> cpus;
    int n = 0;
    std::string csv;
    std::string error;
    // "first,second,value;..." for the same-core SMT thread pairs.
    std::string thread_pairs;

    std::atomic<int> state{kIdle};
    std::atomic<bool> abort{false};
    std::atomic<int> done{0};
    std::atomic<int> total{0};
    std::atomic<int> row{-1};
    std::atomic<int> column{-1};
    std::atomic<float> latency{0.0f};
    std::atomic<int> thread_done{0};
    std::atomic<int> thread_total{0};

    // Result-quality telemetry (P0-1/P0-4/P0-5).  These counters are the only
    // record of why a cell is missing or suspicious, so they are exposed to the
    // UI (benchQuality) and quoted in the CSV comment block instead of living
    // only in the device log.
    std::atomic<int> na_cells{0};          // off-diagonal N/A after recovery
    std::atomic<int> single_side_na{0};    // cell with exactly one direction pinned
    std::atomic<int> both_side_na{0};      // cell with neither direction pinned
    std::atomic<int> budget_skips{0};      // cells forfeited to the wall-clock budget
    std::atomic<int> clock_dips{0};        // rounds dropped for an unramped clock
    std::atomic<int> clock_soft_accepts{0};  // rounds admitted by the clock starvation fallback
    std::atomic<int> thin_cells{0};        // pinned but kept < kMinKeptRounds
    // Task-128 tier 2: cells whose value came from the relaxed (degraded)
    // sampling pass because the strict pass kept too few rounds.
    std::atomic<int> relaxed_cells{0};
    // P7-E8: directions that only produced a value through the tier-3
    // very-low fallback (cluster-internal pinning).
    std::atomic<int> very_low_cells{0};
    std::atomic<int> pin_failed_cells{0};  // affinity lost on one/both directions
    std::atomic<int> recovery_failed_cells{0};  // cells the recovery sweep threw on
    // Pin failures split by cause (P0-B2): the mask readback was rejected or
    // rewritten, versus the readback was fine while the real landing sat on
    // another physical core.
    std::atomic<int> pin_landing_mismatch_cells{0};
    std::atomic<int> pin_mask_rejected_cells{0};
    // P8-C: directions whose two workers both pinned but shared one hardware
    // thread of the requested core (reason code pin-landing-conflict).
    std::atomic<int> pin_conflict_cells{0};
    std::atomic<int> discarded_rounds{0};  // rounds rejected by placement/monitor
    std::atomic<int> kept_rounds{0};       // rounds that survived into a minimum
    std::atomic<int> violations{0};        // placement-monitor violations, run total
    std::atomic<int> quality_flags{0};     // bitmask, kQuality* bits
    // Per-CPU clock baseline (P1-9 rework).  One run-wide peak is wrong on a
    // heterogeneous SoC: this device runs 1966 MHz on the prime core, 1572 MHz
    // on the mid cluster and 873 MHz on the little cluster, so a gate at
    // 0.8 * 1966 = 1572.8 puts the whole mid cluster below the threshold
    // (1572 < 1572.8) and the little cluster at 0.44 of it.  That single
    // comparison discarded 121381 of 121395 rounds on the device.
    static constexpr int kClockMaxCpu = 64;
    std::atomic<int> clock_core_peak_mhz[kClockMaxCpu];
    std::atomic<float> clock_peak_mhz{0.0f};
    std::atomic<long long> clock_mhz_sum{0};
    std::atomic<int> clock_mhz_count{0};
    std::atomic<float> clock_kept_mean_mhz{0.0f};
    std::string quality_note;
};

SharedState g_shared;
std::thread g_runner;

// Retry-waste budget (P0-3 rework).  The previous design put a 300 s
// wall-clock deadline over the whole run and forfeited every remaining cell
// when it expired.  That is wrong for a slow but healthy device: a 9-core cold
// start legitimately needs 148-276 s, so a correct measurement was being cut in
// half and the half matrix was still reported as "done".  What needs a bound is
// the *waste*: retry ladders, window waits, recovery sweeps and patient pin
// waits chained into 1549 s on a pathological device.  Only that waste is
// charged here; the worker loops that do the actual measuring never charge it,
// so a clean device may take as long as it needs and never sees a budget N/A.
std::atomic<long long> g_retry_waste_ns{0};
std::atomic<int> g_retry_waste_limit_ms{90000};

// Whole-run wall-clock backstop (P1-5).  The retry-waste budget bounds waste,
// not duration: on a pathological device chained retry ladders, window waits
// and recovery sweeps still have no upper bound.  The old fixed 300 s deadline
// was removed because a healthy 9-core cold start legitimately needs 148-276 s,
// so this backstop sits far above a healthy run and exists only to end a run
// that would otherwise never finish.
constexpr long long kWallClockBackstopMs = 600000;

long long steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

long long retry_waste_ms() {
    return g_retry_waste_ns.load(std::memory_order_relaxed) / 1000000;
}

bool retry_waste_exceeded() {
    const int limit = g_retry_waste_limit_ms.load(std::memory_order_relaxed);
    return limit > 0 && retry_waste_ms() >= limit;
}

// True once this run has been going for kWallClockBackstopMs.  Reported as a
// graceful end of the current pass (unmeasured cells stay N/A), never as a
// failure or a forfeit.
bool wall_clock_backstop_hit(long long run_started_ns) {
    return steady_now_ns() - run_started_ns >= kWallClockBackstopMs * 1000000LL;
}

// Historical name kept: a call site that used to ask "is the whole run out of
// time?" now asks "has the run entered its cheap retry phase?".  Crossing the
// waste threshold no longer forfeits a cell - it only shortens the retry and
// window allowances of the directions that are still ahead (see
// DirectionAllowance below).  The previous build turned the crossing itself
// into "every remaining cell fails immediately", which is where
// "预算跳过 72 格" came from.
std::atomic<bool> g_frugal_mode{false};

bool budget_exhausted() {
    if (g_frugal_mode.load(std::memory_order_relaxed)) {
        return true;
    }
    if (!retry_waste_exceeded()) {
        return false;
    }
    g_frugal_mode.store(true, std::memory_order_relaxed);
    return true;
}

// Per-direction retry allowance.  A direction is bounded on its own numbers and
// never by the state of another pair: 24 ladder attempts and 2.5 s of retry
// waste normally, 8 attempts and 700 ms once the run is frugal.  The window
// wait has a larger cap (12 s / 900 ms) because waiting for a scheduler window
// is legitimate work rather than a ladder spin, and it is capped per direction
// too, so one closed window cannot cost the next cell its turn.
constexpr int kDirectionRetryAttempts = 24;
constexpr long long kDirectionWasteCapMs = 2500;
constexpr int kDirectionRetryAttemptsFrugal = 8;
constexpr long long kDirectionWasteCapMsFrugal = 700;
constexpr long long kDirectionWindowCapMs = 12000;
constexpr long long kDirectionWindowCapMsFrugal = 900;

struct DirectionAllowance {
    int attempts = kDirectionRetryAttempts;
    long long waste_cap_ms = kDirectionWasteCapMs;
    long long window_cap_ms = kDirectionWindowCapMs;
    long long started_ms = 0;
    bool frugal = false;
    int attempts_used = 0;

    DirectionAllowance()
        : started_ms(retry_waste_ms()), frugal(budget_exhausted()) {
        if (frugal) {
            attempts = kDirectionRetryAttemptsFrugal;
            waste_cap_ms = kDirectionWasteCapMsFrugal;
            window_cap_ms = kDirectionWindowCapMsFrugal;
        }
    }
    long long spent_ms() const { return retry_waste_ms() - started_ms; }
    bool allows_retry() const {
        return attempts_used < attempts && spent_ms() < waste_cap_ms;
    }
    long long wait_left_ms() const {
        const long long left = window_cap_ms - spent_ms();
        return left > 0 ? left : 0;
    }
};

// Charges the wall time of one retry/wait/sweep scope to the retry-waste
// budget.  The measured worker loops are never inside one of these: a ladder
// iteration (sleep + failed attempt) is waste, a measurement is not.
struct RetryWasteTimer {
    long long started_ns = 0;
    RetryWasteTimer() : started_ns(steady_now_ns()) {}
    ~RetryWasteTimer() {
        g_retry_waste_ns.fetch_add(steady_now_ns() - started_ns,
                                   std::memory_order_relaxed);
    }
    RetryWasteTimer(const RetryWasteTimer&) = delete;
    RetryWasteTimer& operator=(const RetryWasteTimer&) = delete;
};

// ---------------------------------------------------------------------------
// Diagnostics snapshot (schema cl-diag-3)
// ---------------------------------------------------------------------------
// diagEnable(true) turns the per-cell collection on; the device / CPU /
// thermal snapshot and the run summary are produced either way, so a report is
// meaningful even when no test has ever been run in this process.
// Task-128 (clock observability): per-direction clock statistics the diag
// report exposes.  slot_* MHz is the distribution of the rounds this call
// kept, ref_peak_mhz is the reference the ramp gate compared against (the
// pre-round single-thread baseline, or the per-CPU peak when the gate is off),
// drops_strict counts rounds the gate refused, drops_relaxed counts rounds
// that fell below the band but were admitted (record-only mode), and
// soft_accepts counts starving rounds admitted on purpose.
struct ClockStats {
    float slot_min_mhz = 0.0f;
    float slot_med_mhz = 0.0f;
    float slot_max_mhz = 0.0f;
    float ref_peak_mhz = 0.0f;
    int drops_strict = 0;
    int drops_relaxed = 0;
    int soft_accepts = 0;
};

// kClockGateMode = 0 records clock only; 1 enables the early ramp gate that
// judged the first kClockRampRounds rounds of a pair against
// kClockRampBand * the pre-round single-thread baseline.
constexpr int kClockGateMode = 0;
constexpr int kClockRampRounds = 3;
constexpr float kClockRampBand = 0.85f;
constexpr float kClockBandRecord = 0.90f;

struct DiagDir {
    bool valid = false;
    bool reverse = false;
    float ns = std::numeric_limits<float>::quiet_NaN();
    std::string na_reason;
    long long wall_ms = 0;
    int kept_rounds = 0;
    int discarded_rounds = 0;
    long long iterations_used = 0;
    float quantum_ns = 0.0f;
    int levels = 0;
    int pin_attempts = 0;
    int pin_failures = 0;
    // P10-B: errno of the direction's pin attempts; valid=false means the
    // direction never reached sched_setaffinity (exported as JSON null).
    int pin_errno = -1;
    bool pin_errno_valid = false;
    int landed_a = -1;
    int landed_b = -1;
    unsigned mhz_before = 0;
    unsigned mhz_during = 0;
    unsigned mhz_after = 0;
    long long retry_waste_ms = 0;
    int coarse_steps = 0;
    // P7-E8: "high" | "low" | "very-low"; empty = unknown.
    std::string confidence;
    // P8-D: requested mask / kernel readback / expected physical core, plus
    // how the direction spent its wall clock (window wait and run_pair calls).
    int req_mask_a = -1;
    int req_mask_b = -1;
    std::string allowed_a;
    std::string allowed_b;
    int target_core_a = -1;
    int target_core_b = -1;
    long long window_wait_ms = 0;
    int pair_calls = 0;
    int landings_collided = 0;
    ClockStats clock;
};

struct DiagCell {
    int row = 0;
    int column = 0;
    int cpu_a = -1;
    int cpu_b = -1;
    bool same_physical = false;
    bool prime_pair = false;
    bool cross_cluster = false;
    float final_ns = std::numeric_limits<float>::quiet_NaN();
    std::string na_reason;
    DiagDir dirs[2];
    // P8-A: per-pass bookkeeping.  The direction records above keep the best
    // accepted pass; counters of every pass (accepted or not) are summed here so
    // nothing measured during a retry is lost from the evidence.
    int accepted_passes = 0;
    int failed_passes = 0;
    int pin_attempts_total = 0;
    int pin_failures_total = 0;
    int landings_collided = 0;
};

struct DiagTimelineEntry {
    long long t_ms = 0;
    std::string event;
    std::string detail;
};

std::atomic<bool> g_diag_enabled{false};
std::mutex g_diag_mutex;
std::vector<DiagCell> g_diag_cells;                 // guarded by g_diag_mutex
std::vector<DiagTimelineEntry> g_diag_timeline;     // guarded by g_diag_mutex
std::string g_diag_mode;                            // guarded by g_diag_mutex
int g_diag_n = 0;
long long g_diag_iterations = 0;
long long g_diag_runs = 0;
long long g_diag_started_ms = 0;
long long g_diag_ended_ms = 0;
bool g_diag_aborted = false;
bool g_diag_ran = false;

// P9-A: build identity reported by ArkTS before it exports a report.  Until
// benchDiagSetAppInfo() is called, app.version and app.versionCode are null
// instead of the old hard-coded "1.0".  Guarded by g_diag_mutex.
bool g_diag_app_version_set = false;
std::string g_diag_app_version;
bool g_diag_app_version_code_set = false;
long long g_diag_app_version_code = 0;

// P9-B: per-stage wall clock of the last run, in ms.  Written by the runner
// and read by diagReport(); setup/pinWait/measure/recovery/slowPlateau/
// cooldown are disjoint slices of the run window, and otherMs is the remainder
// (elapsedMs - the six named stages, clamped at 0).
std::atomic<long long> g_diag_stage_setup_ms{0};
std::atomic<long long> g_diag_stage_pin_wait_ms{0};
std::atomic<long long> g_diag_stage_measure_ms{0};
std::atomic<long long> g_diag_stage_recovery_ms{0};
std::atomic<long long> g_diag_stage_slow_plateau_ms{0};
std::atomic<long long> g_diag_stage_cooldown_ms{0};
std::atomic<long long> g_diag_stage_other_ms{0};

// P9-D: real process-level clock peak of the last run.  The per-core monitors
// are cleared at run entry and only their max is meaningful after run end, so
// it is snapshotted there instead of being recomputed (and lost) later.
std::atomic<long long> g_diag_clock_peak_mhz{0};

// P9-C: which source the quality counters came from (1 = diag cells,
// 2 = matrix triangles); guarded by g_diag_mutex.
int g_diag_na_source = 0;

void diag_timeline(const char* event, const std::string& detail) {
    if (!g_diag_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_diag_mutex);
    DiagTimelineEntry entry;
    entry.t_ms = steady_now_ns() / 1000000;
    entry.event = event;
    entry.detail = detail;
    g_diag_timeline.push_back(entry);
    if (g_diag_timeline.size() > 500) {
        g_diag_timeline.erase(g_diag_timeline.begin());
    }
}

// task-270: quantise every FINAL latency value to a multiple of 0.25 ns, the
// same rule the reference implementation used (its CSV only ever holds 50 /
// 50.25 / 50.5 / 50.75).  This is the only place the quantisation is defined.
//
// It applies to final values only: matrix cells, the live "latest value" the
// running status line shows, the CSV export and the matrix section of the diag
// report.  Raw evidence (samples, repeatability, dirs[].ns) never goes through
// here and keeps its original fraction.  v >= 0 is quantised; NaN and the
// engine's negative placeholder are returned untouched so N/A cannot turn into
// a number.
static inline float cl_quant_ns(float value) {
    if (!std::isfinite(value) || value < 0.0f) {
        return value;
    }
    return std::floor(value * 4.0f + 0.5f) / 4.0f;
}

// task-270: export format.  A quantised value may only appear as 50 / 50.25 /
// 50.5 / 50.75: print two decimals, then drop trailing zeros and the trailing
// dot (50.00 -> 50, 50.50 -> 50.5, 50.25 / 50.75 unchanged).  CSV cells and the
// diag report's final values share this one formatter.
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

// P8-B: the cell-level value of a pair is null only when BOTH direction
// records are null.  When exactly one direction was accepted its own number is
// reported (it is never invented); when both exist the old mean is kept.
// task-270: this IS a cell's final value, so it is quantised here once and
// every caller (live poll value, diag cell finalNs) receives a 0.25 multiple.
float diag_pair_value(float first, float second) {
    const bool first_ok = !std::isnan(first);
    const bool second_ok = !std::isnan(second);
    if (first_ok && second_ok) {
        return cl_quant_ns((first + second) / 2.0f);
    }
    if (first_ok) {
        return cl_quant_ns(first);
    }
    if (second_ok) {
        return cl_quant_ns(second);
    }
    return std::numeric_limits<float>::quiet_NaN();
}

// P9-C: quality counters derived from the same diag cells the report exports,
// so naCells/singleSideNa/bothSideNa cannot disagree with cells[].dirs[].
// naCells counts cells whose final value is null; single/both count cells by
// how many of their two directions are N/A; na_dirs is the direction total
// behind the note wording "N/A 格 N 个（方向 M 个：单边 X、双边 Y）".
// Returns false when no diag cells exist (diagnostics off), so the caller can
// fall back to the old matrix-triangle count.
bool diag_quality_counts(int expected_cells, int* na_cells,
                         int* single_side_na, int* both_side_na,
                         int* na_dirs) {
    if (!g_diag_enabled.load(std::memory_order_relaxed)) {
        return false;
    }
    std::vector<DiagCell> cells;
    {
        std::lock_guard<std::mutex> lock(g_diag_mutex);
        cells = g_diag_cells;
    }
    if (cells.empty()) {
        return false;
    }
    // A backstop-truncated run has fewer cell records than pairs; the matrix
    // still knows every unmeasured cell, so fall back to it rather than
    // undercounting N/A.
    if (expected_cells > 0 &&
        cells.size() != static_cast<std::size_t>(expected_cells)) {
        return false;
    }
    *na_cells = 0;
    *single_side_na = 0;
    *both_side_na = 0;
    *na_dirs = 0;
    for (const DiagCell& cell : cells) {
        const bool first_na = !cell.dirs[0].na_reason.empty() ||
                              std::isnan(cell.dirs[0].ns);
        const bool second_na = !cell.dirs[1].na_reason.empty() ||
                               std::isnan(cell.dirs[1].ns);
        if (std::isnan(cell.final_ns)) {
            ++*na_cells;
        }
        if (first_na && second_na) {
            ++*both_side_na;
            *na_dirs += 2;
        } else if (first_na || second_na) {
            ++*single_side_na;
            ++*na_dirs;
        }
    }
    return true;
}

// Upsert one cell; called once per completed pair from the matrix thread, so
// the vector stays in row/column order and the report needs no sort.
//
// P8-A: a later pass that FAILED may not erase the record of a pass that was
// accepted.  Each direction keeps the full field set of its best accepted pass
// (the faster of two), and a failed pass only adds counters.  This is what used
// to turn a cell with a measured value into "matrix has a value, both directions
// null": the retry pass replaced the whole cell.
void diag_store_cell(const DiagCell& cell) {
    if (!g_diag_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_diag_mutex);
    for (DiagCell& existing : g_diag_cells) {
        if (existing.row != cell.row || existing.column != cell.column) {
            continue;
        }
        for (int index = 0; index < 2; ++index) {
            const DiagDir& fresh = cell.dirs[index];
            DiagDir& keep = existing.dirs[index];
            const bool fresh_ok = !std::isnan(fresh.ns);
            const bool keep_ok = !std::isnan(keep.ns);
            // P10-C: counters have exactly one owner - the direction record.
            // Every pass (accepted or not) adds its pin attempts / failures /
            // collisions to the direction it belongs to; the cell-level
            // pinAttemptsTotal is then just dirs[0]+dirs[1] at export.
            const int attempts = keep.pin_attempts + fresh.pin_attempts;
            const int failures = keep.pin_failures + fresh.pin_failures;
            const int collided =
                keep.landings_collided + fresh.landings_collided;
            if (fresh_ok && (!keep_ok || fresh.ns <= keep.ns)) {
                keep = fresh;
            } else if (!fresh_ok && std::isnan(keep.ns) && keep.na_reason.empty()) {
                // Still open: keep the newest reason for the honest N/A below.
                keep.na_reason = fresh.na_reason;
            }
            keep.pin_attempts = attempts;
            keep.pin_failures = failures;
            keep.landings_collided = collided;
        }
        existing.accepted_passes += cell.accepted_passes;
        existing.failed_passes += cell.failed_passes;
        existing.pin_attempts_total += cell.pin_attempts_total;
        existing.pin_failures_total += cell.pin_failures_total;
        existing.landings_collided += cell.landings_collided;
        existing.final_ns =
            diag_pair_value(existing.dirs[0].ns, existing.dirs[1].ns);
        if (!std::isnan(existing.final_ns)) {
            existing.na_reason.clear();
        } else if (existing.na_reason.empty()) {
            for (const DiagDir& dir : existing.dirs) {
                if (!dir.na_reason.empty()) {
                    existing.na_reason = dir.na_reason;
                    break;
                }
            }
        }
        return;
    }
    g_diag_cells.push_back(cell);
}

// The recovery sweep fills a cell after the main pass, so it updates the
// recorded final value / reason instead of storing a second entry.
void diag_update_final(int row, int column, bool reverse, float ns,
                       const char* na_reason) {
    if (!g_diag_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_diag_mutex);
    for (DiagCell& cell : g_diag_cells) {
        if (cell.row != row || cell.column != column) {
            continue;
        }
        DiagDir& dir = cell.dirs[reverse ? 1 : 0];
        dir.valid = true;
        dir.reverse = reverse;
        // P8-A: never overwrite an already-good direction number with NaN, and
        // never overwrite a faster accepted value with a slower one.
        if (!std::isnan(ns)) {
            if (std::isnan(dir.ns) || ns < dir.ns) {
                dir.ns = ns;
                dir.na_reason.clear();
            }
        } else if (std::isnan(dir.ns)) {
            dir.na_reason = na_reason != nullptr ? na_reason : "pin-failed";
        }
        // Cell-level value: null only when both directions are null (P8-B).
        cell.final_ns = diag_pair_value(cell.dirs[0].ns, cell.dirs[1].ns);
        if (!std::isnan(cell.final_ns)) {
            cell.na_reason.clear();
        } else if (cell.na_reason.empty() && na_reason != nullptr) {
            cell.na_reason = na_reason;
        }
        return;
    }
}

// The finished matrix and the diag cells are two views of one run.  After the
// recovery sweep the matrix is the only authoritative record, so every diag
// cell is re-read from it: a cell that was filled late kept finalNs=null in
// the report while the CSV/matrix reported a number (P1-C: 2 cells differed,
// e.g. matrix[1][6]=114.584 ns with cells.finalNs=null).
void diag_sync_from_matrix(const std::vector<float>& matrix, int n) {
    if (!g_diag_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_diag_mutex);
    for (DiagCell& cell : g_diag_cells) {
        if (cell.row < 0 || cell.column < 0 || cell.row >= n ||
            cell.column >= n) {
            continue;
        }
        // P8-B: the matrix carries one value per direction, so it can only
        // complete a direction that has no record yet (a recovery pass).  It is
        // never used to invent the other direction or to overwrite the accepted
        // value of an earlier pass.
        const float upper =
            matrix[static_cast<std::size_t>(cell.row) * n + cell.column];
        const float lower =
            matrix[static_cast<std::size_t>(cell.column) * n + cell.row];
        if (upper >= 0.0f && std::isnan(cell.dirs[0].ns)) {
            cell.dirs[0].valid = true;
            cell.dirs[0].ns = upper;
            cell.dirs[0].na_reason.clear();
        }
        if (lower >= 0.0f && std::isnan(cell.dirs[1].ns)) {
            cell.dirs[1].valid = true;
            cell.dirs[1].ns = lower;
            cell.dirs[1].na_reason.clear();
        }
        cell.final_ns = diag_pair_value(cell.dirs[0].ns, cell.dirs[1].ns);
        if (!std::isnan(cell.final_ns)) {
            cell.na_reason.clear();
            continue;
        }
        // No value: report null, and keep the real per-direction reason instead
        // of the old hard-coded "pin-failed".
        if (!cell.na_reason.empty()) {
            continue;
        }
        for (const DiagDir& dir : cell.dirs) {
            if (!dir.na_reason.empty()) {
                cell.na_reason = dir.na_reason;
                break;
            }
        }
    }
}

bool abort_requested() {
    return g_shared.abort.load(std::memory_order_acquire);
}

void abort_pair(StartGate& gate, int rounds) {
    gate.abort.store(true, std::memory_order_release);
    gate.round_go.store(rounds, std::memory_order_release);
    // A worker that is inside a bounce window keeps re-reading the hand-off
    // cell until its partner stores the next value.  Once the round loop is
    // told to stop that partner may already have left the round for good, so
    // the remaining worker has nothing left to wait for: parking the sentinel
    // in both cells is what releases it.  The spin loop only pays one compare
    // of the value compare_exchange already loaded, and only on the branch
    // that used to spin (task-250).
    for (int index = 0; index < 2; ++index) {
        std::atomic<std::uint64_t>* cell = gate.abort_cell[index];
        if (cell != nullptr) {
            cell->store(kAbortSentinel, std::memory_order_release);
        }
    }
}

constexpr std::chrono::milliseconds kWaitSlice(20);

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

struct PairOutcome {
    float latency_ns = std::numeric_limits<float>::quiet_NaN();
    // Spread of the samples inside this call.  A call that sat in one clock /
    // scheduler state for its whole window has median == minimum; one that
    // saw both states has a median well above the minimum.
    float median_ns = std::numeric_limits<float>::quiet_NaN();
    // Plain minimum of the same samples: the value the estimator above rejected
    // when the round fell below the floor, kept so a log shows both.
    float sample_min_ns = std::numeric_limits<float>::quiet_NaN();
    bool affinity_ok = false;
    // Pin-failure classification (P0-B2).  The mask readback only proves which
    // CPUs are *allowed*; a run whose real landing is outside the target
    // physical core is not retryable (the same mask cannot change where the
    // kernel puts the thread), so it is reported with its own reason code
    // instead of being hammered by the retry ladder.
    bool pin_landing_mismatch = false;
    bool pin_mask_rejected = false;
    // P8-C: both workers pinned, yet the two threads did not end up on two
    // different hardware threads of the requested physical core.  Reported with
    // its own code so it is never confused with a refused mask.
    bool landing_conflict = false;
    bool aborted = true;
    // Task-128 clock telemetry for this call (min/median/max MHz, the ramp
    // gate's drops and the starvation soft accepts); copied into diag JSON.
    ClockStats clock;

    // Result telemetry (P1-10 / quality).  kept is how many rounds survived
    // into the minimum, levels is how many distinct values they produced and
    // quantum_ns is the smallest gap between those values - i.e. the
    // resolution the timer actually gave this call.  A fine clock spreads the
    // rounds over many levels; a coarse one collapses them onto a lattice,
    // which is what the adaptive doubling below reacts to.
    std::size_t kept = 0;
    int levels = 0;
    float quantum_ns = 0.0f;
    // Both pins landed, regardless of how many rounds survived.  Kept apart
    // from affinity_ok (which also needs kMinKeptRounds usable rounds) so the
    // two failure modes can be counted separately.
    bool pin_ok = false;
    // Pinned but fewer than kMinKeptRounds usable rounds: the call reports a
    // number, but not one a minimum can stand on.
    bool thin = false;

    // Diagnostics (cl-diag-3): the per-direction numbers the quality string
    // never exposed.  Collected unconditionally (they are a handful of ints on
    // an object that already exists) and copied into the diag report only when
    // diagEnable(true) is active.
    long long wall_ms = 0;
    long long iterations_used = 0;
    int pin_attempts = 0;
    int pin_failures = 0;
    // P10-B: last pin errno; valid=false -> null in the report.
    int pin_errno = -1;
    bool pin_errno_valid = false;
    int landed_a = -1;
    int landed_b = -1;
    unsigned mhz_before = 0;
    unsigned mhz_during = 0;
    unsigned mhz_after = 0;
    long long retry_waste_ms = 0;
    int coarse_steps = 0;
    int discarded_rounds = 0;
    std::string na_reason;
    // P7-E8: sampling confidence of the accepted window
    // (0=none/high, 1=low/tier2-relaxed, 2=very-low/tier3).
    int confidence = 0;
    // P8-D: self-evident pin evidence for the diag report - the affinity code
    // that was requested, the mask the kernel read back, the physical core the
    // worker was expected on, how long the window wait took and how many
    // run_pair() calls the direction really made.
    int req_mask_a = -1;
    int req_mask_b = -1;
    std::string allowed_a;
    std::string allowed_b;
    int target_core_a = -1;
    int target_core_b = -1;
    long long window_wait_ms = 0;
    int pair_calls = 0;
    int landings_collided = 0;
};

// P7-E8: name the sampling confidence for the diag JSON.  0 means the window
// was accepted at the default strictness and is reported as "high"; 1 is the
// tier-2 relaxed window ("low"); 2 is the P7 tier-3 window ("very-low").
inline const char* diag_confidence_name(int confidence) {
    switch (confidence) {
    case 1:
        return "low";
    case 2:
        return "very-low";
    case 0:
        return "high";
    default:
        return nullptr;
    }
}

// A same-core SMT sibling pair.  It is not part of the physical-core matrix;
// it is the "thread-to-thread" part of the Windows matrix that can still be
// measured when the vendor scheduler refuses to bind the secondary thread on
// its own.
struct ThreadPairResult {
    int first = 0;
    int second = 0;
    float latency_ns = std::numeric_limits<float>::quiet_NaN();
};

// SMT pairs of the last run (guarded by g_diag_mutex).
std::vector<ThreadPairResult> g_diag_thread_pairs;

// Diagnostics: copy one direction's evidence into the report shape.  NaN is
// kept as NaN here and turned into JSON null by the report writer.
DiagDir diag_dir_from(const PairOutcome& outcome, bool reverse) {
    DiagDir dir;
    dir.valid = true;
    dir.reverse = reverse;
    dir.ns = outcome.affinity_ok ? outcome.latency_ns
                                 : std::numeric_limits<float>::quiet_NaN();
    if (std::isnan(dir.ns)) {
        dir.na_reason =
            outcome.na_reason.empty() ? "pin-failed" : outcome.na_reason;
    }
    dir.wall_ms = outcome.wall_ms;
    dir.kept_rounds = static_cast<int>(outcome.kept);
    dir.discarded_rounds = outcome.discarded_rounds;
    dir.iterations_used = outcome.iterations_used;
    dir.quantum_ns = outcome.quantum_ns;
    dir.levels = outcome.levels;
    dir.pin_attempts = outcome.pin_attempts;
    dir.pin_failures = outcome.pin_failures;
    dir.pin_errno = outcome.pin_errno;
    dir.pin_errno_valid = outcome.pin_errno_valid;
    dir.landed_a = outcome.landed_a;
    dir.landed_b = outcome.landed_b;
    dir.mhz_before = outcome.mhz_before;
    dir.mhz_during = outcome.mhz_during;
    dir.mhz_after = outcome.mhz_after;
    dir.confidence = diag_confidence_name(outcome.confidence);
    dir.retry_waste_ms = outcome.retry_waste_ms;
    dir.coarse_steps = outcome.coarse_steps;
    // P8-D: pin evidence the old report never carried.
    dir.req_mask_a = outcome.req_mask_a;
    dir.req_mask_b = outcome.req_mask_b;
    dir.allowed_a = outcome.allowed_a;
    dir.allowed_b = outcome.allowed_b;
    dir.target_core_a = outcome.target_core_a;
    dir.target_core_b = outcome.target_core_b;
    dir.window_wait_ms = outcome.window_wait_ms;
    dir.pair_calls = outcome.pair_calls;
    dir.landings_collided = outcome.landings_collided;
    return dir;
}

// Sampling budget.  The window is stamped by the workers at both edges, so its
// only error term is the loop entry/exit code, but the *clock* of both cores is
// part of the measurement: a hand-off is answered by the responding core, so a
// core running at half speed reports twice the latency.  A phone cluster ramps
// its clock over tens of milliseconds, which is why a 20k-exchange window (a
// few ms) used to land at whatever frequency happened to be active and made the
// same cell swing by 50%.  Each window is now ~20 ms, the first round of every
// pair is a discarded warm-up, and kSamplesPerDirection measured rounds are
// reduced with a minimum, so a disturbed round costs one round and never the
// result.
// A round is one measured window.  The total exchange count per direction is
// kept constant (rounds * iterations), but the window is cut finer: the
// minimum is taken over many more independent windows, so one window that
// happened to straddle a clock or scheduler state costs a smaller fraction of
// the samples instead of setting the whole cell.
// Task-128 tier 2 (degrade estimate): rounds of the relaxed sampling pass.
// 200 windows keep the same minimum-of-windows estimator as the strict pass,
// so a degraded cell still reports an undisturbed hand-off instead of a mean.
constexpr int kRelaxedRounds = 200;
// P7 tier 3: window budget for the very-low-confidence fallback.
constexpr int kVeryLowRounds = 120;
constexpr std::uint64_t kCrossIterations = 500;
constexpr std::uint64_t kSiblingIterations = 500;
constexpr std::uint64_t kPrimeIterations = 500;
// Exchange cost is ~100 ns, so 800 windows of 500 exchanges still add up to
// only ~80 ms per direction - the run time is dominated by thread creation and
// the pin retries, not by this.  More independent windows therefore cost almost
// nothing and make the minimum far less of a lottery.
constexpr std::uint64_t kSamplesPerDirection = 800;
// A call that only kept a handful of rounds has no usable minimum: a single
// surviving round is whatever that one window happened to measure, and one
// such call produced a 1.6 us cell among 25 ns siblings.  Below this many kept
// rounds the call counts as failed and is retried instead of reported.
constexpr std::size_t kMinKeptRounds = 64;
// A prime-core hand-off has two discrete speeds on this SoC: a fast plateau at
// ~85-120 ns and a ~1.5x slower one at ~146-175 ns.  Both appear inside one
// window - the prime core changes clock state within the ~80 ms a call takes -
// so a call usually contains at least one fast round and its minimum is fast.
// Sometimes it does not: the whole window sits in the slow state, the minimum
// is slow too, and more rounds inside that window cannot help.  Only a fresh
// window can.  A prime value above this threshold therefore means "no fast
// round was found yet" and the pair is re-measured, keeping the smaller value.
constexpr float kSlowPlateauNs = 135.0f;
// The 135 ns number above is calibrated for Kirin 9000S.  A device with slower
// memory or a different clock plan can sit above it all the time, which would
// trigger 16 useless extra windows for every prime pair.  Scale the threshold
// from the measured same-core SMT latency instead: the slow prime state is
// roughly five times a sibling hand-off on every SoC seen so far.  The fixed
// value remains the fallback until the first sibling pair has been measured.
// Completed cross-cluster cells, used as the machine's own reference for the
// slow-prime threshold (P1-6).  The 135 ns constant was calibrated on Kirin
// 9000S; on a slower or differently clocked SoC (9030 Pro sat above it for the
// whole run) every prime pair then paid up to 16 extra windows for a plateau it
// never left.  Three times the median of the cells this run already completed
// is the device-relative equivalent; the old constants remain the fallback
// until at least three cross-cluster cells exist.
// Forward declaration: the estimator is defined with the other order
// statistics far below, but the slow-prime threshold needs it here.
float median_of(const std::vector<float>& values);

std::mutex g_cross_cells_mutex;
std::vector<float> g_cross_cells_ns;

void record_cross_cell(float ns) {
    if (std::isnan(ns) || ns <= 0.0f) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_cross_cells_mutex);
    if (g_cross_cells_ns.size() < 4096) {
        g_cross_cells_ns.push_back(ns);
    }
}

float cross_cells_median() {
    std::lock_guard<std::mutex> lock(g_cross_cells_mutex);
    if (g_cross_cells_ns.size() < 3) {
        return 0.0f;
    }
    return median_of(g_cross_cells_ns);
}

std::atomic<float> g_sibling_latency_ns{0.0f};
// A cross-cluster hand-off is the natural reference: the slow prime plateau is
// a fraction of the device's own cross-cluster latency, not a fixed number of
// nanoseconds.  The old fallback (max(80 ns, 5x sibling)) sat far above the
// plateau on a 9030 Pro, so every prime window looked "slow", the plateau loop
// kept paying for fresh windows and one run took 276 s.  3x the completed
// cross-cluster median, floored at 30 ns, is the same rule at both ends: a
// device whose hand-offs are genuinely slow still gets a usable threshold, and
// no device gets a threshold so high that the loop fires on every window.
float slow_plateau_threshold() {
    const float cross_median = cross_cells_median();
    if (cross_median > 0.0f) {
        return std::max(30.0f, cross_median * 3.0f);
    }
    const float sibling = g_sibling_latency_ns.load(std::memory_order_relaxed);
    return sibling > 0.0f ? std::max(30.0f, sibling * 3.0f) : kSlowPlateauNs;
}

// A completed cross-cluster cell is the device-relative reference the slow
// prime plateau is judged against, so "cross cluster" has to be read from the
// same topology table the rest of the runner uses rather than from a CPU
// number.  A device that exposes no cluster id (every cluster_of is negative,
// or every CPU shares one) still has a prime tier, and a pair that touches the
// prime tier while the other side does not is the next best reference.
bool cross_cluster_pair(int cpu_a, int cpu_b) {
    const CpuTopology& topo = cpu_topology();
    if (cpu_a < 0 || cpu_b < 0 || cpu_a >= topo.cpu_count ||
        cpu_b >= topo.cpu_count) {
        return false;
    }
    // Two SMT threads of one physical core are a same-core hand-off, never a
    // cross-cluster reference.
    if (topo.physical[cpu_a] == topo.physical[cpu_b]) {
        return false;
    }
    const int cluster_a = topo.cluster_of[cpu_a];
    const int cluster_b = topo.cluster_of[cpu_b];
    if (cluster_a >= 0 && cluster_b >= 0) {
        return cluster_a != cluster_b;
    }
    const bool prime_a = topo.is_prime_physical(topo.physical[cpu_a]);
    const bool prime_b = topo.is_prime_physical(topo.physical[cpu_b]);
    return prime_a != prime_b;
}
// Fresh windows allowed for a prime pair before its value is accepted as is.
// Each one costs a pin plus ~80 ms of measurement, and only pairs that are
// actually stuck pay it.
constexpr int kPrimeExtraWindows = 16;
// Pause between those windows.  Re-measuring immediately only re-enters the
// same state, so the wait has to be long enough for the core to ramp.
constexpr int kSlowPlateauWaitMs = 0;

// P1-10: a clock too coarse for the round puts every sample on a lattice, and
// the minimum then reports a lattice point instead of the hand-off.  The
// window value is (ticks) / (2 * iterations), so doubling the exchange count
// halves that step and costs exchange time only - no extra pin and no extra
// window.  kCoarseQuantumOfLatency is the step, relative to the cell's own
// latency, above which the result counts as quantised; on a fine clock the
// adaptive loop below therefore never starts.
constexpr std::uint64_t kAdaptiveMaxIterations = 4000;
constexpr int kAdaptiveMaxSteps = 3;
constexpr float kCoarseQuantumOfLatency = 0.01f;

// A quantised result repeats a handful of values hundreds of times, while a
// cell that is genuinely bimodal (fast and slow clock plateau) still spreads
// over many levels.  The level count keeps the adaptive path off for those.
bool coarse_clock_result(const PairOutcome& result) {
    if (result.kept < kMinKeptRounds || result.levels <= 0 ||
        !(result.quantum_ns > 0.0f)) {
        return false;
    }
    if (result.levels > static_cast<int>(result.kept / 4)) {
        return false;
    }
    return result.quantum_ns > kCoarseQuantumOfLatency * result.latency_ns;
}
// Per-round logging floods the device log buffer and evicts the per-pair
// summary lines, so it stays off unless a specific run is being investigated.
constexpr bool kLogRounds = false;

// Latency estimate for one direction.
//
// Every disturbance on this platform - a preemption, a migration, a frequency
// dip - can only *lengthen* the measured window: the workers do the same
// number of exchanges no matter what, so noise is strictly additive.  The
// median is therefore biased upward whenever more than half the rounds are
// disturbed, which is exactly what the matrix showed (the same pair swinging
// between 130 ns and 500 ns across runs).  The minimum of several short,
// individually validated rounds is the standard estimator for additive noise:
// one clean round is enough to recover the true latency, and a round that
// happens to be clean is clean for the whole window, so the number does not
// drift with the noise level.  The original Windows tool used the same rule
// (minimum over ten rounds).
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
    std::size_t index = static_cast<std::size_t>(quantile * copy.size());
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

PairOutcome run_pair(int processor1, int processor2, int mask1, int mask2,
                     std::uint64_t iterations, std::uint64_t runs,
                     bool owned_mode, int exact1 = -1, int exact2 = -1,
                     bool high_qos = false, bool patient = false,
                     bool group_pin = false, bool reverse_start = false,
                     int desired1 = -1, int desired2 = -1,
                     bool force_pair_qos = false,
                     bool relaxed_landing = false) {
    AtomicCell target1(owned_mode ? 1u : 0u);
    AtomicCell target2(0);
    const auto pair_start = std::chrono::steady_clock::now();
    g_pair_calls.fetch_add(1, std::memory_order_relaxed);

    StartGate gate;

    // An exact sibling pin is either accepted within the first few polls or
    // rewritten by the vendor scheduler; waiting the full patient window just
    // burns 0.8 s per candidate before falling back to the group mask.
    const bool exact_siblings =
        exact1 >= 0 && exact2 >= 0 && processor1 == processor2;
    const int pin_patient_polls = exact_siblings ? 8 : (patient ? 160 : 80);

    ThreadConfig config1;
    config1.start = owned_mode ? 3 : 1;
    config1.iterations = iterations;
    config1.target = &target1;
    config1.read_target = &target2;
    config1.physical_core = processor1;
    config1.affinity_mask = mask1;
    config1.exact_cpu = group_pin ? -1 : exact1;
    config1.group_pin = group_pin;
    // Only the prime-core worker gets interactive QoS; raising the other
    // worker too makes the vendor scheduler move it into the big cluster.
    // The CPU5/CPU6 SMT pair is special: at default QoS the scheduler
    // repeatedly migrates the CPU5 worker to CPU7/3/4 while the CPU6 worker
    // stays put, so the pair collapses to one hardware thread.  Keep both
    // p5 siblings at interactive QoS and see whether that pins CPU5.
    const bool prime_worker1 = cpu_topology().is_prime_physical(processor1);
    config1.high_qos = high_qos && (prime_worker1 || force_pair_qos);
    config1.patient_polls = pin_patient_polls;
    // One extra round per pair: it is pinned, measured and validated like every
    // other round but its value is thrown away.  It is what brings both cores
    // up to their working clock, so the sampled rounds are not the first thing
    // the pair does after being parked.
    config1.rounds = static_cast<int>(runs) + 1;
    config1.slot = 0;
    config1.gate = &gate;

    ThreadConfig config2;
    config2.start = 2;
    config2.iterations = iterations;
    config2.target = owned_mode ? &target2 : &target1;
    config2.read_target = &target1;
    config2.physical_core = processor2;
    config2.affinity_mask = mask2;
    config2.exact_cpu = group_pin ? -1 : exact2;
    config2.group_pin = group_pin;
    const bool prime_worker2 = cpu_topology().is_prime_physical(processor2);
    config2.high_qos = high_qos && (prime_worker2 || force_pair_qos);
    config2.patient_polls = pin_patient_polls;
    config2.rounds = static_cast<int>(runs) + 1;
    config2.slot = 1;
    config2.gate = &gate;
    // task-250: expose both hand-off cells so abort_pair() can release a worker
    // that is inside a window.
    gate.abort_cell[0] = &target1.value;
    gate.abort_cell[1] = &target2.value;

    // Spec 9A: per-hand-off stamps.  Small iteration counts have no room to
    // separate the stamp overhead from the hand-off, and huge ones would need
    // buffers beyond what this function should allocate, so stamp only inside
    // a sane range; everything outside falls back to the window value.
    //
    // Disabled by default: the stamp vectors below are aggregated into
    // round_forward/round_backward/round_window/round_landing_pair etc., yet
    // none of those aggregates is ever read (dead output).  Each stamp also
    // reads cntvct_el0 inside the per-hand-off timing window; on SoCs where
    // that read is expensive (Kirin 9000SL: ~38 ns/read) it lifts the same-core
    // cell from ~24 ns to ~67 ns (E3 experiment, 2026-12-05, see
    // gh_work/e3_smt_artifact.md).
    constexpr bool kPerHandoffStamps = false;
    const bool use_stamps = kPerHandoffStamps && iterations >= 8 && iterations <= (1ULL << 22);
    std::vector<std::uint64_t> stamps1;
    std::vector<std::uint64_t> stamps2;
    if (use_stamps) {
        stamps1.assign(static_cast<std::size_t>(iterations), 0);
        stamps2.assign(static_cast<std::size_t>(iterations), 0);
        config1.stamps = stamps1.data();
        config1.stamp_capacity = iterations;
        config2.stamps = stamps2.data();
        config2.stamp_capacity = iterations;
    }

    WorkerThread thread1;
    WorkerThread thread2;
    const WorkerFunction worker = owned_mode ? owned_worker : bounce_worker;

    // While the workers are pinned and both report the right CPU, keep reading
    // the real processor field of their task entries for the whole round.  On
    // this platform sched_getcpu() lies about the placement, so the watchdog
    // and the workers both use /proc/<tid>/stat; any migration at any moment
    // invalidates the pair instead of silently changing the number.
    std::atomic<bool> monitor_stop{false};
    std::atomic<bool> monitor_ok{true};
    // Counted per round: a migration invalidates the round it happened in, not
    // the whole pair.
    std::atomic<int> monitor_violations{0};
    std::atomic<std::uint64_t> monitor_last_violation{0};
    std::thread monitor;
    const auto stop_monitor = [&monitor_stop, &monitor] {
        monitor_stop.store(true, std::memory_order_release);
        if (monitor.joinable()) {
            monitor.join();
        }
    };
    const auto wait_ready = [&](int count) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(2);
        while (gate.ready.load(std::memory_order_acquire) < count) {
            if (gate.abort.load(std::memory_order_acquire) || abort_requested() ||
                std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    };

    try {
        // The vendor scheduler only lets the highest physical core be pinned
        // when its worker is created before the other worker of the pair; when
        // it is created second it is immediately migrated to a mid core.
        // For SMT siblings the lower CPU must also occupy its sibling first,
        // otherwise both workers collapse onto the same hardware thread.
        const bool sequential = group_pin ||
                                (exact1 >= 0 && exact2 >= 0) ||
                                cpu_topology().is_prime_physical(processor1) ||
                                cpu_topology().is_prime_physical(processor2);
        if (sequential) {
            const int settle_ms =
                (exact1 >= 0 && exact2 >= 0 && processor1 == processor2) ? 20 : 3;
            bool thread1_first = processor1 >= processor2;
            if (exact1 >= 0 && exact2 >= 0) {
                thread1_first = exact1 <= exact2;
            }
            if (reverse_start && group_pin) {
                thread1_first = !thread1_first;
            }
            if (thread1_first) {
                thread1.start(worker, &config1);
                wait_ready(1);
                std::this_thread::sleep_for(std::chrono::milliseconds(settle_ms));
                thread2.start(worker, &config2);
            } else {
                thread2.start(worker, &config2);
                wait_ready(1);
                std::this_thread::sleep_for(std::chrono::milliseconds(settle_ms));
                thread1.start(worker, &config1);
            }
        } else if (processor1 >= processor2) {
            thread1.start(worker, &config1);
            thread2.start(worker, &config2);
        } else {
            thread2.start(worker, &config2);
            thread1.start(worker, &config1);
        }

        if (!wait_for_condition(gate, std::chrono::seconds(5),
                                [&gate] {
                                    return gate.ready.load(
                                               std::memory_order_acquire) >= 2;
                                })) {
            abort_pair(gate, config1.rounds);
            gate.cv.notify_all();
            thread1.join();
            thread2.join();
            if (abort_requested()) {
                return PairOutcome{};
            }
            throw std::runtime_error("benchmark thread did not start");
        }

        if (!config1.affinity_ok.load(std::memory_order_acquire) ||
            !config2.affinity_ok.load(std::memory_order_acquire)) {
            // Do not spend a full measurement on a pair that is already known
            // to be on the wrong CPU; the caller can retry it immediately.
            OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                         "PAIRFAIL pin p1=%{public}d p2=%{public}d a1=%{public}d a2=%{public}d land1=%{public}d land2=%{public}d tries1=%{public}d tries2=%{public}d",
                         processor1, processor2,
                         config1.affinity_ok.load(std::memory_order_acquire),
                         config2.affinity_ok.load(std::memory_order_acquire),
                         config1.landing_cpu, config2.landing_cpu,
                         config1.pin_attempts, config2.pin_attempts);
            abort_pair(gate, config1.rounds);
            gate.cv.notify_all();
            stop_monitor();
            thread1.join();
            thread2.join();
            PairOutcome outcome;
            outcome.aborted = false;
            outcome.pin_attempts =
                config1.pin_attempts + config2.pin_attempts;
            outcome.pin_errno_valid = outcome.pin_attempts > 0;
            outcome.pin_errno = config1.pin_errno != 0 ? config1.pin_errno
                                                       : config2.pin_errno;
            outcome.pin_failures =
                (config1.affinity_ok.load(std::memory_order_acquire) ? 0 : 1) +
                (config2.affinity_ok.load(std::memory_order_acquire) ? 0 : 1);
            outcome.landed_a = config1.landing_cpu;
            outcome.landed_b = config2.landing_cpu;
            outcome.req_mask_a = config1.affinity_mask;
            outcome.req_mask_b = config2.affinity_mask;
            outcome.allowed_a = config1.pin_allowed;
            outcome.allowed_b = config2.pin_allowed;
            outcome.target_core_a = processor1;
            outcome.target_core_b = processor2;
            // Early return must preserve the same observability fields as the
            // normal exit path (P7-E2), otherwise a direction that never
            // pinned reports pinAttempts=0 next to a multi-second wallMs.
            outcome.wall_ms =
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - pair_start)
                    .count();
            return outcome;
        }

        if (group_pin ||
            (processor1 == processor2 && exact1 >= 0 && exact2 >= 0)) {
            // P8-F: judge the pair by /proc/<tid>/stat right now, not by the
            // landing recorded at the end of the worker's pin loop.  On this
            // kernel the two disagree often enough to reject pairs that are
            // correctly placed, and the repair (rebind + re-probe) is far
            // cheaper than throwing the pair away and starting two new
            // threads.  With two exact logical CPUs requested the two workers
            // must also land in the requested order: a swapped landing would
            // put the other direction's number into this cell.
            const bool exact_pair = exact1 >= 0 && exact2 >= 0;
            const int tid1 = config1.tid.load(std::memory_order_acquire);
            const int tid2 = config2.tid.load(std::memory_order_acquire);
            auto core_cpu_for = [](int core, int avoid) {
                int siblings[8] = {};
                const int count = read_smt_siblings(core, siblings, 8);
                for (int index = 0; index < count; ++index) {
                    if (siblings[index] != avoid &&
                        read_physical_core_key(siblings[index]) == core) {
                        return siblings[index];
                    }
                }
                for (int index = 0; index < count; ++index) {
                    if (read_physical_core_key(siblings[index]) == core) {
                        return siblings[index];
                    }
                }
                return core;
            };
            int landed1_now = config1.landing_cpu;
            int landed2_now = config2.landing_cpu;
            bool now_distinct = false;
            for (int repair = 0; repair < 4 && !now_distinct; ++repair) {
                const int live1 = probe_task_cpu(tid1);
                const int live2 = probe_task_cpu(tid2);
                if (live1 >= 0) {
                    landed1_now = live1;
                }
                if (live2 >= 0) {
                    landed2_now = live2;
                }
                const bool core1_ok =
                    exact_pair ? landed1_now == exact1
                               : landing_matches(landed1_now, processor1, false);
                const bool core2_ok =
                    exact_pair ? landed2_now == exact2
                               : landing_matches(landed2_now, processor2, false);
                now_distinct = landed1_now >= 0 && landed2_now >= 0 &&
                               landed1_now != landed2_now && core1_ok &&
                               core2_ok;
                if (now_distinct) {
                    break;
                }
                g_smt_collisions.fetch_add(1, std::memory_order_relaxed);
                // Put an off-core worker back on its own core; split a pair
                // that sits on one hardware thread onto the two siblings.
                if (!core1_ok) {
                    const int want =
                        exact_pair ? exact1
                                   : core_cpu_for(processor1, landed2_now);
                    if (rebind_worker_tid(tid1, want) == want) {
                        landed1_now = want;
                    }
                }
                if (!core2_ok) {
                    const int want =
                        exact_pair ? exact2
                                   : core_cpu_for(processor2, landed1_now);
                    if (rebind_worker_tid(tid2, want) == want) {
                        landed2_now = want;
                    }
                }
                if (landed1_now >= 0 && landed1_now == landed2_now &&
                    processor1 == processor2) {
                    const int peer = smt_peer_of(landed1_now);
                    if (peer >= 0 && rebind_worker_tid(tid2, peer) == peer) {
                        landed2_now = peer;
                    }
                }
                OH_LOG_Print(
                    LOG_APP, LOG_INFO, kDomain, kTag,
                    "PAIRSPLIT p1=%{public}d p2=%{public}d l1=%{public}d l2=%{public}d repair=%{public}d tid1=%{public}d tid2=%{public}d",
                    processor1, processor2, landed1_now, landed2_now, repair,
                    tid1, tid2);
            }
            config1.landing_cpu = landed1_now;
            config2.landing_cpu = landed2_now;
            {
                if (!now_distinct) {
                    const bool both_pinned =
                        config1.affinity_ok.load(std::memory_order_acquire) &&
                        config2.affinity_ok.load(std::memory_order_acquire);
                    OH_LOG_Print(
                        LOG_APP, LOG_WARN, kDomain, kTag,
                        "PAIRFAIL distinct p1=%{public}d p2=%{public}d land1=%{public}d land2=%{public}d a1=%{public}d a2=%{public}d m1=%{public}d m2=%{public}d rb1=%{public}s rb2=%{public}s tries=%{public}d",
                        processor1, processor2, landed1_now, landed2_now,
                        config1.affinity_ok.load(std::memory_order_acquire),
                        config2.affinity_ok.load(std::memory_order_acquire),
                        config1.affinity_mask, config2.affinity_mask,
                        config1.pin_allowed, config2.pin_allowed,
                        config1.pin_attempts + config2.pin_attempts);
                    abort_pair(gate, config1.rounds);
                    gate.cv.notify_all();
                    stop_monitor();
                    thread1.join();
                    thread2.join();
                    PairOutcome outcome;
                    outcome.aborted = false;
                    // P8-D: this early return used to hand back a default
                    // PairOutcome, which is exactly what produced
                    // "pinAttempts=0 next to a 12 s wall".  It now carries the
                    // same evidence as every other return path.
                    outcome.pin_ok = both_pinned;
                    outcome.pin_mask_rejected = !both_pinned;
                    outcome.landing_conflict = both_pinned;
                    outcome.pin_attempts =
                        config1.pin_attempts + config2.pin_attempts;
                    outcome.pin_errno_valid = outcome.pin_attempts > 0;
                    outcome.pin_errno = config1.pin_errno != 0
                                            ? config1.pin_errno
                                            : config2.pin_errno;
                    outcome.pin_failures =
                        (config1.affinity_ok.load(std::memory_order_acquire)
                             ? 0
                             : 1) +
                        (config2.affinity_ok.load(std::memory_order_acquire)
                             ? 0
                             : 1);
                    outcome.landed_a = landed1_now;
                    outcome.landed_b = landed2_now;
                    outcome.req_mask_a = config1.affinity_mask;
                    outcome.req_mask_b = config2.affinity_mask;
                    outcome.allowed_a = config1.pin_allowed;
                    outcome.allowed_b = config2.pin_allowed;
                    outcome.target_core_a = processor1;
                    outcome.target_core_b = processor2;
                    outcome.landings_collided =
                        (landed1_now == landed2_now) ? 1 : 0;
                    outcome.na_reason = both_pinned ? "pin-landing-conflict"
                                                   : "pin-mask-rejected";
                    outcome.wall_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - pair_start)
                            .count();
                    return outcome;
                }
            }
        }

        monitor = std::thread([&] {
            char path1[64] = {};
            char path2[64] = {};
            std::snprintf(path1, sizeof(path1), "/proc/self/task/%d/stat",
                          config1.tid.load(std::memory_order_acquire));
            std::snprintf(path2, sizeof(path2), "/proc/self/task/%d/stat",
                          config2.tid.load(std::memory_order_acquire));
            ProcStatReader stat1(path1);
            ProcStatReader stat2(path2);
            while (!monitor_stop.load(std::memory_order_acquire)) {
                const int cpu1 = stat1.processor();
                const bool ok1 =
                    cpu1 < 0 ||
                    landing_matches(cpu1, exact1 >= 0 ? exact1 : processor1,
                                    exact1 >= 0);
                if (!ok1) {
                    monitor_ok.store(false, std::memory_order_release);
                    monitor_violations.fetch_add(1, std::memory_order_relaxed);
                    monitor_last_violation.store(now_ns(), std::memory_order_relaxed);
                }
                const int cpu2 = stat2.processor();
                const bool ok2 =
                    cpu2 < 0 ||
                    landing_matches(cpu2, exact2 >= 0 ? exact2 : processor2,
                                    exact2 >= 0);
                if (!ok2) {
                    monitor_ok.store(false, std::memory_order_release);
                    monitor_violations.fetch_add(1, std::memory_order_relaxed);
                    monitor_last_violation.store(now_ns(), std::memory_order_relaxed);
                }
                if (group_pin && cpu1 >= 0 && cpu2 >= 0 && cpu1 == cpu2) {
                    monitor_ok.store(false, std::memory_order_release);
                    monitor_violations.fetch_add(1, std::memory_order_relaxed);
                    monitor_last_violation.store(now_ns(), std::memory_order_relaxed);
                }
                // Polling /proc twice per millisecond was itself a source of
                // disturbance: the watchdog is unpinned and its syscalls can
                // land on a worker's core.  A coarser poll still catches a
                // lasting migration, and a short one now only costs a single
                // round, which the minimum-of-rounds estimator discards.
                std::this_thread::sleep_for(std::chrono::microseconds(1000));
            }
        });

        // Every round is judged on its own: the pin is checked where the worker
        // really ran during that round, and a migration observed inside the
        // round drops that round instead of the whole pair.  The pair value is
        // the minimum of the surviving rounds, because every disturbance here
        // can only make a window longer.
        std::vector<float> samples;
        samples.reserve(static_cast<std::size_t>(config1.rounds));
        // Landing of every sample.  With a group mask the scheduler may put a
        // worker on either SMT sibling from round to round, and the two
        // siblings are not interchangeable: on this SoC they differ by up to
        // 50% for the same partner.  Mixing both into one minimum therefore
        // reports "the best sibling" instead of the labelled thread, which is
        // exactly what made some cells swing between runs.
        std::vector<std::pair<int, int>> landings;
        landings.reserve(static_cast<std::size_t>(config1.rounds));
        // Spec 9A/①/② collection: per-round forward/backward hop averages,
        // the window sample each was derived from, the round's minimum worker
        // clock and the landing pair - filled only for rounds whose stamp
        // aggregate passed the guard above.
        std::vector<float> round_forward;
        std::vector<float> round_backward;
        std::vector<float> round_window;
        std::vector<std::uint32_t> round_mhz_min;
        std::vector<std::pair<int, int>> round_landing_pair;
        std::vector<double> round_tick_ns;
        // Spec ①/② collection for the window value: every kept round's
        // sample, landing pair and minimum worker clock, independent of the
        // stamp path so the aggregation below works with stamps disabled too.
        std::vector<float> kept_samples;
        std::vector<std::pair<int, int>> kept_landings;
        std::vector<std::uint32_t> kept_mhz_min;
        round_forward.reserve(static_cast<std::size_t>(config1.rounds));
        round_backward.reserve(static_cast<std::size_t>(config1.rounds));
        round_window.reserve(static_cast<std::size_t>(config1.rounds));
        round_mhz_min.reserve(static_cast<std::size_t>(config1.rounds));
        round_landing_pair.reserve(static_cast<std::size_t>(config1.rounds));
        round_tick_ns.reserve(static_cast<std::size_t>(config1.rounds));
        kept_samples.reserve(static_cast<std::size_t>(config1.rounds));
        kept_landings.reserve(static_cast<std::size_t>(config1.rounds));
        kept_mhz_min.reserve(static_cast<std::size_t>(config1.rounds));
        const auto expected_landing = [&](int slot) {
            if (slot == 0) {
                return exact1 >= 0 ? exact1 : processor1;
            }
            return exact2 >= 0 ? exact2 : processor2;
        };
        int discarded_rounds = 0;
        // Task-128 clock bookkeeping: the ramp gate's own drop counter, the
        // rounds it admitted anyway for a starving call, the record-only
        // "below band" count that never drops a round, and the per-round MHz
        // distribution of the rounds this call keeps.
        int clock_strict_drops = 0;
        int clock_soft_accepts = 0;
        int clock_below_band_rounds = 0;
        std::vector<float> kept_mhz;
        kept_mhz.reserve(static_cast<std::size_t>(config1.rounds));
        // The reference clock the ramp gate compares against.  Declared with
        // the other per-call bookkeeping, not inside the round loop, because
        // the result is aggregated after the loop.
        float clock_ref_mhz = 0.0f;
        for (int round = 0; round < config1.rounds; ++round) {
            if (abort_requested()) {
                abort_pair(gate, config1.rounds);
                stop_monitor();
                thread1.join();
                thread2.join();
                return PairOutcome{};
            }

            target1.value.store(owned_mode ? 1u : 0u, std::memory_order_relaxed);
            target2.value.store(0u, std::memory_order_relaxed);
            gate.round_start[0] = 0;
            gate.round_start[1] = 0;
            gate.round_end[0] = 0;
            gate.round_end[1] = 0;
            gate.round_landing[0] = -1;
            gate.round_landing[1] = -1;
            gate.round_mhz[0] = 0;
            gate.round_mhz[1] = 0;
            const int violations_before =
                monitor_violations.load(std::memory_order_acquire);

            // Spec 9A: bracket the round in stamp ticks from the main thread.
            // The worker window sits inside this bracket, and the bracket is
            // what converts ticks to nanoseconds (see the aggregation below).
            const std::uint64_t ticks_begin =
                use_stamps ? cl_stamp() : 0;
            gate.round_go.store(round + 1, std::memory_order_release);
            // A round of "iterations" bounce exchanges takes roughly
            // 2 * iterations * latency.  On this SoC the small cores are several
            // times slower than the big ones, so a fixed 500 ms cap aborts a
            // legitimate run; 60 s is far above any realistic round yet still
            // catches a genuinely stuck worker.  abort() is polled every 20 ms,
            // so Stop stays responsive regardless of this timeout.
            // The timed window is taken from the worker-reported edges below,
            // so this wait is outside the measurement.  A round is normally
            // far shorter than the 20 ms cv slice, so spin with a pause/yield
            // first and only then fall back to the interruptible wait that
            // honours Stop and the 60 s round timeout.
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
                finished = wait_for_condition(gate, std::chrono::seconds(60),
                                              round_finished);
            }
            if (!finished) {
                abort_pair(gate, config1.rounds);
                gate.cv.notify_all();
                stop_monitor();
                thread1.join();
                thread2.join();
                if (abort_requested()) {
                    return PairOutcome{};
                }
                throw std::runtime_error(
                    "benchmark thread did not finish a round");
            }
            // Both edges come from the workers, so the window contains the
            // work and nothing but the work: no main-thread wake-up delay at
            // either end.
            const std::uint64_t ticks_end = use_stamps ? cl_stamp() : 0;
            const std::uint64_t start =
                gate.round_start[0] > gate.round_start[1] ? gate.round_start[0]
                                                          : gate.round_start[1];
            const std::uint64_t end =
                gate.round_end[0] > gate.round_end[1] ? gate.round_end[0]
                                                      : gate.round_end[1];
            if (start == 0 || end <= start) {
                throw std::runtime_error("monotonic clock did not advance");
            }

            const int landing1 = gate.round_landing[0];
            const int landing2 = gate.round_landing[1];
            // Task-128 landing policy (AL00U/AL10U device evidence): in group
            // mode the kernel may widen a {CPU3,CPU4} mask to the whole cluster,
            // so a cross-core worker lands on either sibling of either core.  A
            // cross-core round is accepted when the two threads really sat on
            // two different physical cores of the two labelled clusters, and
            // dropped when they collapsed onto one core or drifted out of the
            // cluster - mixing those in would report another cell's value.  A
            // same-core (SMT) cell accepts the two siblings of its own core in
            // either order: which sibling served the client is exactly what
            // that cell measures, so the exact logical numbers are not required.
            const bool cluster_pair =
                group_pin && exact1 < 0 && exact2 < 0 && processor1 != processor2;
            const bool sibling_pair =
                group_pin && exact1 < 0 && exact2 < 0 && processor1 == processor2;
            // Task-128 tier 2: relaxed sampling (only reached when a strict
            // pass kept too few rounds) still requires two different physical
            // cores, but drops the cluster requirement, so a mask the vendor
            // kernel rewrote cannot leave the cell without a value.
            const bool relaxed_pair =
                relaxed_landing && group_pin && processor1 != processor2;
            const bool placed0 =
                relaxed_pair
                    ? landing1 >= 0
                    : (cluster_pair
                           ? landing_in_cluster(landing1, processor1)
                           : (sibling_pair
                                  ? (landing1 >= 0 &&
                                     read_physical_core_key(landing1) ==
                                         processor1)
                                  : landing_matches(landing1,
                                                    expected_landing(0),
                                                    exact1 >= 0)));
            const bool placed1 =
                relaxed_pair
                    ? landing2 >= 0
                    : (cluster_pair
                           ? landing_in_cluster(landing2, processor2)
                           : (sibling_pair
                                  ? (landing2 >= 0 &&
                                     read_physical_core_key(landing2) ==
                                         processor2)
                                  : landing_matches(landing2,
                                                    expected_landing(1),
                                                    exact2 >= 0)));
            const bool distinct_landing =
                !group_pin ||
                (landing1 >= 0 && landing2 >= 0 &&
                 (sibling_pair
                      ? read_physical_core_key(landing1) ==
                            read_physical_core_key(landing2)
                      : read_physical_core_key(landing1) !=
                            read_physical_core_key(landing2)));
            const bool clean_round =
                monitor_violations.load(std::memory_order_acquire) ==
                violations_before;
            // A group mask lets the scheduler put the worker on either SMT
            // sibling from round to round, and on this SoC the two siblings
            // can differ by up to 2x for the same partner.  A thread-level
            // cell names one specific logical CPU, so rounds that ran on the
            // other sibling are dropped here instead of being mixed into the
            // minimum.
            const bool wanted_landing =
                (desired1 < 0 || gate.round_landing[0] == desired1) &&
                (desired2 < 0 || gate.round_landing[1] == desired2);
            // P1-9 rework 3 (task-128): measure_core_mhz() times a dependent
            // add chain, so its result is instructions-per-cycle, not
            // frequency (see 201-242).  The workers spin and bounce the same
            // cache line across SMT siblings during and around the window, so
            // a lower reading after the ramp is our own load, not a clock dip:
            // the device measured 1790/1966 = 0.910 against a 0.90 threshold
            // and dropped 370534 of 373869 rounds (99%).  Hence:
            //  - kClockGateMode defaults to 0 (record only); 1 re-enables a
            //    ramp gate for A/B experiments.
            //  - even in mode 1 only the first kClockRampRounds rounds of a
            //    pair are judged: a cluster ramp is a millisecond transient.
            //  - the reference is the single-threaded reading taken before the
            //    round loop (round_mhz_before), never the ratcheting per-CPU
            //    peak, so one hot reading cannot raise the bar for later rounds.
            //  - a starving call (fewer than kMinKeptRounds samples with clock
            //    as the only drop cause) accepts the round and counts a clock
            //    soft accept instead of losing the cell.
            // Per-round MHz is still collected for the diag report, and
            // clock_core_peak_mhz stays as telemetry only.
            const float round_mhz = static_cast<float>(
                std::max(gate.round_mhz[0], gate.round_mhz[1]));
            clock_ref_mhz = 0.0f;
            bool clock_reject = false;
            bool clock_below_band = false;
            if (kClockGateMode == 1 && round < kClockRampRounds) {
                for (int slot = 0; slot < 2 && !clock_reject; ++slot) {
                    const float slot_mhz = static_cast<float>(gate.round_mhz[slot]);
                    const int slot_cpu = gate.round_landing[slot];
                    if (slot_mhz <= 0.0f || slot_cpu < 0 ||
                        slot_cpu >= SharedState::kClockMaxCpu) {
                        continue;
                    }
                    const int before_mhz = gate.round_mhz_before[slot];
                    if (before_mhz <= 0) {
                        continue;
                    }
                    clock_ref_mhz = std::max(clock_ref_mhz,
                                             static_cast<float>(before_mhz));
                    if (slot_mhz < kClockRampBand * static_cast<float>(before_mhz)) {
                        clock_reject = true;
                    }
                }
            }
            // Record-only telemetry: the highest clock each landing CPU has
            // shown in this run (reset at run_matrix entry).
            for (int slot = 0; slot < 2; ++slot) {
                const float slot_mhz = static_cast<float>(gate.round_mhz[slot]);
                const int slot_cpu = gate.round_landing[slot];
                if (slot_mhz <= 0.0f || slot_cpu < 0 ||
                    slot_cpu >= SharedState::kClockMaxCpu) {
                    continue;
                }
                int core_peak = g_shared.clock_core_peak_mhz[slot_cpu].load(
                    std::memory_order_relaxed);
                if (slot_mhz > static_cast<float>(core_peak)) {
                    core_peak = static_cast<int>(slot_mhz);
                    g_shared.clock_core_peak_mhz[slot_cpu].store(
                        core_peak, std::memory_order_relaxed);
                }
                if (clock_ref_mhz <= 0.0f) {
                    clock_ref_mhz = static_cast<float>(core_peak);
                }
                if (static_cast<float>(core_peak) > 0.0f &&
                    slot_mhz < kClockBandRecord * static_cast<float>(core_peak)) {
                    clock_below_band = true;
                }
            }
            if (clock_reject) {
                const bool only_clock_drops =
                    clock_strict_drops >= discarded_rounds;
                if (samples.size() < kMinKeptRounds && only_clock_drops) {
                    clock_reject = false;
                    ++clock_soft_accepts;
                    g_shared.clock_soft_accepts.fetch_add(1,
                                                          std::memory_order_relaxed);
                }
            }
            if (placed0 && placed1 && distinct_landing && clean_round &&
                wanted_landing && !clock_reject) {
                if (round > 0) {
                    const float sample_ns = static_cast<float>(
                        static_cast<double>(end - start) /
                        static_cast<double>(iterations) / 2.0);
                    samples.push_back(sample_ns);
                    landings.emplace_back(gate.round_landing[0],
                                          gate.round_landing[1]);
                    if (round_mhz > 0.0f) {
                        kept_mhz.push_back(round_mhz);
                    }
                    if (round_mhz > 0.0f) {
                        g_shared.clock_mhz_sum.fetch_add(
                            static_cast<long long>(round_mhz),
                            std::memory_order_relaxed);
                        g_shared.clock_mhz_count.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                    if (use_stamps) {
                        // Spec 9A: reconstruct the two per-hand-off directions
                        // from this round's stamps.  Worker 1 stamps its k-th
                        // store into stamps1[k], worker 2 into stamps2[k]; the
                        // bounce chain alternates w1,w2,w1,w2..., so hop
                        // w1->w2 pairs stamps2[k]-stamps1[k] and the return
                        // hop pairs stamps1[k+1]-stamps2[k].  The owned chain
                        // runs w2,w1,w2,w1..., so the pairings swap.  Stamps
                        // are collected in ns-per-tick units and scaled by the
                        // round's own ticks-to-ns factor below.
                        const std::size_t count =
                            static_cast<std::size_t>(iterations);
                        const double ticks_used =
                            static_cast<double>(ticks_end) -
                            static_cast<double>(ticks_begin);
                        const double ns_per_tick =
                            ticks_used > 0.0
                                ? (static_cast<double>(end - start) /
                                   ticks_used)
                                : 0.0;
                        bool sum_direction_trusted = true;
                        if (ns_per_tick > 10.0) {
                            // Low-resolution timer (e.g. ARM arch_timer at
                            // 19.2 MHz, ~52 ns/tick): stamp pairs cannot
                            // resolve same-core hand-offs reliably, so skip
                            // direction aggregation for this round; window
                            // values still fill the matrix.
                            sum_direction_trusted = false;
                        }
                        double sum_forward = 0.0;
                        double sum_backward = 0.0;
                        std::size_t cf = 0;
                        std::size_t cb = 0;
                        const std::uint64_t* s1 = stamps1.data();
                        const std::uint64_t* s2 = stamps2.data();
                        if (!owned_mode) {
                            for (std::size_t k = 0; k < count; ++k) {
                                const std::uint64_t later = s2[k];
                                const std::uint64_t earlier = s1[k];
                                if (later > earlier) {
                                    const double hop =
                                        static_cast<double>(later - earlier) *
                                        ns_per_tick;
                                    if (hop > 0.0 && hop < 100000.0) {
                                        sum_forward += hop;
                                        ++cf;
                                    }
                                }
                            }
                            for (std::size_t k = 0; k + 1 < count; ++k) {
                                const std::uint64_t later = s1[k + 1];
                                const std::uint64_t earlier = s2[k];
                                if (later > earlier) {
                                    const double hop =
                                        static_cast<double>(later - earlier) *
                                        ns_per_tick;
                                    if (hop > 0.0 && hop < 100000.0) {
                                        sum_backward += hop;
                                        ++cb;
                                    }
                                }
                            }
                        } else {
                            for (std::size_t k = 0; k + 1 < count; ++k) {
                                const std::uint64_t later = s2[k + 1];
                                const std::uint64_t earlier = s1[k];
                                if (later > earlier) {
                                    const double hop =
                                        static_cast<double>(later - earlier) *
                                        ns_per_tick;
                                    if (hop > 0.0 && hop < 100000.0) {
                                        sum_forward += hop;
                                        ++cf;
                                    }
                                }
                            }
                            for (std::size_t k = 0; k < count; ++k) {
                                const std::uint64_t later = s1[k];
                                const std::uint64_t earlier = s2[k];
                                if (later > earlier) {
                                    const double hop =
                                        static_cast<double>(later - earlier) *
                                        ns_per_tick;
                                    if (hop > 0.0 && hop < 100000.0) {
                                        sum_backward += hop;
                                        ++cb;
                                    }
                                }
                            }
                        }
                        const std::size_t half = count / 2;
                        if (sum_direction_trusted && cf > half && cb > half) {
                            const double avg_forward =
                                sum_forward / static_cast<double>(cf);
                            const double avg_backward =
                                sum_backward / static_cast<double>(cb);
                            // Guard: a round whose average hop sits far
                            // outside the window-derived per-hand-off value
                            // (stamp overhead, a lost pairing, an interrupt)
                            // cannot be trusted; keep the window for it.  Both
                            // directions are accepted or dropped together so
                            // the per-round vectors stay index-aligned.
                            if (avg_forward > 0.25 * sample_ns &&
                                avg_forward < 4.0 * sample_ns &&
                                avg_backward > 0.25 * sample_ns &&
                                avg_backward < 4.0 * sample_ns) {
                                round_forward.push_back(
                                    static_cast<float>(avg_forward));
                                round_backward.push_back(
                                    static_cast<float>(avg_backward));
                                round_window.push_back(sample_ns);
                                round_mhz_min.push_back(
                                    static_cast<std::uint32_t>(
                                        std::min(gate.round_mhz[0],
                                                 gate.round_mhz[1])));
                                round_landing_pair.emplace_back(
                                    gate.round_landing[0],
                                    gate.round_landing[1]);
                            }
                        }
                    }
                    if (kLogRounds &&
                        (cpu_topology().is_prime_physical(processor1) ||
                         cpu_topology().is_prime_physical(processor2))) {
                        OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                     "PAIRSAMPLE p1=%{public}d p2=%{public}d round=%{public}d l1=%{public}d l2=%{public}d ns=%{public}.1f",
                                     processor1, processor2, round,
                                     gate.round_landing[0],
                                     gate.round_landing[1],
                                     static_cast<double>(sample_ns));
                    }
                }
            } else {
                ++discarded_rounds;
                if (clock_reject) {
                    ++clock_strict_drops;
                    g_shared.clock_dips.fetch_add(1, std::memory_order_relaxed);
                } else if (clock_below_band) {
                    ++clock_below_band_rounds;
                }
                if (kLogRounds) {
                    OH_LOG_Print(LOG_APP, LOG_DEBUG, kDomain, kTag,
                                 "ROUNDDROP p1=%{public}d p2=%{public}d round=%{public}d land1=%{public}d land2=%{public}d clean=%{public}d",
                                 processor1, processor2, round,
                                 gate.round_landing[0], gate.round_landing[1],
                                 clean_round);
                }
            }
        }

        stop_monitor();
        thread1.join();
        thread2.join();
        g_shared.discarded_rounds.fetch_add(discarded_rounds,
                                           std::memory_order_relaxed);
        PairOutcome outcome;
        // Every disturbance on this platform only ever makes a window longer:
        // preemption, an interrupt, a migration or a clock ramp all add time to
        // a round and never subtract from it.  The minimum over many short
        // rounds is therefore the estimate of the undisturbed hand-off: the
        // plain minimum for a same-core pair, which nothing can undercut, and
        // the floor-guarded minimum for a cross-core pair, where a round that
        // silently landed on the sibling would otherwise report the same-core
        // value.  Only a same-core pair comes out that low, so a cross-core
        // result below the machine's own sibling hand-off is impossible and is
        // raised to it.
        // (A low quantile was tried instead of the minimum and is strictly
        // worse - it discards exactly the cleanest rounds, so it can only
        // report a larger value.  low_quantile_of() now feeds the p5 column of
        // PAIRSAMPLES and the p5 cap of cross_core_floor_ns(), nothing else.)
        const bool same_core = processor1 == processor2;
        float landing_ns = sample_minimum_of(samples);
        if (!same_core && !samples.empty()) {
            landing_ns = robust_minimum_of(samples);
            const float sibling_ns =
                g_sibling_latency_ns.load(std::memory_order_relaxed);
            if (sibling_ns > 0.0f && landing_ns < sibling_ns) {
                landing_ns = sibling_ns;
            }
        }
        // Informational only: the sibling combination the scheduler used most
        // often for this pair.
        int landing_l1 = -1;
        int landing_l2 = -1;
        int landing_n = static_cast<int>(samples.size());
        if (!landings.empty()) {
            std::map<std::pair<int, int>, int> counts;
            for (const std::pair<int, int>& landing : landings) {
                ++counts[landing];
            }
            int best = -1;
            for (const auto& entry : counts) {
                if (entry.second > best) {
                    best = entry.second;
                    landing_l1 = entry.first.first;
                    landing_l2 = entry.first.second;
                }
            }
        }
        outcome.latency_ns = landing_ns;
        outcome.median_ns = samples.empty() ? landing_ns : median_of(samples);
        // Unfloored minimum of the same samples: kept in the result so a log
        // records the value the estimator above deliberately rejected.
        outcome.sample_min_ns =
            samples.empty() ? landing_ns : minimum_of(samples);
        if (processor1 == processor2 && !std::isnan(landing_ns)) {
            const float previous =
                g_sibling_latency_ns.load(std::memory_order_relaxed);
            if (previous <= 0.0f || landing_ns < previous) {
                g_sibling_latency_ns.store(landing_ns, std::memory_order_relaxed);
            }
        }
        const bool enough_samples = samples.size() >= kMinKeptRounds;
        // P1-10 / quality: how many rounds survived and how finely they
        // resolve the value.  Samples are put on a 0.001 ns grid before they
        // are de-duplicated so two rounds that differ only in float rounding
        // count as one level and cannot fake a fine clock.
        outcome.kept = samples.size();
        g_shared.kept_rounds.fetch_add(static_cast<int>(samples.size()),
                                       std::memory_order_relaxed);
        {
            std::vector<float> levels(samples.size());
            for (std::size_t index = 0; index < samples.size(); ++index) {
                levels[index] = std::round(samples[index] * 1000.0f);
            }
            std::sort(levels.begin(), levels.end());
            levels.erase(std::unique(levels.begin(), levels.end()),
                         levels.end());
            outcome.levels = static_cast<int>(levels.size());
            float quantum = 0.0f;
            for (std::size_t index = 1; index < levels.size(); ++index) {
                const float gap = levels[index] - levels[index - 1];
                if (gap > 0.0f && (quantum <= 0.0f || gap < quantum)) {
                    quantum = gap;
                }
            }
            // Reported back in ns, the unit the rest of the estimator uses.
            outcome.quantum_ns = quantum > 0.0f ? quantum / 1000.0f : 0.0f;
        }
        outcome.pin_ok =
            config1.affinity_ok.load(std::memory_order_acquire) &&
            config2.affinity_ok.load(std::memory_order_acquire);
        outcome.thin = !enough_samples && !samples.empty();
        outcome.affinity_ok = outcome.pin_ok && enough_samples;
        // Two different pin failures, kept apart because they have different
        // causes: the mask readback was refused/rewritten (errno, or the
        // allowed set spans another core) versus the readback was fine but the
        // thread really ran on another physical core (the device log's
        // "pinned physical=3 mask=-103 actual=6" case).
        // Task-128: a group mask may be widened by the vendor kernel to the
        // whole cluster, so a landing on another core of the same cluster is a
        // dropped round (see the acceptance block above), not a dead pair.
        // Classifying it as a mismatch made every cluster pair non-retryable
        // after the first round (AL00U: 54 cells N/A, retryWasteMs 181111 vs
        // the 90000 ms cap).  Only a single-CPU (exact) pin can prove a landing
        // mismatch, so group mode leaves the verdict to the per-round filter.
        const bool group_mode = config1.group_pin || config2.group_pin;
        outcome.pin_landing_mismatch =
            !group_mode &&
            ((config1.pin_errno == 0 && config1.landing_cpu >= 0 &&
              read_physical_core_key(config1.landing_cpu) !=
                  config1.physical_core) ||
             (config2.pin_errno == 0 && config2.landing_cpu >= 0 &&
              read_physical_core_key(config2.landing_cpu) !=
                  config2.physical_core));
        outcome.pin_mask_rejected =
            !outcome.pin_ok && !outcome.pin_landing_mismatch;
        // Diagnostics (cl-diag-3): timing, pin evidence, landing and clock for
        // this attempt.  Filled unconditionally; only the diag report copies
        // them out, so the cost is a handful of stores on an object that is
        // already being built.
        outcome.wall_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - pair_start)
                .count();
        outcome.iterations_used = static_cast<long long>(iterations);
        outcome.pin_attempts = config1.pin_attempts + config2.pin_attempts;
        outcome.pin_errno_valid = outcome.pin_attempts > 0;
        outcome.pin_errno = config1.pin_errno != 0 ? config1.pin_errno
                                                   : config2.pin_errno;
        outcome.pin_failures =
            (config1.affinity_ok.load(std::memory_order_acquire) ? 0 : 1) +
            (config2.affinity_ok.load(std::memory_order_acquire) ? 0 : 1);
        outcome.landed_a = landing_l1;
        outcome.landed_b = landing_l2;
        outcome.req_mask_a = config1.affinity_mask;
        outcome.req_mask_b = config2.affinity_mask;
        outcome.allowed_a = config1.pin_allowed;
        outcome.allowed_b = config2.pin_allowed;
        outcome.target_core_a = processor1;
        outcome.target_core_b = processor2;
        outcome.mhz_before =
            std::max(gate.round_mhz_before[0], gate.round_mhz_before[1]);
        outcome.mhz_after =
            std::max(gate.round_mhz_after[0], gate.round_mhz_after[1]);
        outcome.mhz_during = outcome.mhz_before;
        if (!round_mhz_min.empty()) {
            outcome.mhz_during = *std::min_element(round_mhz_min.begin(),
                                                  round_mhz_min.end());
        }
        outcome.discarded_rounds = discarded_rounds;
        {
            ClockStats& stats = outcome.clock;
            stats.drops_strict = clock_strict_drops;
            stats.drops_relaxed = clock_below_band_rounds;
            stats.soft_accepts = clock_soft_accepts;
            stats.ref_peak_mhz = clock_ref_mhz;
            if (!kept_mhz.empty()) {
                std::vector<float> sorted = kept_mhz;
                std::sort(sorted.begin(), sorted.end());
                stats.slot_min_mhz = sorted.front();
                stats.slot_max_mhz = sorted.back();
                stats.slot_med_mhz = sorted[sorted.size() / 2];
            }
        }
        if (!enough_samples && !samples.empty()) {
            OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                         "PAIRTHIN p1=%{public}d p2=%{public}d kept=%{public}d need=%{public}d",
                         processor1, processor2,
                         static_cast<int>(samples.size()),
                         static_cast<int>(kMinKeptRounds));
        }
        OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                     "PAIRLAND p1=%{public}d p2=%{public}d l1=%{public}d l2=%{public}d",
                     processor1, processor2, gate.round_landing[0],
                     gate.round_landing[1]);
        if (!samples.empty()) {
            OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                         "PAIRSAMPLES p1=%{public}d p2=%{public}d l1=%{public}d l2=%{public}d ln=%{public}d n=%{public}d min=%{public}.1f rawmin=%{public}.1f p5=%{public}.1f med=%{public}.1f max=%{public}.1f smin=%{public}.1f",
                         processor1, processor2, landing_l1, landing_l2,
                         landing_n,
                         static_cast<int>(samples.size()),
                         static_cast<double>(landing_ns),
                         static_cast<double>(minimum_of(samples)),
                         static_cast<double>(low_quantile_of(samples, 0.05)),
                         static_cast<double>(median_of(samples)),
                         static_cast<double>(*std::max_element(samples.begin(), samples.end())),
                         static_cast<double>(outcome.sample_min_ns));
        }
        if (cpu_topology().is_prime_physical(processor1) ||
            cpu_topology().is_prime_physical(processor2)) {
            OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                         "PAIRCLOCK p1=%{public}d p2=%{public}d min=%{public}.1f med=%{public}.1f mhz1a=%{public}u mhz1b=%{public}u mhz2a=%{public}u mhz2b=%{public}u",
                         processor1, processor2,
                         static_cast<double>(landing_ns),
                         static_cast<double>(median_of(samples)),
                         gate.round_mhz_before[0], gate.round_mhz_after[0],
                         gate.round_mhz_before[1], gate.round_mhz_after[1]);
            std::map<std::pair<int, int>, std::vector<float>> combos;
            for (std::size_t index = 0; index < samples.size() && index < landings.size(); ++index) {
                combos[landings[index]].push_back(samples[index]);
            }
            for (const auto& combo : combos) {
                if (combo.second.size() < 16) {
                    continue;
                }
                std::vector<float> combo_samples = combo.second;
                // The landing pair decides which guard applies: two siblings of
                // one physical core is a same-core hand-off in disguise and
                // keeps the plain minimum, anything else is cross-core.
                const bool combo_same_core = combo.first.first == combo.first.second;
                const float combo_min_ns =
                    combo_same_core ? sample_minimum_of(combo_samples)
                                    : robust_minimum_of(combo_samples);
                OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                             "PAIRCOMBO p1=%{public}d p2=%{public}d l1=%{public}d l2=%{public}d n=%{public}d min=%{public}.1f med=%{public}.1f",
                             processor1, processor2, combo.first.first,
                             combo.first.second,
                             static_cast<int>(combo_samples.size()),
                             static_cast<double>(combo_min_ns),
                             static_cast<double>(median_of(combo_samples)));
            }
        }
        if (discarded_rounds > 0) {
            OH_LOG_Print(LOG_APP, LOG_DEBUG, kDomain, kTag,
                         "PAIRROUNDS p1=%{public}d p2=%{public}d kept=%{public}d dropped=%{public}d",
                         processor1, processor2,
                         static_cast<int>(samples.size()), discarded_rounds);
        }
        if (!outcome.affinity_ok &&
            (cpu_topology().is_prime_physical(processor1) ||
             cpu_topology().is_prime_physical(processor2))) {
            OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                         "PAIRFAIL result p1=%{public}d p2=%{public}d a1=%{public}d a2=%{public}d pl1=%{public}d pl2=%{public}d mon=%{public}d lat=%{public}f",
                         processor1, processor2,
                         config1.affinity_ok.load(std::memory_order_acquire),
                         config2.affinity_ok.load(std::memory_order_acquire),
                         config1.placement_ok.load(std::memory_order_acquire),
                         config2.placement_ok.load(std::memory_order_acquire),
                         monitor_ok.load(std::memory_order_acquire),
                         static_cast<double>(outcome.latency_ns));
        }
        // Placement-monitor violations are counted per round inside the
        // call; roll the run total here, once per call instead of per round.
        g_shared.violations.fetch_add(
            monitor_violations.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
        outcome.aborted = false;
        return outcome;
    } catch (...) {
        abort_pair(gate, config1.rounds);
        gate.cv.notify_all();
        stop_monitor();
        thread1.join();
        thread2.join();
        throw;
    }
}

// Measure the two SMT threads of the same physical core.  The vendor scheduler
// refuses to bind CPU 4/6/8 on their own, but a group mask (both siblings in the
// affinity set) is accepted when the two workers start one after the other.
// ---------------------------------------------------------------------------
// Diag extras (task-191): repeatability, same-core control, environment
// sampling and an affinity self-check.  Everything below only *records* extra
// evidence; the measurement path (run_pair / pinning / estimator) is untouched,
// so a run with diagEnable(false) behaves exactly as before.
// ---------------------------------------------------------------------------
struct DiagRepeatRecord {
    int row = 0;
    int column = 0;
    int processor_a = 0;
    int processor_b = 0;
    bool reverse = false;
    int repeats = 0;
    int rounds = 0;
    float value_ns = NAN;
    float mean_ns = NAN;
    float median_ns = NAN;
    float min_ns = NAN;
    float max_ns = NAN;
    float stddev_ns = NAN;
    long long elapsed_ms = 0;
    std::string skip;
    std::vector<float> repeat_values;
};

struct DiagSameCoreRecord {
    int physical = 0;
    int cpu = 0;
    int peer = -1;
    float ns = NAN;
    bool ok = false;
    std::string reason;
};

struct DiagEnvSampleRecord {
    long long t_ms = 0;
    std::string phase;
    std::string json;
};

std::mutex g_diag_extra_mutex;
std::vector<DiagRepeatRecord> g_diag_repeats;
std::vector<DiagSameCoreRecord> g_diag_same_core;
std::vector<DiagEnvSampleRecord> g_diag_env_samples;
std::string g_diag_affinity_check = "null";
// P10-E: 结构化诊断附加状态。只在采集点记账，不改变测量、绑核与估计器。
struct DiagAffEntry {
    int cpu;
    bool ok;
    bool set_ok;
    bool read_ok;
    int set_errno;
    int read_errno;
    int landed_count;
    int landed_cpu;
};
std::vector<DiagAffEntry> g_diag_aff_entries;   // guarded by g_diag_extra_mutex
std::string g_diag_env_error_items;             // guarded by g_diag_extra_mutex
std::atomic<double> g_diag_peak_thermal_c{-1.0};
std::atomic<double> g_diag_peak_batt_c{-1.0};
std::mutex g_diag_freq_mutex;
long long g_diag_freq_min_khz[256] = {};
long long g_diag_freq_max_khz[256] = {};
std::atomic<long long> g_diag_repeat_budget_ms{60000};
std::atomic<long long> g_diag_repeat_used_ms{0};
std::atomic<bool> g_diag_env_stop{false};
std::thread g_diag_env_thread;

void diag_env_sampler_start();
void diag_env_sampler_stop();
std::string diag_collect_env_json(const char* phase);
std::string diag_affinity_selfcheck_json(const std::vector<int>& cpus);

float diag_sample_mean(const std::vector<float>& values) {
    if (values.empty()) {
        return NAN;
    }
    double sum = 0.0;
    for (float value : values) {
        sum += value;
    }
    return static_cast<float>(sum / static_cast<double>(values.size()));
}

float diag_sample_median(std::vector<float> values) {
    if (values.empty()) {
        return NAN;
    }
    std::sort(values.begin(), values.end());
    const std::size_t middle = values.size() / 2;
    if ((values.size() & 1U) != 0U) {
        return values[middle];
    }
    return 0.5f * (values[middle - 1] + values[middle]);
}

float diag_sample_stddev(const std::vector<float>& values, float mean) {
    if (values.size() < 2 || std::isnan(mean)) {
        return NAN;
    }
    double sum = 0.0;
    for (float value : values) {
        const double delta = static_cast<double>(value) - static_cast<double>(mean);
        sum += delta * delta;
    }
    return static_cast<float>(
        std::sqrt(sum / static_cast<double>(values.size() - 1)));
}

// Record one direction's repeatability: value_ns is the number the cell already
// reports, extra_values are the repeated measurements of the same direction.
void diag_record_repeat(int row, int column, int processor_a, int processor_b,
                        bool reverse, float value_ns,
                        const std::vector<float>& extra_values,
                        long long elapsed_ms, const std::string& skip) {
    DiagRepeatRecord record;
    record.row = row;
    record.column = column;
    record.processor_a = processor_a;
    record.processor_b = processor_b;
    record.reverse = reverse;
    record.value_ns = value_ns;
    record.elapsed_ms = elapsed_ms;
    record.skip = skip;
    if (!std::isnan(value_ns)) {
        record.repeat_values.push_back(value_ns);
    }
    for (float value : extra_values) {
        if (!std::isnan(value)) {
            record.repeat_values.push_back(value);
        }
    }
    record.repeats = static_cast<int>(record.repeat_values.size());
    record.rounds = record.repeats;
    if (!record.repeat_values.empty()) {
        record.mean_ns = diag_sample_mean(record.repeat_values);
        record.median_ns = diag_sample_median(record.repeat_values);
        float lowest = record.repeat_values[0];
        float highest = record.repeat_values[0];
        for (float value : record.repeat_values) {
            lowest = std::min(lowest, value);
            highest = std::max(highest, value);
        }
        record.min_ns = lowest;
        record.max_ns = highest;
        record.stddev_ns =
            diag_sample_stddev(record.repeat_values, record.mean_ns);
    }
    std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
    g_diag_repeats.push_back(record);
}

void diag_reset_extras() {
    std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
    g_diag_repeats.clear();
    g_diag_same_core.clear();
    g_diag_env_samples.clear();
    g_diag_affinity_check = "null";
    g_diag_aff_entries.clear();
    g_diag_env_error_items.clear();
    g_diag_peak_thermal_c.store(-1.0, std::memory_order_relaxed);
    g_diag_peak_batt_c.store(-1.0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_diag_freq_mutex);
        for (int cpu = 0; cpu < 256; ++cpu) {
            g_diag_freq_min_khz[cpu] = 0;
            g_diag_freq_max_khz[cpu] = 0;
        }
    }
    g_diag_repeat_used_ms.store(0, std::memory_order_relaxed);
}

bool run_thread_pairs(std::uint64_t iterations, std::uint64_t runs,
                      bool owned_mode, std::vector<ThreadPairResult>* results) {
    g_shared.thread_done.store(0, std::memory_order_release);

    int total = 0;
    for (const CoreBinding& binding : g_core_bindings) {
        int siblings[8] = {};
        if (read_smt_siblings(binding.physical, siblings, 8) >= 2) {
            ++total;
        }
    }
    g_shared.thread_total.store(total, std::memory_order_release);

    for (const CoreBinding& binding : g_core_bindings) {
        if (abort_requested()) {
            return false;
        }
        int siblings[8] = {};
        const int count = read_smt_siblings(binding.physical, siblings, 8);
        if (count < 2) {
            continue;
        }
        const int first = siblings[0];
        const int second = siblings[1];
        const int group_mask = -100 - first;
        float best = std::numeric_limits<float>::quiet_NaN();
        const std::uint64_t pair_iters =
            std::min<std::uint64_t>(iterations, 200000);
        // Interactive QoS pulls small/mid cores up to the big cluster, which is
        // exactly the migration that breaks the CPU 3/4 sibling pair; the
        // matrix already measures those cores fine at default QoS.  Only the
        // reserved prime core needs the interactive boost to be reachable.
        const bool pair_qos =
            cpu_topology().is_prime_physical(binding.physical);
        for (int attempt = 0; attempt < 10 && std::isnan(best); ++attempt) {
            RetryWasteTimer pair_waste;
            PairOutcome outcome =
                run_pair(binding.physical, binding.physical, group_mask, group_mask,
                         pair_iters, 1, owned_mode, first, second, pair_qos, true);
            if (outcome.aborted) {
                return false;
            }
            if (outcome.affinity_ok && !std::isnan(outcome.latency_ns)) {
                best = outcome.latency_ns;
            }
        }
        // If the exact-sibling pin is rejected, let both workers share the
        // group mask and keep the attempt only when they land on different
        // hardware threads of the same physical core.
        for (int attempt = 0; attempt < 10 && std::isnan(best); ++attempt) {
            RetryWasteTimer pair_waste;
            PairOutcome outcome =
                run_pair(binding.physical, binding.physical, group_mask, group_mask,
                         pair_iters, 1, owned_mode, -1, -1, pair_qos, true, true,
                         false, -1, -1, true);
            if (outcome.aborted) {
                return false;
            }
            if (outcome.affinity_ok && !std::isnan(outcome.latency_ns)) {
                best = outcome.latency_ns;
            }
        }
        ThreadPairResult result;
        result.first = first;
        result.second = second;
        // task-270: same-core SMT pair is a final value too.
        result.latency_ns = cl_quant_ns(best);
        results->push_back(result);
        g_shared.thread_done.fetch_add(1, std::memory_order_acq_rel);
    }
    return true;
}

// task-191: same-core control.  run_pair() refuses to put both workers on one
// logical CPU (it requires two distinct hardware threads), so the honest
// self-to-self number for a physical core is the hand-off between its two SMT
// sibling threads: same L1/L2, same core, two execution contexts.  A core
// without an SMT sibling cannot be measured this way and is reported with a
// reason instead of a fabricated number.
void diag_same_core_sweep(const std::vector<int>& cpus,
                          std::uint64_t iterations, bool owned_mode) {
    if (!g_diag_enabled.load(std::memory_order_relaxed) || cpus.empty()) {
        return;
    }
    const long long sweep_start_ns = steady_now_ns();
    for (std::size_t index = 0; index < cpus.size(); ++index) {
        const int cpu = cpus[index];
        const int physical = read_physical_core_key(cpu);
        DiagSameCoreRecord record;
        record.physical = physical;
        record.cpu = cpu;
        int siblings[8] = {0};
        const int sibling_count = read_smt_siblings(physical, siblings, 8);
        if (sibling_count < 2) {
            record.reason = "no-smt-sibling";
        } else {
            const int first = siblings[0];
            const int second = siblings[1];
            record.peer = first == cpu ? second : first;
            const int group_mask = -100 - first;
            const std::uint64_t pair_iters =
                std::min<std::uint64_t>(iterations, 20000);
            std::string reason;
            for (int attempt = 0; attempt < 4; ++attempt) {
                const PairOutcome outcome =
                    run_pair(physical, physical, group_mask, group_mask,
                             pair_iters, 1, owned_mode, first, second, false,
                             true, false);
                if (outcome.aborted) {
                    reason = "aborted";
                    break;
                }
                if (outcome.affinity_ok && !std::isnan(outcome.latency_ns)) {
                    record.ns = outcome.latency_ns;
                    record.ok = true;
                    reason.clear();
                    break;
                }
                reason = outcome.na_reason.empty() ? "pin-failed"
                                                  : outcome.na_reason;
            }
            if (!record.ok) {
                record.reason = reason.empty() ? "pin-failed" : reason;
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
            g_diag_same_core.push_back(record);
        }
        if ((steady_now_ns() - sweep_start_ns) / 1000000 > 45000) {
            for (std::size_t rest = index + 1; rest < cpus.size(); ++rest) {
                DiagSameCoreRecord skipped;
                skipped.physical = read_physical_core_key(cpus[rest]);
                skipped.cpu = cpus[rest];
                skipped.reason = "budget";
                std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
                g_diag_same_core.push_back(skipped);
            }
            break;
        }
    }
    diag_timeline("same-core", "cores=" + std::to_string(cpus.size()));
}

// ---------------------------------------------------------------------------
// CSV
// ---------------------------------------------------------------------------

std::string build_csv(const std::vector<float>& matrix,
                     const std::vector<int>& cpus,
                     const std::vector<ThreadPairResult>& thread_pairs,
                     bool thread_mode) {
    const int n = static_cast<int>(cpus.size());
    std::string output;
    output.reserve(static_cast<std::size_t>(n) * (n * 12 + 8) + 16);

    char buffer[64] = {};

    output.push_back(';');
    for (int column = 0; column < n; ++column) {
        if (column != 0) {
            output.push_back(';');
        }
        std::snprintf(buffer, sizeof(buffer), thread_mode ? "Thread %d" : "Core %d",
                      cpus[column]);
        output += buffer;
    }
    output.push_back('\n');

    for (int row = 0; row < n; ++row) {
        std::snprintf(buffer, sizeof(buffer), thread_mode ? "Thread %d;" : "Core %d;",
                      cpus[row]);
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
                    // task-270: 50 / 50.25 / 50.5 / 50.75 only.
                    output += format_ns_final(value);
                }
            }
        }
        output.push_back('\n');
    }

    if (!thread_mode && !thread_pairs.empty()) {
        output += "\nSame-core SMT thread pairs (ns/op)\n";
        output += "CPU A;CPU B;Latency\n";
        for (const ThreadPairResult& pair : thread_pairs) {
            std::snprintf(buffer, sizeof(buffer), "CPU %d;CPU %d;",
                          pair.first, pair.second);
            output += buffer;
            if (std::isnan(pair.latency_ns)) {
                output += "N/A";
            } else {
                // task-270: same four shapes as the matrix above.
                output += format_ns_final(pair.latency_ns);
            }
            output.push_back('\n');
        }
    }

    return output;
}

// task-223 D3：中止时把「已经测到的部分结果」也发布出去（矩阵 + CSV），让 UI 能导出部分结果。
// 只在 abort 分支调用；正常完成路径一行不经过这里，CSV 仍由同一个 build_csv 生成，格式同源。
// 未测格在原生侧以 -1 占位，发布前统一转成 NaN，于是 CSV 里显示 N/A 而不是 -1。
void publish_partial_run(const std::vector<float>& matrix,
                         const std::vector<int>& cpus, int n, bool thread_mode) {
    if (n <= 0 ||
        matrix.size() < static_cast<std::size_t>(n) * static_cast<std::size_t>(n)) {
        return;
    }
    std::vector<float> partial = matrix;
    for (float& value : partial) {
        if (!(value > 0.0f)) {
            value = std::numeric_limits<float>::quiet_NaN();
        }
    }
    const std::vector<ThreadPairResult> no_pairs;
    std::string csv = build_csv(partial, cpus, no_pairs, thread_mode);
    std::lock_guard<std::mutex> lock(g_shared.mutex);
    g_shared.matrix = std::move(partial);
    g_shared.cpus = cpus;
    g_shared.n = n;
    g_shared.csv = std::move(csv);
}

// ---------------------------------------------------------------------------
// Matrix runner
// ---------------------------------------------------------------------------

// Background load that keeps the prime cluster online.  A parked cluster
// rewrites every affinity request for its cores to a mid core, which is the
// reason the prime SMT pair is measurable while the screen is being touched
// and N/A when a run is left alone.  The threads are deliberately unpinned: a
// pinned thread cannot be migrated onto a core that is still offline, so they
// only create demand and let the scheduler bring the cluster up.
// 0 disables the burst.  Measurements on the target device showed that the
// burst did not open the prime window (its threads kept landing on mid cores)
// and only added 40 s to a run, while the 20 s window wait below plus a
// continuously animating UI is what actually produced clean runs.  The class is
// kept because the switch is the only thing that differs between the two
// configurations and it documents what was tried.
constexpr int kPrimeBurstThreads = 0;

class PrimeBurst {
public:
    void start(int count) {
        if (count <= 0) {
            return;
        }
        threads_.reserve(static_cast<std::size_t>(count));
        for (int index = 0; index < count; ++index) {
            threads_.emplace_back([this]() {
                // Ask for the same treatment a touch-driven boost gives the
                // system: interactive QoS plus the highest nice value the
                // process is allowed to take, so the scheduler prefers to put
                // this thread on a big core instead of a mid core.
                OH_QoS_SetThreadQoS(QOS_USER_INTERACTIVE);
                setpriority(PRIO_PROCESS, 0, -20);
                volatile std::uint64_t sink = 0;
                std::uint64_t step = 1;
                int sample = 0;
                auto next_sample = std::chrono::steady_clock::now() +
                                   std::chrono::milliseconds(200);
                while (!stop_.load(std::memory_order_relaxed)) {
                    for (int i = 0; i < 8192; ++i) {
                        sink = sink * 6364136223846793005ULL + step +
                               static_cast<std::uint64_t>(i);
                    }
                    ++step;
                    if (std::chrono::steady_clock::now() >= next_sample) {
                        next_sample += std::chrono::milliseconds(300);
                        if (sample < 8) {
                            OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                         "BURSTCPU %{public}d", sched_getcpu());
                            ++sample;
                        }
                    }
                }
            });
        }
    }
    void finish() {
        stop_.store(true, std::memory_order_relaxed);
        for (std::thread& worker : threads_) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        threads_.clear();
        stop_.store(false, std::memory_order_relaxed);
    }
    ~PrimeBurst() { finish(); }

private:
    std::vector<std::thread> threads_;
    std::atomic<bool> stop_ {false};
};


// ---------------------------------------------------------------------------
// FASTKit scheduling optimization (API 26+).  Loaded at run time so the same
// HAP still starts on devices that do not ship the FASTKit library.
// ---------------------------------------------------------------------------
struct FastSchedApi {
    void* handle = nullptr;
    int (*create_builder)(void**) = nullptr;
    void (*destroy_builder)(void*) = nullptr;
    int (*set_scene_type)(void*, int) = nullptr;
    int (*set_scene_state)(void*, int) = nullptr;
    int (*set_duration_type)(void*, int) = nullptr;
    int (*set_tids)(void*, int*, unsigned) = nullptr;
    int (*build)(void*, void**) = nullptr;
    void (*destroy_config)(void*) = nullptr;
    int (*perf_hint)(const void*) = nullptr;
};

FastSchedApi& fast_sched_api() {
    static FastSchedApi api = [] {
        FastSchedApi a;
        a.handle = dlopen("libscheduling_optimization.z.so",
                          RTLD_NOW | RTLD_LOCAL);
        if (a.handle == nullptr) {
            const char* err = dlerror();
            OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                         "FASTHINT dlopen failed %{public}s",
                         err != nullptr ? err : "?");
            return a;
        }
        *(reinterpret_cast<void**>(&a.create_builder)) =
            dlsym(a.handle, "HMS_FAST_PerfHintConfigBuilder_Create");
        *(reinterpret_cast<void**>(&a.destroy_builder)) =
            dlsym(a.handle, "HMS_FAST_PerfHintConfigBuilder_Destroy");
        *(reinterpret_cast<void**>(&a.set_scene_type)) =
            dlsym(a.handle, "HMS_FAST_PerfHintConfigBuilder_SetSceneType");
        *(reinterpret_cast<void**>(&a.set_scene_state)) =
            dlsym(a.handle, "HMS_FAST_PerfHintConfigBuilder_SetSceneState");
        *(reinterpret_cast<void**>(&a.set_duration_type)) =
            dlsym(a.handle, "HMS_FAST_PerfHintConfigBuilder_SetDurationType");
        *(reinterpret_cast<void**>(&a.set_tids)) =
            dlsym(a.handle, "HMS_FAST_PerfHintConfigBuilder_SetTids");
        *(reinterpret_cast<void**>(&a.build)) =
            dlsym(a.handle, "HMS_FAST_PerfHintConfigBuilder_Build");
        *(reinterpret_cast<void**>(&a.destroy_config)) =
            dlsym(a.handle, "HMS_FAST_PerfHintConfig_Destroy");
        *(reinterpret_cast<void**>(&a.perf_hint)) =
            dlsym(a.handle, "HMS_FAST_SchedulingOptimization_PerfHint");
        return a;
    }();
    return api;
}

// scene: 7 = ANIMATION, state: 1 = BEGIN / 0 = END, duration: 1 = SHORT,
// 2 = MEDIUM, 3 = LONG.  Returns the FASTKit error code, or a negative local
// error when the library or one of its symbols is missing.
int fast_sched_hint(int scene, int state, int duration, const int* tids,
                    int tid_count) {
    FastSchedApi& api = fast_sched_api();
    if (api.perf_hint == nullptr || api.create_builder == nullptr ||
        api.build == nullptr) {
        return -1000;
    }
    void* builder = nullptr;
    int rc = api.create_builder(&builder);
    if (rc != 0 || builder == nullptr) {
        return rc == 0 ? -1001 : rc;
    }
    if (api.set_scene_type != nullptr) {
        api.set_scene_type(builder, scene);
    }
    if (api.set_scene_state != nullptr) {
        api.set_scene_state(builder, state);
    }
    if (api.set_duration_type != nullptr) {
        api.set_duration_type(builder, duration);
    }
    if (tids != nullptr && tid_count > 0 && api.set_tids != nullptr) {
        api.set_tids(builder, const_cast<int*>(tids),
                     static_cast<unsigned>(tid_count));
    }
    void* config = nullptr;
    rc = api.build(builder, &config);
    if (api.destroy_builder != nullptr) {
        api.destroy_builder(builder);
    }
    if (rc != 0 || config == nullptr) {
        return rc == 0 ? -1002 : rc;
    }
    const int hint_rc =
        api.perf_hint != nullptr ? api.perf_hint(config) : -1003;
    if (api.destroy_config != nullptr) {
        api.destroy_config(config);
    }
    return hint_rc;
}

// Reports the whole matrix run as a performance-sensitive scene for as long
// as it lasts.  RAII so every exit path ends the hint.
struct FastHintScope {
    int scene;
    int duration;
    int tid;
    bool active = false;
    FastHintScope(int scene_type, int duration_type)
        : scene(scene_type),
          duration(duration_type),
          tid(static_cast<int>(gettid())) {
        const int rc = fast_sched_hint(scene, 1, duration, &tid, 1);
        active = rc == 0;
        OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                     "FASTHINT begin scene=%{public}d dur=%{public}d rc=%{public}d tid=%{public}d",
                     scene, duration, rc, tid);
    }
    ~FastHintScope() {
        if (!active) {
            return;
        }
        const int rc = fast_sched_hint(scene, 0, duration, &tid, 1);
        OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                     "FASTHINT end scene=%{public}d rc=%{public}d", scene,
                     rc);
    }
};

void run_matrix(const std::vector<int>& cpus, const std::vector<int>& masks,
                std::uint64_t iterations, std::uint64_t runs, bool owned_mode,
                bool thread_mode) {
    const int n = static_cast<int>(cpus.size());
    // -1.0f marks "not measured yet" so the per-cell minimum (and the recovery
    // sweep) can tell a fresh cell from a real 0; the diagonal is restored to
    // 0.0f at the end.
    std::vector<float> matrix(static_cast<std::size_t>(n) * n, -1.0f);
    const int total_pairs = n * n - n;
    // task-270 (user decision, 2026-12-13): ONE pass over the pair order.
    // The old layout ran the same pair order twice and kept the per-cell
    // minimum - that is the "2 遍取低" the user asked to drop.  pair_order
    // holds the i<j triangles and one visit measures BOTH directions, so one
    // pass yields exactly n*(n-1) measurements: every ordered pair measured
    // once, each direction kept on its own (never averaged, never mirrored).
    // pass_pass counts those two directions per visit, which is why the total
    // below is total_pairs and not total_pairs * 2.
    // Progress stays strictly increasing so the ArkUI poller keeps refreshing
    // (it ignores non-increasing done).
    const int pass_total = total_pairs;
    g_shared.total.store(pass_total, std::memory_order_relaxed);
    g_shared.done.store(0, std::memory_order_relaxed);
    // Retry-waste budget (P0-3 rework).  Reset per run: the counter describes
    // this run only.  Nothing below can forfeit a cell - an exhausted budget
    // only stops further retries of a direction, and that direction is then
    // reported as N/A instead of being retried forever.
    g_retry_waste_ns.store(0, std::memory_order_relaxed);
    // Process-wide latches describe one run, never the process lifetime (P0-2).
    // All three used to be set-only: one run that crossed the retry-waste
    // threshold left every later run frugal (8 attempts / 700 ms instead of
    // 24 / 2.5 s), one high clock reading raised that CPU's peak for good so
    // the 90% gate then dropped every round of the next run, and the soft
    // accept counter reported a cumulative history in this run's quality
    // string.
    g_frugal_mode.store(false, std::memory_order_relaxed);
    g_pin_soft_accepts.store(0, std::memory_order_relaxed);
    for (int cpu = 0; cpu < SharedState::kClockMaxCpu; ++cpu) {
        g_shared.clock_core_peak_mhz[cpu].store(0, std::memory_order_relaxed);
    }
    g_shared.clock_peak_mhz.store(0.0f, std::memory_order_relaxed);
    g_shared.recovery_failed_cells.store(0, std::memory_order_relaxed);
    g_shared.pin_landing_mismatch_cells.store(0, std::memory_order_relaxed);
    g_shared.pin_mask_rejected_cells.store(0, std::memory_order_relaxed);
    g_shared.pin_conflict_cells.store(0, std::memory_order_relaxed);
    g_pair_calls.store(0, std::memory_order_relaxed);
    g_smt_collisions.store(0, std::memory_order_relaxed);
    clear_final_conflicts();
    // P9-B: the run window starts here, so setup (counter clears, warmup,
    // topology probes, pair-order build) is part of elapsedMs and has its own
    // stage field.  Every stage counter describes this run only.
    const long long diag_run_t0_ns = steady_now_ns();
    g_diag_stage_setup_ms.store(0, std::memory_order_relaxed);
    g_diag_stage_pin_wait_ms.store(0, std::memory_order_relaxed);
    g_diag_stage_measure_ms.store(0, std::memory_order_relaxed);
    g_diag_stage_recovery_ms.store(0, std::memory_order_relaxed);
    g_diag_stage_slow_plateau_ms.store(0, std::memory_order_relaxed);
    g_diag_stage_cooldown_ms.store(0, std::memory_order_relaxed);
    g_diag_stage_other_ms.store(0, std::memory_order_relaxed);
    g_diag_clock_peak_mhz.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_diag_mutex);
        g_diag_na_source = 0;
        g_diag_cells.clear();
        g_diag_timeline.clear();
        g_diag_mode = thread_mode ? "thread" : "core";
        g_diag_n = n;
        g_diag_iterations = static_cast<long long>(iterations);
        g_diag_runs = static_cast<long long>(runs);
        g_diag_started_ms = diag_run_t0_ns / 1000000;
        g_diag_ended_ms = 0;
        g_diag_aborted = false;
        g_diag_ran = true;
    }
    diag_timeline("run-start", "pairs=" + std::to_string(total_pairs));
    // Budget/quality counters describe this run, not a cumulative history.
    g_shared.budget_skips.store(0, std::memory_order_relaxed);
    g_shared.quality_flags.store(0, std::memory_order_relaxed);
    g_shared.na_cells.store(0, std::memory_order_relaxed);
    g_shared.single_side_na.store(0, std::memory_order_relaxed);
    g_shared.both_side_na.store(0, std::memory_order_relaxed);
    g_shared.thin_cells.store(0, std::memory_order_relaxed);
    g_shared.relaxed_cells.store(0, std::memory_order_relaxed);
    g_shared.very_low_cells.store(0, std::memory_order_relaxed);
    g_shared.pin_failed_cells.store(0, std::memory_order_relaxed);
    g_shared.clock_dips.store(0, std::memory_order_relaxed);
    g_shared.discarded_rounds.store(0, std::memory_order_relaxed);
    // Task-128: the clock soft-accept counter describes this run, not the
    // process lifetime, so it is cleared with the other per-run clock state.
    g_shared.clock_soft_accepts.store(0, std::memory_order_relaxed);
    g_shared.violations.store(0, std::memory_order_relaxed);
    g_shared.kept_rounds.store(0, std::memory_order_relaxed);
    g_shared.clock_mhz_sum.store(0, std::memory_order_relaxed);
    g_shared.clock_mhz_count.store(0, std::memory_order_relaxed);
    g_shared.clock_kept_mean_mhz.store(0.0f, std::memory_order_relaxed);

    int pass_pass = 0;
    bool aborted = false;
    // Wall-clock backstop (P1-5): measured from the start of the matrix so the
    // 600 s covers the whole run, not just the pair loops.
    const long long run_started_ns = steady_now_ns();
    bool backstop_hit = false;
    // Whole-run FASTKit performance scene: last-resort, in-app way to keep
    // the prime cluster reachable without any touch interaction.
    FastHintScope fast_hint(7 /* ANIMATION */, 3 /* LONG */);
    // Cold start: the prime core is parked for the first seconds after the
    // app launches, and a pin attempt against a parked core is silently
    // rewritten to a mid core - that is the N/A the user saw when the test
    // was started right after the app opened, and the reason swiping the
    // screen (which wakes the cluster) made it go away.  Wake every logical
    // CPU on purpose with a short pinned spin before the first pair instead of
    // relying on a touch that may never come.
    {
        std::vector<std::thread> warmup;
        warmup.reserve(static_cast<std::size_t>(n));
        for (int index = 0; index < n; ++index) {
            const int mask = thread_mode ? group_mask_for_cpu(cpus[index])
                                         : masks[index];
            warmup.emplace_back([mask]() {
                if (!pin_current_thread(mask, -1, 4, false).ok) {
                    return;
                }
                volatile std::uint64_t sink = 0;
                const auto until = std::chrono::steady_clock::now() +
                                   std::chrono::milliseconds(300);
                while (std::chrono::steady_clock::now() < until) {
                    for (int i = 0; i < 2048; ++i) {
                        sink = sink * 6364136223846793005ULL +
                               static_cast<std::uint64_t>(i);
                    }
                }
            });
        }
        for (std::thread& worker : warmup) {
            worker.join();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // Measure every pair touching the parked core first, while discovery has
    // just kept it awake, instead of last.
    std::vector<std::pair<int, int>> pair_order;
    pair_order.reserve(static_cast<std::size_t>(total_pairs));
    // One run of a pair already measures the round trip in both directions
    // and divides the elapsed time by two.  The old loop measured the
    // transpose as a second, independent pair and then averaged the two;
    // that duplicated every p7 retry for no accuracy gain.  Since 1.3.0 every
    // ordered pair (i, j) is measured and recorded on its own: matrix[i][j]
    // and matrix[j][i] are two independent measurements and are neither
    // averaged nor copied into each other.
    for (int row = 0; row < n; ++row) {
        for (int column = row + 1; column < n; ++column) {
            pair_order.emplace_back(row, column);
        }
    }
    const int parked_core = n - 1;
    const auto is_prime_index = [&](int index) {
        return thread_mode ? cpu_topology().is_prime_thread(cpus[index])
                           : cpu_topology().is_prime_physical(cpus[index]);
    };
    const auto parked_index = [&](int index) { return is_prime_index(index); };
    if (n >= 2) {
        std::stable_sort(pair_order.begin(), pair_order.end(),
                         [&parked_index](const std::pair<int, int>& first,
                                         const std::pair<int, int>& second) {
                             const bool first_parked =
                                 parked_index(first.first) || parked_index(first.second);
                             const bool second_parked =
                                 parked_index(second.first) || parked_index(second.second);
                             return first_parked && !second_parked;
                         });
    }
    // task-191: diagnose-only pre-flight - prove every core in this run can
    // actually be pinned (sched_setaffinity + read-back, errno reported), and
    // start the 5 s environment sampler.  Both are no-ops when diag is off.
    if (g_diag_enabled.load(std::memory_order_relaxed)) {
        g_diag_affinity_check = diag_affinity_selfcheck_json(cpus);
        diag_timeline("affinity-selfcheck", "cores=" + std::to_string(n));
        diag_env_sampler_start();
    }
    // P9-B: setup ends when the pair loop opens.
    const long long diag_loop_start_ns = steady_now_ns();
    {
        const long long diag_setup_ms =
            (diag_loop_start_ns - diag_run_t0_ns) / 1000000;
        g_diag_stage_setup_ms.store(diag_setup_ms, std::memory_order_relaxed);
        diag_timeline("phase-setup", "ms=" + std::to_string(diag_setup_ms));
    }
    try {
        // task-270: one round ("测一轮"), see pass_total above.
        for (int pass = 0; pass < 1 && !aborted; ++pass) {
        for (const std::pair<int, int>& pair_index : pair_order) {
            const int row = pair_index.first;
            const int column = pair_index.second;
            if (abort_requested()) {
                aborted = true;
                break;
            }
            if (wall_clock_backstop_hit(run_started_ns)) {
                // End this pass gracefully: every cell that was not measured
                // keeps the -1.0f sentinel and is reported as N/A instead of
                // the run hanging on a device that never opens a window.
                backstop_hit = true;
                g_shared.quality_flags.fetch_or(kQualityBudget,
                                                std::memory_order_relaxed);
                break;
            }
            // No cell is ever forfeited up front: the retry-waste budget only
            // stops retries inside one direction (see within_budget below), so
            // every pair is still measured at least once.  A slow but healthy
            // device therefore completes its whole matrix no matter how long
            // the run takes; only a pathological one gives up on retries, and
            // that shows up as N/A with reason "retry-waste-budget".
            // Thread mode distinguishes two cases.  SMT siblings of one
            // physical core must be pinned exactly, because that is the only
            // way to measure a same-core thread pair.  For two different
            // physical cores only the core identity matters: use the whole SMT
            // group as the affinity set so the scheduler can use either
            // sibling.  This fills the full 9x9 thread matrix instead of
            // leaving every T3/T4/T5/T6/T7/T8 cross pair N/A.
            // The worker identity is the canonical physical-core key, not the
            // logical thread number: landing_matches() compares against that
            // key.  Passing T6 (=6) or T8 (=8) directly made every landing on
            // their sibling (5 or 7) look like a failed pin.
            const int physical_row = read_physical_core_key(cpus[row]);
            const int physical_column = read_physical_core_key(cpus[column]);
            const bool same_physical = physical_row == physical_column;
            std::uint64_t pair_runs = runs;
            std::uint64_t pair_iters = iterations;
            int exact1 = -1;
            int exact2 = -1;
            int pair_mask1 = masks[row];
            int pair_mask2 = masks[column];
            bool pair_qos = false;
            bool pair_patient = false;
            bool pair_group = false;
            const int group_mask1 = group_mask_for_cpu(cpus[row]);
            const int group_mask2 = group_mask_for_cpu(cpus[column]);
            if (thread_mode) {
                pair_patient = true;
                // Keep every benchmark worker at the highest application QoS.
                // The vendor scheduler migrates default-QoS threads off mid
                // cores under load, which is what made T4/T5 return N/A.
                pair_qos = true;
                if (same_physical) {
                    // Same-core SMT siblings (P6-C).  An exact logical-CPU
                    // pin is what the mid-cluster pairs can honour, but the
                    // vendor scheduler rewrites a single-CPU mask on the
                    // prime core: it parks the whole prime cluster and
                    // redirects the affinity request to a mid core, so
                    // "landing == CPU 7" never came true and the prime pair
                    // (7,8) was the last N/A cell (forward:
                    // pin-mask-rejected after 12183 ms of window waiting,
                    // while (3,4)/(5,6) measured normally).  A prime
                    // same-core pair therefore asks for the whole SMT group
                    // and lets the per-round landing rule require two
                    // distinct siblings of that one physical core
                    // (run_pair sibling_pair mode): still a same-core SMT
                    // hand-off, without demanding a logical CPU the kernel
                    // refuses to expose.
                    const bool prime_smt =
                        cpu_topology().is_prime_physical(physical_row);
                    pair_group = prime_smt;
                    exact1 = prime_smt ? -1 : cpus[row];
                    exact2 = prime_smt ? -1 : cpus[column];
                    pair_mask1 = prime_smt ? group_mask1 : cpus[row];
                    pair_mask2 = prime_smt ? group_mask2 : cpus[column];
                    pair_runs = kSamplesPerDirection;
                    pair_iters = std::min<std::uint64_t>(
                        iterations,
                        cpu_topology().is_prime_physical(physical_row)
                            ? kPrimeIterations
                            : kSiblingIterations);
                } else {
                    // Cross-core thread pairs accept either sibling of the
                    // physical core.  Forcing one exact logical CPU was tried
                    // and rejected: the vendor scheduler rewrites one-CPU masks
                    // on the mid and prime cores, which dropped 60% of the
                    // rounds and doubled the run time without making the
                    // numbers more stable.  The landing is recorded per round
                    // instead, and the estimate only uses rounds that landed on
                    // the same pair of CPUs (see landing_estimate below).
                    pair_group = true;
                    pair_mask1 = group_mask1;
                    pair_mask2 = group_mask2;
                    pair_runs = kSamplesPerDirection;
                    pair_iters = std::min<std::uint64_t>(iterations,
                                                         kCrossIterations);
                }
            }
            // Both halves of the matrix are measured, in both directions.
            //
            // A bounce round trip hands one cache line back and forth, so it is
            // tempting to measure row->column once and copy the number into
            // column->row.  That is what this runner used to do, and it hides a
            // real asymmetry: the thread that issues the first exchange runs the
            // critical path while the other one is only reacting.  The original
            // Windows tool measured every ordered pair separately; this does the
            // same, so the upper-right and lower-left triangles are two
            // independent samples that agree to a few percent instead of being
            // one value printed twice.
            const bool prime_pair =
                cpu_topology().is_prime_physical(physical_row) ||
                cpu_topology().is_prime_physical(physical_column);
            const int retry_limit =
                thread_mode
                    ? (same_physical ? (prime_pair ? 40 : 20)
                                     : (prime_pair ? 40 : 8))
                    : (is_prime_index(row) ? 2 : 0);
            // Per-direction allowance (P0-3 rework 2): the retry ladders below
            // stop on this direction's own allowance only.  Before this change
            // one unpinnable pair could burn the 90 s run-wide waste budget and
            // every cell behind it then failed its first probe and was reported
            // as a budget skip - 72 of 72 cells on the device.  The initial
            // run_pair() is never charged to the allowance, so every direction
            // is still measured at least once.
            DirectionAllowance allowance;
            const auto within_budget = [&allowance]() {
                ++allowance.attempts_used;
                return allowance.allows_retry();
            };
            // Same-core prime pair: the whole prime cluster is parked while the
            // system thinks nothing is happening, and a parked cluster rewrites
            // every affinity request to a mid core - that is why the pair is
            // measurable while the screen is being touched and N/A when the run
            // is left alone.  The unpinned spinner burst that was supposed to
            // generate the missing load is compiled out (kPrimeBurstThreads ==
            // 0), and its 400 ms pause was pure wall clock: start(0) launches no
            // thread, so every same-core prime pair paid 0.4 s for nothing.
            PrimeBurst burst;
            const auto measure_direction = [&](bool reverse) {
                const int proc_a = reverse ? physical_column : physical_row;
                const int proc_b = reverse ? physical_row : physical_column;
                const int mask_a = reverse ? pair_mask2 : pair_mask1;
                const int mask_b = reverse ? pair_mask1 : pair_mask2;
                const int exact_a = reverse ? exact2 : exact1;
                const int exact_b = reverse ? exact1 : exact2;
                const int group_a = reverse ? group_mask2 : group_mask1;
                const int group_b = reverse ? group_mask1 : group_mask2;
                const auto direction_start =
                    std::chrono::steady_clock::now();
                const long long direction_waste0 = retry_waste_ms();
                const int pair_calls0 =
                    g_pair_calls.load(std::memory_order_relaxed);
                const int collisions0 =
                    g_smt_collisions.load(std::memory_order_relaxed);
                long long window_wait_ms = 0;
                int coarse_steps = 0;
                // Task-128 regression analysis (two builds on the same two
                // phones): the old build measured 144/144 cells (AL10U 48.7 s,
                // N/A=0) with desired_a/desired_b hard-wired to -1; the build
                // that filtered each round on the labelled logical CPU turned
                // that into 208.58 s / N/A=55 (AL10U) and 206.58 s / N/A=54
                // (AL00U, which already had 54 before), because the vendor
                // kernel widens a {CPU3,CPU4} mask to the whole cluster, so a
                // round almost never lands on the exact logical number.  The
                // -1 default is therefore restored: run_pair() now accepts
                // either sibling of the labelled core (and, in group mode, a
                // different core of the labelled cluster) and rejects only a
                // landing outside the cluster.  No per-logical-CPU filter.
                const int desired_a = -1;
                const int desired_b = -1;
                PairOutcome result =
                    run_pair(proc_a, proc_b, mask_a, mask_b, pair_iters,
                             pair_runs, owned_mode, exact_a, exact_b, pair_qos,
                             pair_patient, pair_group, false, desired_a,
                             desired_b);
                // The prime core is reachable only in stochastic windows; a
                // handful of patient retries turns that into a reliable pin
                // without changing what is measured.
                for (int retry = 0;
                     retry < retry_limit && !result.aborted &&
                     !result.affinity_ok && !result.pin_landing_mismatch &&
                     within_budget();
                     ++retry) {
                    RetryWasteTimer ladder_waste;
                    // Spacing the attempts a little further apart gives the
                    // vendor scheduler time to reopen a window instead of
                    // hammering the same closed one 40 times in a row.  The gap
                    // only has to outlast the scheduler's own rewrite period:
                    // 4 ms reopens the window as reliably as the 20 ms used
                    // before, and it keeps a stalled pair short.
                    std::this_thread::sleep_for(std::chrono::milliseconds(
                        same_physical ? 4 : 2));
                    result = run_pair(proc_a, proc_b, mask_a, mask_b, pair_iters,
                                      pair_runs, owned_mode, exact_a, exact_b,
                                      pair_qos, pair_patient, pair_group,
                                      thread_mode && !same_physical &&
                                          (retry & 1) != 0,
                                      desired_a, desired_b,
                                      same_physical && retry >= 4);
                }
                // P1-10: a coarse clock leaves every round on a lattice and the
                // minimum then reports a lattice point.  The window value is
                // (ticks) / (2 * iterations), so doubling the exchange count
                // halves the resolution step and costs exchange time only -
                // no extra pin, no extra window.  Bounded by the run deadline,
                // the per-direction budget and a hard cap, and only a coarse
                // result ever pays for it.
                for (int step = 0;
                     step < kAdaptiveMaxSteps && result.affinity_ok &&
                     pair_iters < kAdaptiveMaxIterations && within_budget() &&
                     coarse_clock_result(result);
                     ++step) {
                    RetryWasteTimer ladder_waste;
                    ++coarse_steps;
                    pair_iters = std::min<std::uint64_t>(kAdaptiveMaxIterations,
                                                        pair_iters * 2);
                    OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                 "PAIRCOARSE p1=%{public}d p2=%{public}d iters=%{public}d step=%{public}d quantum=%{public}.3f lat=%{public}.1f",
                                 proc_a, proc_b, static_cast<int>(pair_iters),
                                 step, static_cast<double>(result.quantum_ns),
                                 static_cast<double>(result.latency_ns));
                    const PairOutcome finer =
                        run_pair(proc_a, proc_b, mask_a, mask_b, pair_iters,
                                 pair_runs, owned_mode, exact_a, exact_b,
                                 pair_qos, pair_patient, pair_group,
                                 (step & 1) != 0, desired_a, desired_b);
                    if (finer.aborted) {
                        return finer;
                    }
                    if (!finer.affinity_ok || std::isnan(finer.latency_ns)) {
                        continue;
                    }
                    // Keep the faster window, exactly like the slow-plateau
                    // loop: the estimate is the minimum over windows.
                    if (finer.latency_ns < result.latency_ns) {
                        result = finer;
                    } else {
                        result.quantum_ns = finer.quantum_ns;
                        result.levels = finer.levels;
                    }
                }
                // Last-resort exact pin for the prime core.  The group mask
                // above lets the vendor scheduler use either SMT sibling, but
                // on some launches the scheduler rewrites the whole group mask
                // to a mid core and the pair is lost.  Pinning the two named
                // logical CPUs directly is narrower and only attempted after
                // every group mask has failed, so it cannot slow down the
                // normal path.
                if (thread_mode && !same_physical && prime_pair &&
                    !result.affinity_ok &&
                    !result.pin_landing_mismatch) {
                    const int thread_a = reverse ? cpus[column] : cpus[row];
                    const int thread_b = reverse ? cpus[row] : cpus[column];
                    for (int retry = 0;
                         retry < 24 && !result.aborted && !result.affinity_ok &&
                         !result.pin_landing_mismatch && within_budget();
                         ++retry) {
                        RetryWasteTimer ladder_waste;
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(4));
                        result = run_pair(proc_a, proc_b, thread_a, thread_b,
                                          pair_iters, pair_runs, owned_mode,
                                          thread_a, thread_b, pair_qos, true,
                                          false, (retry & 1) != 0, -1, -1,
                                          true);
                    }
                    if (result.affinity_ok) {
                        OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                     "PAIREXACT p1=%{public}d p2=%{public}d lat=%{public}.1f",
                                     proc_a, proc_b,
                                     static_cast<double>(result.latency_ns));
                    }
                }
                // Slow-plateau escape for the prime core.  A window that sits
                // in the slow state for its whole length reports the slow
                // value in every round, so its own minimum is slow too and
                // neither more rounds nor a lower quantile can recover the
                // fast one.  A second, independent window can, and keeping the
                // smaller of the two is the same estimator one level up: the
                // minimum over windows instead of over rounds.  It costs one
                // more pin per direction, not more exchanges per window.
                const long long diag_slow_start_ns = steady_now_ns();
                for (int window = 0;
                     window < kPrimeExtraWindows && result.affinity_ok &&
                     prime_pair && !same_physical &&
                     result.latency_ns > slow_plateau_threshold() &&
                     within_budget();
                     ++window) {
                    RetryWasteTimer ladder_waste;
                    OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                 "PAIRSLOW p1=%{public}d p2=%{public}d win=%{public}d lat=%{public}.1f",
                                 proc_a, proc_b, window,
                                 static_cast<double>(result.latency_ns));
                    // The plateau lasts for a while on the device, not for one
                    // call: back-to-back windows land in the same state, so
                    // give the core time to leave it before asking again.
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(kSlowPlateauWaitMs));
                    const PairOutcome fresh =
                        run_pair(proc_a, proc_b, mask_a, mask_b, pair_iters,
                                 pair_runs, owned_mode, exact_a, exact_b,
                                 pair_qos, pair_patient, pair_group,
                                 (window & 1) != 0, desired_a, desired_b);
                    if (fresh.aborted) {
                        g_diag_stage_slow_plateau_ms.fetch_add(
                            (steady_now_ns() - diag_slow_start_ns) / 1000000,
                            std::memory_order_relaxed);
                        return fresh;
                    }
                    if (!fresh.affinity_ok || std::isnan(fresh.latency_ns)) {
                        continue;
                    }
                    if (fresh.latency_ns < result.latency_ns) {
                        OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                     "PAIRWINDOW p1=%{public}d p2=%{public}d first=%{public}.1f second=%{public}.1f",
                                     proc_a, proc_b,
                                     static_cast<double>(result.latency_ns),
                                     static_cast<double>(fresh.latency_ns));
                        result = fresh;
                    }
                }
                g_diag_stage_slow_plateau_ms.fetch_add(
                    (steady_now_ns() - diag_slow_start_ns) / 1000000,
                    std::memory_order_relaxed);
                if (result.affinity_ok && prime_pair && !same_physical &&
                    result.latency_ns > slow_plateau_threshold()) {
                    // The pair paid every fresh window and still sits in the
                    // slow plateau; record it so a run is not silently
                    // reported as if every cell found its fast state.
                    g_shared.quality_flags.fetch_or(kQualitySlowCell,
                                                    std::memory_order_relaxed);
                }
                // Exact-pin fallback: the vendor scheduler rewrites a one-CPU
                // mask on some threads (always the sibling of a prime core).
                // The group mask is still a valid measurement when the two
                // workers land on two different hardware threads, so use it
                // rather than reporting N/A - but log it, because such a cell
                // may describe the sibling instead of the labelled thread.
                if (thread_mode && same_physical && !result.affinity_ok) {
                    // P8-C phase 1 (deterministic): split the two threads onto
                    // the two siblings of the physical core.  The affinity set
                    // stays the SMT group - a single-CPU mask on a prime core is
                    // the shape the vendor kernel rewrites to a mid core - and
                    // the exact logical CPU is passed as the *expected* landing,
                    // so run_pair requires one thread per sibling before it
                    // measures.  This is the same shape the standalone SMT-pair
                    // measurement already completes on this kernel, and it only
                    // runs for the pairs that normally ask for the group mask
                    // (exact_a < 0), never for the mid-cluster siblings that
                    // already pin exactly.
                    if (exact_a < 0 && !result.pin_landing_mismatch) {
                        const int smt_a = reverse ? cpus[column] : cpus[row];
                        const int smt_b = reverse ? cpus[row] : cpus[column];
                        for (int retry = 0;
                             retry < 8 && !result.affinity_ok &&
                             !result.pin_landing_mismatch && within_budget();
                             ++retry) {
                            RetryWasteTimer ladder_waste;
                            std::this_thread::sleep_for(
                                std::chrono::milliseconds(3));
                            result = run_pair(proc_a, proc_b, group_a, group_b,
                                              pair_iters, pair_runs, owned_mode,
                                              smt_a, smt_b, pair_qos, true,
                                              false, false, -1, -1, true);
                            OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                         "SMTTRY p1=%{public}d p2=%{public}d req=%{public}d/%{public}d exact=%{public}d/%{public}d ok=%{public}d l1=%{public}d l2=%{public}d conflict=%{public}d tries=%{public}d wall=%{public}d",
                                         proc_a, proc_b, group_a, group_b,
                                         smt_a, smt_b,
                                         result.affinity_ok ? 1 : 0,
                                         result.landed_a, result.landed_b,
                                         result.landing_conflict ? 1 : 0,
                                         result.pin_attempts,
                                         static_cast<int>(result.wall_ms));
                        }
                    }
                    // First keep asking for the two exact logical CPUs, only
                    // with the group mask so the vendor scheduler has more room
                    // to accept it.  A swapped landing would measure the other
                    // direction, so it is not good enough yet.
                    for (int retry = 0;
                         retry < 30 && !result.affinity_ok && !result.pin_landing_mismatch && within_budget();
                         ++retry) {
                        RetryWasteTimer ladder_waste;
                        std::this_thread::sleep_for(std::chrono::milliseconds(3));
                        // Three request shapes, ten attempts each: both workers
                        // on the SMT group, worker A locked to its exact CPU
                        // with B left free, and the mirror image.  A plain
                        // group/group request is collapsed onto a single
                        // sibling often enough that the prime pair - the only
                        // pair that needs both siblings at once - ended up N/A;
                        // locking one side leaves the other sibling as the only
                        // legal landing for the free worker.
                        const bool lock_a = exact_a >= 0 && retry >= 10 && retry < 20;
                        const bool lock_b = exact_b >= 0 && retry >= 20;
                        result = run_pair(proc_a, proc_b,
                                          lock_a ? exact_a : group_a,
                                          lock_b ? exact_b : group_b, pair_iters,
                                          pair_runs, owned_mode, exact_a, exact_b,
                                          pair_qos, pair_patient, true,
                                          (retry & 1) != 0, -1, -1, true);
                    }
                    if (result.affinity_ok) {
                        OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                     "PAIRFALLBACK p1=%{public}d p2=%{public}d exact=%{public}d/%{public}d lat=%{public}.1f",
                                     proc_a, proc_b, exact_a, exact_b,
                                     static_cast<double>(result.latency_ns));
                    } else {
                        // Last resort: accept either order and log it, so the
                        // cell is filled instead of reported as N/A.  Only the
                        // same physical core is involved, so the number still
                        // describes the labelled thread pair.
                        for (int retry = 0;
                             retry < 20 && !result.affinity_ok && !result.pin_landing_mismatch &&
                             within_budget();
                             ++retry) {
                            RetryWasteTimer ladder_waste;
                            std::this_thread::sleep_for(
                                std::chrono::milliseconds(3));
                            result = run_pair(proc_a, proc_b, group_a, group_b,
                                              pair_iters, pair_runs, owned_mode,
                                              -1, -1, pair_qos, pair_patient,
                                              true, (retry & 1) != 0,
                                              -1, -1, true);
                        }
                        if (result.affinity_ok) {
                            OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                         "PAIRSWAP p1=%{public}d p2=%{public}d exact=%{public}d/%{public}d lat=%{public}.1f",
                                         proc_a, proc_b, exact_a, exact_b,
                                         static_cast<double>(result.latency_ns));
                        }
                    }
                }
                // Window wait for the prime core.  A one-CPU or group mask
                // for the prime core is honoured only inside short scheduler
                // windows, and on this platform those windows open on a
                // second-scale rhythm, not on the millisecond rhythm the
                // ladders above probe.  Exhausting a 4 s budget in 3 ms steps
                // therefore ends in N/A even though the pair becomes reachable
                // a moment later; the measured effect on the device is that a
                // run started and left alone loses this pair while the same
                // run finishes clean when the screen is being touched.  Wait
                // for a window here instead of declaring N/A, but cap the wait
                // so a device that never opens one still finishes.  A parked
                // cluster opens such a window on the order of once every few
                // seconds, so the wait has to be long enough to survive two or
                // three closed periods; it only applies to this one pair.
                // Every pair gets the same treatment, not just the prime one.
                // The vendor scheduler can rewrite an affinity request for any
                // core while the window is considered idle - the observed
                // failures moved between the prime core and a mid core from run
                // to run - so the wait below is generic and only its budget
                // depends on how expensive the pair is to retry.
                if (!result.affinity_ok && (thread_mode || is_prime_index(row) ||
                                            is_prime_index(column))) {
                    const auto wait_start = std::chrono::steady_clock::now();
                    // The prime SMT pair is the most expensive window to
                    // catch: on some runs it only opened after ~10 s of trying.
                    // Cross-cluster pairs that touch the prime cluster (a mid
                    // core against a prime sibling) failed the same way on a
                    // second device: their windows open on the same
                    // second-scale rhythm, an 8 s budget ran out twice in one
                    // run, and every cross-prime pair deserves the same
                    // patience.  Only pairs with no prime involvement keep the
                    // short budget so a device that never opens a window still
                    // finishes in reasonable time.
                    long wait_budget_ms =
                        (prime_pair || is_prime_index(row) ||
                         is_prime_index(column))
                            ? 12000
                            : 4000;
                    // Capped by this direction's own wait window, never by the
                    // run-wide budget: truncating it to 0 ms is what turned the
                    // rest of the matrix into N/A.  In frugal mode the window
                    // shrinks to 900 ms - a shorter attempt, not a forfeit.
                    const long long direction_left_ms = allowance.wait_left_ms();
                    if (direction_left_ms < static_cast<long long>(wait_budget_ms)) {
                        wait_budget_ms = static_cast<long>(direction_left_ms);
                    }
                    int round = 0;
                    int consecutive_conflicts = 0;
                    // task-250: this wait re-enters run_pair (a pin plus two
                    // worker starts) every 120 ms for up to 12 s.  After an
                    // abort no window can ever be accepted, so the loop used
                    // to spend the whole remaining budget re-measuring a
                    // direction that was already given up: that is the
                    // 4.2-4.4 s "stop" tail (and the doubled one in
                    // diagnostic mode).  The abort flag is the only new exit.
                    while (!result.aborted && !result.affinity_ok &&
                           !result.pin_landing_mismatch &&
                           std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - wait_start)
                                   .count() < wait_budget_ms) {
                        RetryWasteTimer ladder_waste;
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(120));
                        // Rotate the three request shapes so a window that only
                        // accepts one of them is still caught.
                        const bool lock_a = exact_a >= 0 && (round % 3) == 1;
                        const bool lock_b = exact_b >= 0 && (round % 3) == 2;
                        result = run_pair(proc_a, proc_b,
                                          lock_a ? exact_a : group_a,
                                          lock_b ? exact_b : group_b, pair_iters,
                                          pair_runs, owned_mode, exact_a, exact_b,
                                          pair_qos, true, true,
                                          (round & 1) != 0, -1, -1, true);
                        ++round;
                        // P8-D: every failed window round leaves a line.  The
                        // old loop only logged success, so a direction that
                        // ended N/A after 12 s looked as if run_pair had never
                        // been called at all.
                        if (!result.affinity_ok) {
                            consecutive_conflicts = result.landing_conflict
                                                        ? consecutive_conflicts + 1
                                                        : 0;
                            OH_LOG_Print(
                                LOG_APP, LOG_INFO, kDomain, kTag,
                                "PAIRWAITFAIL p1=%{public}d p2=%{public}d round=%{public}d wall=%{public}d tries=%{public}d l1=%{public}d l2=%{public}d conflict=%{public}d pinok=%{public}d",
                                proc_a, proc_b, round,
                                static_cast<int>(result.wall_ms),
                                result.pin_attempts, result.landed_a,
                                result.landed_b,
                                result.landing_conflict ? 1 : 0,
                                result.pin_ok ? 1 : 0);
                            // A landing conflict is a placement decision, not a
                            // closed scheduler window: waiting longer cannot
                            // separate two threads parked on one sibling.  Stop
                            // burning the budget and report the real reason.
                            if (consecutive_conflicts >= 24) {
                                OH_LOG_Print(
                                    LOG_APP, LOG_WARN, kDomain, kTag,
                                    "PAIRWAITSTOP p1=%{public}d p2=%{public}d round=%{public}d conflicts=%{public}d",
                                    proc_a, proc_b, round,
                                    consecutive_conflicts);
                                break;
                            }
                        }
                    }
                    window_wait_ms +=
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - wait_start)
                            .count();
                    if (result.affinity_ok) {
                        OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                     "PAIRWAIT p1=%{public}d p2=%{public}d rounds=%{public}d lat=%{public}.1f",
                                     proc_a, proc_b, round,
                                     static_cast<double>(result.latency_ns));
                    }
                }
                // Replication on the prime core.  This SoC has two discrete
                // states for a prime-core hand-off: the fast plateau and a
                // ~1.9x slower one.  The slow state lasts for a whole window -
                // inside such a call the median equals the minimum - so more
                // rounds cannot escape it, only a fresh call can.  A second
                // call and the smaller of the two values removes most of the
                // run-to-run swing that the T7/T8 row and column showed.
                if (false && thread_mode && !same_physical && prime_pair &&
                    result.affinity_ok) {
                    // A successful prime call closes the pin window for a
                    // while, so the second sample needs the same patient
                    // retry treatment as the first one instead of a single
                    // attempt.  Take the smaller of the two independent
                    // calls: a call that sat in the slow plateau for its
                    // whole window cannot be rescued by more rounds, only by
                    // a fresh window.
                    int repl_attempts = 0;
                    for (int retry = 0; retry < 16; ++retry) {
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(10));
                        ++repl_attempts;
                        const PairOutcome repeat =
                            run_pair(proc_a, proc_b, mask_a, mask_b, pair_iters,
                                     pair_runs, owned_mode, exact_a, exact_b,
                                     pair_qos, pair_patient, pair_group,
                                     (retry & 1) != 0);
                        if (repeat.aborted) {
                            return repeat;
                        }
                        if (!repeat.affinity_ok) {
                            continue;
                        }
                        OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                                     "PAIRREPL p1=%{public}d p2=%{public}d tries=%{public}d first=%{public}.1f second=%{public}.1f",
                                     proc_a, proc_b, repl_attempts,
                                     static_cast<double>(result.latency_ns),
                                     static_cast<double>(repeat.latency_ns));
                        if (repeat.latency_ns < result.latency_ns) {
                            result = repeat;
                        }
                        break;
                    }
                }
                // Diagnostics (cl-diag-3).  wall_ms is the whole direction
                // (measurement included); retry_waste_ms is the part of it that
                // was spent retrying, which is what the budget bounds.
                result.wall_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - direction_start)
                        .count();
                result.iterations_used = static_cast<long long>(pair_iters);
                result.coarse_steps = coarse_steps;
                result.retry_waste_ms = retry_waste_ms() - direction_waste0;
                // Task-128 tier 2 (degrade estimate).  A strict pass that kept
                // fewer than kMinKeptRounds usable rounds gets exactly one
                // relaxed pass: same estimator, no cluster requirement, 200
                // windows.  It runs inside the direction budget and the 600 s
                // wall clock backstop, so it can never turn a fast run into a
                // slow one; if it also keeps nothing, the strict outcome (and
                // its real reason code) is what gets reported.
                if (result.kept < kMinKeptRounds && !result.aborted &&
                    within_budget()) {
                    const PairOutcome relaxed =
                        run_pair(proc_a, proc_b, mask_a, mask_b, pair_iters,
                                 kRelaxedRounds, owned_mode, exact_a, exact_b,
                                 pair_qos, pair_patient, pair_group, false, -1,
                                 -1, false, true);
                    if (!relaxed.aborted && relaxed.kept > 0 &&
                        !std::isnan(relaxed.latency_ns)) {
                        g_shared.relaxed_cells.fetch_add(
                            1, std::memory_order_relaxed);
                        result = relaxed;
                        result.thin = relaxed.kept < kMinKeptRounds;
                        result.confidence = 1;
                        if (result.pin_ok) {
                            result.affinity_ok = true;
                        }
                    }
                }
                // P7 tier 3 (very-low): last fallback before a direction is
                // reported N/A.  The workers may sit on any core of their own
                // cluster (group masks, no exact CPU, no QoS) as long as the
                // landing still matches the target physical-core key; a
                // window that passes the landing filter is sampled and
                // honestly labelled confidence="very-low" in the diag JSON.
                // It is still two independent measurements: the transpose
                // direction runs its own ladder and is never borrowed.
                if (result.kept < kMinKeptRounds && !result.aborted &&
                    within_budget()) {
                    const PairOutcome very_low =
                        run_pair(proc_a, proc_b, mask_a, mask_b, pair_iters,
                                 kVeryLowRounds, owned_mode, -1, -1, false,
                                 true, true, false, -1, -1, false, true);
                    if (!very_low.aborted && very_low.kept > 0 &&
                        !std::isnan(very_low.latency_ns)) {
                        result = very_low;
                        result.thin = very_low.kept < kMinKeptRounds;
                        result.confidence = 2;
                        g_shared.very_low_cells.fetch_add(
                            1, std::memory_order_relaxed);
                        if (result.pin_ok) {
                            result.affinity_ok = true;
                        }
                    }
                }
                if (std::isnan(result.latency_ns) || !result.affinity_ok) {
                    if (result.aborted) {
                        result.na_reason = "aborted";
                    } else if (result.pin_landing_mismatch) {
                        // The readback looked right but the thread ran on
                        // another physical core (P0-B): retrying the same mask
                        // cannot fix that, and the old code burned 86 retries
                        // on it.  Counted separately so a user-exported report
                        // distinguishes it from a refused mask.
                        g_shared.pin_landing_mismatch_cells.fetch_add(
                            1, std::memory_order_relaxed);
                        result.na_reason = "pin-landing-mismatch";
                    } else if (result.landing_conflict) {
                        // P8-C: both workers pinned, but onto one hardware
                        // thread of the requested core.  Its own reason and
                        // counter, never reported as a refused mask.
                        result.na_reason = "pin-landing-conflict";
                    } else if (!result.pin_ok) {
                        g_shared.pin_mask_rejected_cells.fetch_add(
                            1, std::memory_order_relaxed);
                        result.na_reason = "pin-mask-rejected";
                    } else if (result.thin) {
                        result.na_reason = "thin";
                    } else if (desired_a >= 0 && result.kept < kMinKeptRounds) {
                        // The cell is labelled with one logical CPU and the
                        // scheduler kept landing on its SMT sibling: that is
                        // "pinned but too few usable rounds", so it is counted
                        // as a thin cell and named for its real cause instead
                        // of being reported as a pin failure (P1-3).
                        result.thin = true;
                        result.na_reason = "landing-filter";
                    } else if (allowance.attempts_used >= allowance.attempts ||
                               allowance.spent_ms() >= allowance.waste_cap_ms) {
                        // This direction spent its *own* allowance.  The schema
                        // value is kept, but it no longer means "the run budget
                        // ran out before this cell was ever tried".
                        result.na_reason = "retry-waste-budget";
                    } else {
                        result.na_reason = "pin-failed";
                    }
                }
                // P8-D: the direction's own evidence.  pair_calls proves the
                // wrapper really invoked run_pair (the old report showed
                // pinAttempts=0 after 12 s of "waiting"), windowWaitMs says how
                // much of the wall clock the window loop spent, and
                // landingsCollided how often the two workers shared one
                // hardware thread.
                result.pair_calls =
                    g_pair_calls.load(std::memory_order_relaxed) - pair_calls0;
                result.landings_collided =
                    g_smt_collisions.load(std::memory_order_relaxed) - collisions0;
                // P8-E: only a direction that *stays* conflicting is
                // counted; a later pass or the recovery sweep clears it.
                mark_final_conflict(
                    row, column, reverse,
                    !(result.affinity_ok && !std::isnan(result.latency_ns)) &&
                        result.na_reason == "pin-landing-conflict");
                result.window_wait_ms = window_wait_ms;
                g_diag_stage_pin_wait_ms.fetch_add(window_wait_ms,
                                                   std::memory_order_relaxed);
                return result;
            };

            const PairOutcome forward = measure_direction(false);
            if (forward.aborted) {
                aborted = true;
                break;
            }
            // task-270: both directions are still measured here - one visit
            // fills (row, column) and (column, row), which is what makes one
            // single pass cover all n*(n-1) ordered pairs.  What the user
            // asked to drop is the second full pass over the same order, not
            // the opposite direction.
            const PairOutcome backward = measure_direction(true);
            if (backward.aborted) {
                aborted = true;
                break;
            }
            // task-191: in diag mode each direction is measured up to three
            // times, bounded by a 60 s repeat budget, so the report can carry a
            // mean / median / min / max / stddev per direction.  The number
            // reported for the cell is still the one from the primary
            // measurement above; repeats only add evidence.
            if (g_diag_enabled.load(std::memory_order_relaxed) && pass == 0) {
                for (int which = 0; which < 2; ++which) {
                    // task-250: a repeat measured after the abort request is
                    // waste, and it was the second half of the doubled
                    // diagnostic stop latency.
                    if (abort_requested()) {
                        break;
                    }
                    const bool repeats_reverse = which == 1;
                    const long long repeat_start_ns = steady_now_ns();
                    std::vector<float> extra_values;
                    std::string repeat_skip;
                    for (int extra = 1; extra < 3; ++extra) {
                        if (g_diag_repeat_used_ms.load(std::memory_order_relaxed) >=
                            g_diag_repeat_budget_ms.load(std::memory_order_relaxed)) {
                            repeat_skip = "repeat-budget-spent";
                            break;
                        }
                        const PairOutcome repeat_outcome =
                            measure_direction(repeats_reverse);
                        if (repeat_outcome.aborted) {
                            repeat_skip = "aborted";
                            break;
                        }
                        if (repeat_outcome.affinity_ok &&
                            !std::isnan(repeat_outcome.latency_ns)) {
                            extra_values.push_back(repeat_outcome.latency_ns);
                        }
                        const long long spent_ms =
                            (steady_now_ns() - repeat_start_ns) / 1000000;
                        g_diag_repeat_used_ms.store(
                            g_diag_repeat_used_ms.load(std::memory_order_relaxed) +
                                spent_ms,
                            std::memory_order_relaxed);
                    }
                    diag_record_repeat(
                        row, column, cpus[row], cpus[column], repeats_reverse,
                        repeats_reverse ? backward.latency_ns : forward.latency_ns,
                        extra_values,
                        (steady_now_ns() - repeat_start_ns) / 1000000,
                        repeat_skip);
                }
            }
            // Result-quality telemetry (P1-7): a direction that never pinned
            // and one that pinned but kept too few rounds are different
            // failures, so they are counted separately instead of collapsing
            // into one N/A cell.
            const bool landing_conflict_direction =
                forward.na_reason == "pin-landing-conflict" ||
                backward.na_reason == "pin-landing-conflict";
            if ((!forward.affinity_ok || !backward.affinity_ok) &&
                !landing_conflict_direction) {
                if ((!forward.affinity_ok && forward.thin) ||
                    (!backward.affinity_ok && backward.thin)) {
                    g_shared.thin_cells.fetch_add(1, std::memory_order_relaxed);
                    g_shared.quality_flags.fetch_or(kQualityThin,
                                                    std::memory_order_relaxed);
                } else {
                    g_shared.pin_failed_cells.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
            burst.finish();
            // task-270: the matrix cell holds a final value, so it is
            // quantised at the moment it is produced.  build_csv(), the
            // Matrix() NAPI and the diag report's matrix section all read
            // this same array, so they cannot disagree.
            float upper = forward.affinity_ok
                              ? cl_quant_ns(forward.latency_ns)
                              : std::numeric_limits<float>::quiet_NaN();
            float lower = backward.affinity_ok
                              ? cl_quant_ns(backward.latency_ns)
                              : std::numeric_limits<float>::quiet_NaN();
            // A direction that could not be pinned simply stays N/A: only the
            // direction that worked writes its own cell, and the opposite cell
            // keeps whatever that direction measured on its own.  The two
            // triangles are independent samples, so neither is ever filled in
            // from the other.
            // P8-B: null only when neither direction produced a value; a
            // single accepted direction reports its own number (never a
            // borrowed one).
            const float value = diag_pair_value(upper, lower);
            const float prior_upper =
                matrix[static_cast<std::size_t>(row) * n + column];
            const float prior_lower =
                matrix[static_cast<std::size_t>(column) * n + row];
            // task-270: with a single pass each cell has exactly one sample, so
            // the minimum below only ever matters when the recovery sweep has
            // already filled the cell.
            matrix[static_cast<std::size_t>(row) * n + column] =
                (prior_upper >= 0.0f && upper >= 0.0f && upper < prior_upper)
                    ? upper
                    : (prior_upper >= 0.0f ? prior_upper : upper);
            matrix[static_cast<std::size_t>(column) * n + row] =
                (prior_lower >= 0.0f && lower >= 0.0f && lower < prior_lower)
                    ? lower
                    : (prior_lower >= 0.0f ? prior_lower : lower);
            // P1-6: feed the slow-prime threshold with completed cross-cluster
            // cells.  Only a direction that produced a finite number is fed,
            // and only once per completed direction - not per round and not
            // per stamp - so the mutex inside record_cross_cell is taken once
            // per cell instead of in the hot loop.
            if (cross_cluster_pair(cpus[row], cpus[column])) {
                if (upper >= 0.0f) {
                    record_cross_cell(upper);
                }
                if (lower >= 0.0f) {
                    record_cross_cell(lower);
                }
            }
            // Diagnostics (cl-diag-3): one entry per completed pair, with both
            // directions' evidence.  Only collected when diagEnable(true) is
            // active, so a normal run pays one atomic load per cell.
            if (g_diag_enabled.load(std::memory_order_relaxed)) {
                DiagCell cell;
                cell.row = row;
                cell.column = column;
                cell.cpu_a = cpus[row];
                cell.cpu_b = cpus[column];
                cell.same_physical = same_physical;
                cell.prime_pair = prime_pair;
                cell.cross_cluster = cross_cluster_pair(cpus[row], cpus[column]);
                cell.final_ns = value;
                if (std::isnan(value)) {
                    cell.na_reason = forward.na_reason.empty()
                                         ? backward.na_reason
                                         : forward.na_reason;
                    if (cell.na_reason.empty()) {
                        cell.na_reason = "pin-failed";
                    }
                }
                const DiagDir fwd_dir = diag_dir_from(forward, false);
                const DiagDir bwd_dir = diag_dir_from(backward, true);
                // P8-A: diag_store_cell() merges with the previous pass and
                // keeps the accepted direction record; within this pass both
                // records are simply the ones just measured.
                cell.dirs[0] = fwd_dir;
                cell.dirs[1] = bwd_dir;
                cell.dirs[0].clock = forward.clock;
                cell.dirs[1].clock = backward.clock;
                cell.accepted_passes =
                    (std::isnan(fwd_dir.ns) ? 0 : 1) +
                    (std::isnan(bwd_dir.ns) ? 0 : 1);
                cell.failed_passes =
                    (std::isnan(fwd_dir.ns) ? 1 : 0) +
                    (std::isnan(bwd_dir.ns) ? 1 : 0);
                cell.pin_attempts_total =
                    forward.pin_attempts + backward.pin_attempts;
                cell.pin_failures_total =
                    forward.pin_failures + backward.pin_failures;
                cell.landings_collided =
                    forward.landings_collided + backward.landings_collided;
                diag_store_cell(cell);
            }
            pass_pass += 2;

            g_shared.row.store(row, std::memory_order_relaxed);
            g_shared.column.store(column, std::memory_order_relaxed);
            g_shared.latency.store(value, std::memory_order_relaxed);
            g_shared.done.store(pass_pass, std::memory_order_release);
        }
        }
        // P9-B: the pair loop is one span; its two waits (pin window and slow
        // plateau) are subtracted so measureMs is the real sampling time.  The
        // subtraction is clamped to the span, so the six stages can never sum
        // past elapsedMs.
        const long long diag_loop_end_ns = steady_now_ns();
        const long long diag_loop_span_ms =
            (diag_loop_end_ns - diag_loop_start_ns) / 1000000;
        long long diag_pin_ms =
            g_diag_stage_pin_wait_ms.load(std::memory_order_relaxed);
        long long diag_slow_ms =
            g_diag_stage_slow_plateau_ms.load(std::memory_order_relaxed);
        if (diag_pin_ms > diag_loop_span_ms) {
            diag_pin_ms = diag_loop_span_ms;
        }
        if (diag_slow_ms < 0) {
            diag_slow_ms = 0;
        }
        if (diag_pin_ms + diag_slow_ms > diag_loop_span_ms) {
            diag_slow_ms = diag_loop_span_ms - diag_pin_ms;
        }
        g_diag_stage_pin_wait_ms.store(diag_pin_ms, std::memory_order_relaxed);
        g_diag_stage_slow_plateau_ms.store(diag_slow_ms,
                                           std::memory_order_relaxed);
        const long long diag_measure_ms = std::max(
            0LL, diag_loop_span_ms - diag_pin_ms - diag_slow_ms);
        g_diag_stage_measure_ms.store(diag_measure_ms,
                                      std::memory_order_relaxed);
        diag_timeline("phase-measure", "ms=" + std::to_string(diag_measure_ms));
    } catch (const std::exception& error) {
        {
            std::lock_guard<std::mutex> lock(g_shared.mutex);
            g_shared.error = error.what();
        }
        g_shared.state.store(kFailed, std::memory_order_release);
        return;
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(g_shared.mutex);
            g_shared.error = "unknown native error";
        }
        g_shared.state.store(kFailed, std::memory_order_release);
        return;
    }

    if (aborted) {
        publish_partial_run(matrix, cpus, n, thread_mode);
        g_shared.state.store(kAborted, std::memory_order_release);
        return;
    }

    // Recovery sweep: directions that could not be pinned are retried with a
    // patient pin and the highest QoS before they are reported as N/A.  Each
    // triangle is recovered on its own: a direction that already produced a
    // number is never overwritten by a noisier repeat.
    // A recovery cell that throws is counted once and named for its cause.
    // run_pair() throws std::runtime_error when a worker never starts, a round
    // never finishes or the clock stalls, and this sweep runs outside the main
    // try block, so without this containment one bad cell terminates the
    // process (P0-1).
    const auto note_recovery_failure = []() {
        g_shared.recovery_failed_cells.fetch_add(1, std::memory_order_relaxed);
        g_shared.quality_flags.fetch_or(kQualityRecovery,
                                        std::memory_order_relaxed);
    };
    // Whole-sweep wall clock (P0-A).  The 10 s cap used to be taken inside
    // recover_direction, i.e. per direction, not per sweep: 33 pairs x 2
    // directions x ~10 s = ~660 s of pure fallback time, which is the measured
    // 683.08 s against a 148 s healthy run.  One budget covers the whole sweep
    // and each cell gets at most a handful of attempts, so a sweep in which
    // every cell fails still cannot double the run.
    const long long recovery_sweep_start_ns = steady_now_ns();
    const long long recovery_sweep_budget_ms = 90000;
    for (int row = 0; row < n && !aborted && !backstop_hit; ++row) {
        for (int column = row + 1; column < n; ++column) {
            const std::size_t first = static_cast<std::size_t>(row) * n + column;
            const std::size_t second = static_cast<std::size_t>(column) * n + row;
            if (!std::isnan(matrix[first]) && !std::isnan(matrix[second])) {
                continue;
            }
            const int physical_row = read_physical_core_key(cpus[row]);
            const int physical_column = read_physical_core_key(cpus[column]);
            const bool recovery_prime =
                cpu_topology().is_prime_physical(physical_row) ||
                cpu_topology().is_prime_physical(physical_column);
            const std::uint64_t recovery_runs =
                thread_mode ? kSamplesPerDirection : runs;
            // A shorter round gives the scheduler less time to migrate the
            // parked worker; the pair is retried, so losing a little sample
            // noise budget is a fair trade for completing the matrix.
            const std::uint64_t recovery_iters = std::min<std::uint64_t>(
                iterations, recovery_prime ? kPrimeIterations : kCrossIterations);
            // Thread mode recovers with the same group mask as the main pass;
            // an exact retry only repeats a mask the scheduler already rewrote.
            const bool recovery_group = thread_mode;
            const int recovery_mask_row =
                recovery_group ? group_mask_for_cpu(cpus[row]) : masks[row];
            const int recovery_mask_column =
                recovery_group ? group_mask_for_cpu(cpus[column]) : masks[column];
            const auto recover_direction = [&](bool reverse,
                                               std::string* na_reason) -> float {
                const int proc_a = reverse ? physical_column : physical_row;
                const int proc_b = reverse ? physical_row : physical_column;
                const int mask_a =
                    reverse ? recovery_mask_column : recovery_mask_row;
                const int mask_b =
                    reverse ? recovery_mask_row : recovery_mask_column;
                // Prime cores are NOT retried with a single-CPU mask
                // (P6-C): that shape is the one the vendor kernel rewrites
                // to a mid core, and rotating it into two of the three
                // recovery attempts is what kept the last cell N/A even
                // after the sweep had found the group mask.  Both directions
                // recover with the SMT group of their physical core only.
                // P7-E5: the old exact-CPU rotation is gone.  Prime cores
                // must never be single-CPU pinned (P6-C), so the "exact"
                // values were -1 and the attempt%3 rotation below turned
                // 2 of every 3 attempts into half-unpinned runs.
                // Hard attempt cap per cell (P0-A).  The device run retried one
                // pair 86 times with kept=0 and burned the whole retry-waste
                // budget; a cell that has not pinned in three attempts is
                // reported N/A with its real reason instead of hammering the
                // same closed window until the run ends.
                constexpr int recovery_rounds = 3;
                // Per-direction cap, always additionally bounded by the
                // whole-sweep budget taken before the sweep started.
                const auto recovery_start = std::chrono::steady_clock::now();
                int consecutive_fails = 0;
                for (int attempt = 0; attempt < recovery_rounds; ++attempt) {
                    // Every recovery attempt is waste: the main pass already
                    // measured this direction and failed to pin it.
                    RetryWasteTimer recovery_waste;
                    if (abort_requested()) {
                        *na_reason = "aborted";
                        return std::numeric_limits<float>::quiet_NaN();
                    }
                    // No run-wide forfeit here any more.  This recovery sweep
                    // has its own 10 s cap a few lines below and the direction
                    // already kept whatever the main pass measured; the old
                    // check here is what turned the rest of the matrix into
                    // "budget skip" cells.
                    const long long recovery_elapsed_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - recovery_start)
                            .count();
                    const long long sweep_elapsed_ms =
                        (steady_now_ns() - recovery_sweep_start_ns) / 1000000;
                    const bool recovery_backstop =
                        wall_clock_backstop_hit(run_started_ns);
                    if (sweep_elapsed_ms >= recovery_sweep_budget_ms ||
                        recovery_elapsed_ms >= 10000 || recovery_backstop) {
                        if (recovery_backstop) {
                            *na_reason = "wall-clock-backstop";
                        } else if (sweep_elapsed_ms >=
                                   recovery_sweep_budget_ms) {
                            // The sweep as a whole ran out, not this
                            // direction: the cell stays N/A with the true
                            // cause instead of "pin-failed" (P0-A).
                            *na_reason = "recovery-sweep-timeout";
                        } else {
                            *na_reason = "recovery-timeout";
                        }
                        return std::numeric_limits<float>::quiet_NaN();
                    }
                    // The scheduler per-pair landing windows are transient.  A
                    // pair that failed the main pass often succeeds a couple of
                    // seconds later, so keep a gap between attempts instead of
                    // declaring N/A straight away.  The old 200 ms cool-down at
                    // attempt 10 is gone with the per-cell attempt cap of 3.
                    if (consecutive_fails > 0) {
                        // <=10 consecutive failures: keep the short fixed gap so
                        // the sweep stays responsive.  Past that the window
                        // rhythm is second-scale, so double the gap up to 400 ms
                        // rather than hammering one closed window.
                        const long gap_ms =
                            consecutive_fails <= 10
                                ? 40
                                : std::min<long>(
                                      40 * (1L << std::min(
                                                consecutive_fails - 10, 4)),
                                      400);
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(gap_ms));
                    }
                    // P7-E5: every attempt pins both workers to the SMT
                    // group of its physical core; attempt&1 still alternates
                    // the start order inside run_pair.
                    PairOutcome pair;
                    try {
                        pair = run_pair(
                            proc_a, proc_b, mask_a, mask_b,
                            recovery_iters, recovery_runs, owned_mode, -1, -1,
                            thread_mode, true, recovery_group,
                            (attempt & 1) != 0);
                    } catch (const std::exception& error) {
                        // One bad cell costs that cell, not the process: this
                        // sweep is outside run_matrix's try block and an
                        // exception escaping a std::thread entry point calls
                        // std::terminate() (P0-1).  The real cause is recorded
                        // instead of the old hard-coded "pin-failed".
                        *na_reason = "recovery-exception";
                        note_recovery_failure();
                        OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                                     "RECOVERYFAIL p1=%{public}d p2=%{public}d rev=%{public}d attempt=%{public}d what=%{public}s",
                                     proc_a, proc_b, reverse, attempt,
                                     error.what());
                        return std::numeric_limits<float>::quiet_NaN();
                    } catch (...) {
                        *na_reason = "recovery-exception";
                        note_recovery_failure();
                        OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                                     "RECOVERYFAIL p1=%{public}d p2=%{public}d rev=%{public}d attempt=%{public}d what=unknown",
                                     proc_a, proc_b, reverse, attempt);
                        return std::numeric_limits<float>::quiet_NaN();
                    }
                    if (pair.affinity_ok && !std::isnan(pair.latency_ns)) {
                        return pair.latency_ns;
                    }
                    ++consecutive_fails;
                }
                // Attempts exhausted: name the real cause.  When the run has
                // already burned its retry-waste budget that is the honest
                // reason (the device report showed the sweep giving up while
                // retryWasteMs=661192 exceeded the 90000 ms limit), not a pin
                // failure.
                *na_reason = retry_waste_exceeded() ? "retry-waste-budget"
                                                   : "pin-failed";
                return std::numeric_limits<float>::quiet_NaN();
            };
            if (std::isnan(matrix[first])) {
                std::string recovery_reason;
                float recovered_first = std::numeric_limits<float>::quiet_NaN();
                try {
                    recovered_first = recover_direction(false, &recovery_reason);
                } catch (const std::exception& error) {
                    // Belt and braces around the whole cell: each attempt is
                    // already caught above, this covers anything thrown between
                    // them (allocation, string growth) so no exception can leave
                    // a std::thread body (P0-1).
                    recovery_reason = "recovery-exception";
                    note_recovery_failure();
                    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                                 "RECOVERYFAIL row=%{public}d col=%{public}d rev=%{public}d what=%{public}s",
                                 row, column, 0, error.what());
                } catch (...) {
                    recovery_reason = "recovery-exception";
                    note_recovery_failure();
                    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                                 "RECOVERYFAIL row=%{public}d col=%{public}d rev=%{public}d what=unknown",
                                 row, column, 0);
                }
                matrix[first] = cl_quant_ns(recovered_first);
                if (recovered_first >= 0.0f) {
                    mark_final_conflict(row, column, false, false);
                }
                if (recovered_first >= 0.0f &&
                    cross_cluster_pair(cpus[row], cpus[column])) {
                    record_cross_cell(recovered_first);
                }
                diag_update_final(row, column, false, recovered_first,
                                  recovery_reason.empty()
                                      ? "pin-failed"
                                      : recovery_reason.c_str());
            }
            if (std::isnan(matrix[second])) {
                std::string recovery_reason;
                float recovered_second = std::numeric_limits<float>::quiet_NaN();
                try {
                    recovered_second = recover_direction(true, &recovery_reason);
                } catch (const std::exception& error) {
                    recovery_reason = "recovery-exception";
                    note_recovery_failure();
                    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                                 "RECOVERYFAIL row=%{public}d col=%{public}d rev=%{public}d what=%{public}s",
                                 row, column, 1, error.what());
                } catch (...) {
                    recovery_reason = "recovery-exception";
                    note_recovery_failure();
                    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag,
                                 "RECOVERYFAIL row=%{public}d col=%{public}d rev=%{public}d what=unknown",
                                 row, column, 1);
                }
                matrix[second] = cl_quant_ns(recovered_second);
                if (recovered_second >= 0.0f) {
                    mark_final_conflict(row, column, true, false);
                }
                if (recovered_second >= 0.0f &&
                    cross_cluster_pair(cpus[row], cpus[column])) {
                    record_cross_cell(recovered_second);
                }
                diag_update_final(row, column, true, recovered_second,
                                  recovery_reason.empty()
                                      ? "pin-failed"
                                      : recovery_reason.c_str());
            }
            if (abort_requested()) {
                aborted = true;
            }
        }
    }
    // P9-B: the recovery sweep is its own segment; the thread-pair pass below
    // is not a recovery retry and lands in otherMs.
    {
        const long long diag_recovery_ms =
            (steady_now_ns() - recovery_sweep_start_ns) / 1000000;
        g_diag_stage_recovery_ms.store(diag_recovery_ms,
                                       std::memory_order_relaxed);
        diag_timeline("phase-recovery", "ms=" + std::to_string(diag_recovery_ms));
    }
    if (aborted) {
        publish_partial_run(matrix, cpus, n, thread_mode);
        g_shared.state.store(kAborted, std::memory_order_release);
        return;
    }

    // Both triangles are independent samples, so nothing is averaged or copied
    // between them: the two numbers are allowed to differ by the few percent
    // that a real direction asymmetry plus sampling noise produces.  A direction
    // that could not be pinned stays N/A and leaves the cell open - the
    // transpose is never borrowed to fill the hole, because a borrowed number
    // looks exactly like a measurement while carrying none of its evidence.

    // In core mode the physical-core matrix cannot show the two SMT threads of
    // one core; measure them separately so the app still reports
    // thread-to-thread latency.  Thread mode already has every logical thread
    // on both axes, so that extra pass is unnecessary.
    std::vector<ThreadPairResult> thread_pairs;
    std::string thread_text;
    if (!thread_mode) {
        if (!run_thread_pairs(iterations, runs, owned_mode, &thread_pairs)) {
            publish_partial_run(matrix, cpus, n, thread_mode);
            g_shared.state.store(kAborted, std::memory_order_release);
            return;
        }
        for (const ThreadPairResult& pair : thread_pairs) {
            char buffer[96] = {};
            if (std::isnan(pair.latency_ns)) {
                std::snprintf(buffer, sizeof(buffer), "%d,%d,N/A;", pair.first,
                              pair.second);
            } else {
                std::snprintf(buffer, sizeof(buffer), "%d,%d,%.6g;", pair.first,
                              pair.second, static_cast<double>(pair.latency_ns));
            }
            thread_text += buffer;
        }
    }

    // The diagonal is never measured; restore the neutral zero after the
    // -1.0f "unmeasured" sentinel used to seed the two-pass minimum.
    for (int i = 0; i < n; ++i) {
        matrix[static_cast<std::size_t>(i) * n + i] = 0.0f;
    }

    // P9-C: bring the diag cells in line with the finished matrix first, then
    // derive every quality number from those cells.  The old code counted
    // matrix triangles while the report exported cells, which is how
    // singleSideNa=0 contradicted three single-sided directions.
    diag_sync_from_matrix(matrix, n);
    // Result-quality telemetry (P0-4/P1-7).  Counted once over the finished
    // cells - after the recovery sweep, so a cell recovered at the last
    // moment is not reported as missing - then turned into the one-sentence
    // verdict that benchQuality() exports.  The UI wiring is a separate task;
    // this closes the native/NAPI side only, and the CSV format is untouched.
    int na_cells = 0;
    int single_side_na = 0;
    int both_side_na = 0;
    int na_dirs = 0;
    int diag_na_source_code = 2;
    if (diag_quality_counts(n * (n - 1) / 2, &na_cells, &single_side_na,
                            &both_side_na, &na_dirs)) {
        diag_na_source_code = 1;
    } else {
        // Diagnostics off (or a truncated run): count the matrix triangles,
        // which is what this report did before P9-C.
        na_cells = 0;
        single_side_na = 0;
        both_side_na = 0;
        na_dirs = 0;
        for (int row = 0; row < n; ++row) {
            for (int column = row + 1; column < n; ++column) {
                const bool upper_missing = !(matrix[static_cast<std::size_t>(row) * n + column] >= 0.0f);
                const bool lower_missing = !(matrix[static_cast<std::size_t>(column) * n + row] >= 0.0f);
                if (upper_missing) {
                    ++na_cells;
                    ++na_dirs;
                }
                if (lower_missing) {
                    ++na_cells;
                    ++na_dirs;
                }
                if (upper_missing && lower_missing) {
                    ++both_side_na;
                } else if (upper_missing || lower_missing) {
                    ++single_side_na;
                }
            }
        }
    }
    if (backstop_hit) {
        // The cells the 600 s backstop never reached keep the -1.0f "not
        // measured" sentinel, i.e. they are reported as N/A; count them under
        // the wall-clock budget instead of calling them pin failures (P1-5).
        int skipped = 0;
        for (int row = 0; row < n; ++row) {
            for (int column = 0; column < n; ++column) {
                if (!(matrix[static_cast<std::size_t>(row) * n + column] >=
                      0.0f)) {
                    ++skipped;
                }
            }
        }
        g_shared.budget_skips.store(skipped, std::memory_order_relaxed);
        g_shared.done.store(pass_total, std::memory_order_release);
    }
    int quality_flags = g_shared.quality_flags.load(std::memory_order_relaxed);
    const int thin_cells = g_shared.thin_cells.load(std::memory_order_relaxed);
    const int pin_failed_cells =
        g_shared.pin_failed_cells.load(std::memory_order_relaxed);
    const int budget_skips = g_shared.budget_skips.load(std::memory_order_relaxed);
    const int clock_dips = g_shared.clock_dips.load(std::memory_order_relaxed);
    const int discarded_rounds =
        g_shared.discarded_rounds.load(std::memory_order_relaxed);
    const int violations = g_shared.violations.load(std::memory_order_relaxed);
    const int kept_rounds = g_shared.kept_rounds.load(std::memory_order_relaxed);
    // A missing direction is exactly what kQualitySingleSided names; the N/A
    // ratio bit only fires when the run lost more than a tenth of the matrix.
    // The ratio denominator stays the direction count (na_dirs), so the
    // threshold means what it meant before the cell-derived recount.
    if (single_side_na > 0) {
        quality_flags |= kQualitySingleSided;
    }
    const int off_diagonal = n * (n > 1 ? n - 1 : 0);
    if (off_diagonal > 0 && na_dirs * 10 >= off_diagonal) {
        quality_flags |= kQualityNaRatio;
    }
    if (thin_cells > 0) {
        quality_flags |= kQualityThin;
    }
    if (clock_dips > 0) {
        quality_flags |= kQualityClockDip;
    }
    if (violations > 0) {
        quality_flags |= kQualityViolation;
    }
    if (discarded_rounds > 0 &&
        discarded_rounds * 8 >= kept_rounds + discarded_rounds) {
        quality_flags |= kQualityDiscard;
    }
    g_shared.na_cells.store(na_cells, std::memory_order_relaxed);
    g_shared.single_side_na.store(single_side_na, std::memory_order_relaxed);
    g_shared.both_side_na.store(both_side_na, std::memory_order_relaxed);
    g_shared.quality_flags.store(quality_flags, std::memory_order_relaxed);
    const long long clock_sum = g_shared.clock_mhz_sum.load(std::memory_order_relaxed);
    const int clock_count = g_shared.clock_mhz_count.load(std::memory_order_relaxed);
    if (clock_count > 0) {
        g_shared.clock_kept_mean_mhz.store(
            static_cast<float>(clock_sum) / static_cast<float>(clock_count),
            std::memory_order_relaxed);
    }
    // P7-E7: clock_peak_mhz is never written (reset-only); use the max
    // over the per-core monitor peaks instead.
    float peak_mhz = 0.0f;
    for (int peak_i = 0; peak_i < SharedState::kClockMaxCpu; ++peak_i) {
        peak_mhz = std::max(peak_mhz,
            static_cast<float>(
                g_shared.clock_core_peak_mhz[peak_i].load(
                    std::memory_order_relaxed)));
    }
    const float kept_mean_mhz =
        g_shared.clock_kept_mean_mhz.load(std::memory_order_relaxed);
    const auto quality_note_for = [](int na, int na_dirs, int single, int both,
                                     int thin, int pin_failed, int soft, int skips,
                                     int dips,
                                     int discarded, int viol, int flags,
                                     int recovery_failed, float peak,
                                     float mean) {
        if (flags == 0) {
            std::string clean =
                "本轮测量完整：无 N/A 格、无丢弃轮次、时钟未离峰、绑核未失败。";
            if (soft > 0) {
                clean += "绑核软接受 " + std::to_string(soft) +
                         " 次（按内核掩码回读判定）。";
            }
            return clean;
        }
        std::string note = "本轮质量告警：";
        bool first = true;
        const auto add = [&note, &first](const std::string& part) {
            if (!first) {
                note += "，";
            }
            note += part;
            first = false;
        };
        if (na > 0) {
            // P9-C: both units are printed, so a reader can audit the cell
            // count against the direction count (single + both * 2) without
            // opening the source or re-deriving anything.
            add("N/A 格 " + std::to_string(na) + " 个（方向 " +
                std::to_string(na_dirs) + " 个：单边 " + std::to_string(single) +
                "、双边 " + std::to_string(both) + "）");
        }
        if (thin > 0) {
            add("可用轮次不足的格 " + std::to_string(thin) + " 个");
        }
        if (pin_failed > 0) {
            add("绑核失败的格 " + std::to_string(pin_failed) + " 个");
        }
        if (recovery_failed > 0) {
            add("恢复扫描因异常跳过的格 " + std::to_string(recovery_failed) +
                " 个（原因码 recovery-exception）");
        }
        // Task-128 tier 2: cells that only produced a value after the relaxed
        // sampling pass.  Named explicitly so a report never presents a
        // degraded cell as a strict one.
        const int relaxed_cells =
            g_shared.relaxed_cells.load(std::memory_order_relaxed);
        if (relaxed_cells > 0) {
            add("放宽级采样（confidence=low）的格 " +
                std::to_string(relaxed_cells) + " 个");
        }
        // P7-E8: tier-3 very-low directions are always named so a report
        // never presents a cluster-internal fallback as a strict result.
        const int very_low_cells =
            g_shared.very_low_cells.load(std::memory_order_relaxed);
        if (very_low_cells > 0) {
            add("极低约束采样（confidence=very-low，簇内任意核）的方向 " +
                std::to_string(very_low_cells) + " 个");
        }
        // Two distinct pin causes (P0-B2): a report that only says "pin failed"
        // cannot tell a rewritten/refused mask from a thread the kernel parked
        // on the wrong physical core.
        const int landing_mismatch =
            g_shared.pin_landing_mismatch_cells.load(std::memory_order_relaxed);
        if (landing_mismatch > 0) {
            add("回读掩码通过但实际落点越组的格 " +
                std::to_string(landing_mismatch) +
                " 个（原因码 pin-landing-mismatch）");
        }
        const int mask_rejected =
            g_shared.pin_mask_rejected_cells.load(std::memory_order_relaxed);
        if (mask_rejected > 0) {
            add("回读掩码本身不在目标核的格 " + std::to_string(mask_rejected) +
                " 个（原因码 pin-mask-rejected）");
        }
        // P8-C: a same-core SMT pair that pinned both workers onto one
        // hardware thread is its own failure mode; the note names it so it can
        // never be read as a refused mask.
        const int landing_conflict = final_conflict_cells();
        if (landing_conflict > 0) {
            add("最终仍落在同一超线程兄弟的格 " +
                std::to_string(landing_conflict) +
                " 个（原因码 pin-landing-conflict）");
        }
        if (soft > 0) {
            add("绑核软接受 " + std::to_string(soft) +
                " 次（采样漂移但内核掩码仍限制在本物理核）");
        }
        if (skips > 0) {
            add("预算跳过 " + std::to_string(skips) + " 格");
        }
        if (dips > 0) {
            add("时钟离峰丢弃 " + std::to_string(dips) + " 轮");
        }
        if (discarded > 0) {
            add("共丢弃 " + std::to_string(discarded) + " 轮");
        }
        if (viol > 0) {
            add("放置监视违规 " + std::to_string(viol) + " 次");
        }
        if ((flags & kQualitySlowCell) != 0) {
            add("存在始终处于慢平台的 prime 格子");
        }
        if ((flags & kQualityBudget) != 0) {
            add("整轮墙钟兜底 600 s 已触发，未测格记为 N/A");
        }
        // P9-D: a peak of 0 means "not sampled", not "0 MHz"; only print
        // the sentence when both numbers exist.
        if (mean > 0.0f && peak > 0.0f) {
            char clock_text[80] = {};
            std::snprintf(clock_text, sizeof(clock_text),
                          "时钟峰值 %.0f MHz、实测均值 %.0f MHz",
                          static_cast<double>(peak),
                          static_cast<double>(mean));
            add(clock_text);
        }
        note += "。";
        return note;
    };
    const std::string quality_note = quality_note_for(
        na_cells, na_dirs, single_side_na, both_side_na, thin_cells, pin_failed_cells,
        g_pin_soft_accepts.load(std::memory_order_relaxed), budget_skips,
        clock_dips, discarded_rounds, violations, quality_flags,
        g_shared.recovery_failed_cells.load(std::memory_order_relaxed),
        peak_mhz, kept_mean_mhz);
    std::string csv = build_csv(matrix, cpus, thread_pairs, thread_mode);
    // Publish one consistent record: diag_sync_from_matrix() already ran
    // above, before the quality counters were derived, so the exported cells
    // and the matrix cannot disagree and the note is computed from that same
    // source.
    {
        std::lock_guard<std::mutex> lock(g_shared.mutex);
        g_shared.matrix = std::move(matrix);
        g_shared.cpus = cpus;
        g_shared.n = n;
        g_shared.csv = std::move(csv);
        g_shared.thread_pairs = std::move(thread_text);
        g_shared.quality_note = quality_note;
        g_shared.error.clear();
    }
    // task-191: diagnose-only post-flight - stop the sampler, take the closing
    // environment sample and measure the same-core control.  No-op when diag
    // is off.
    diag_env_sampler_stop();
    if (g_diag_enabled.load(std::memory_order_relaxed)) {
        {
            DiagEnvSampleRecord closing;
            closing.phase = "after";
            {
                std::lock_guard<std::mutex> lock(g_diag_mutex);
                closing.t_ms =
                    g_diag_started_ms > 0
                        ? steady_now_ns() / 1000000 - g_diag_started_ms
                        : 0;
            }
            closing.json = diag_collect_env_json("after");
            std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
            g_diag_env_samples.push_back(closing);
        }
        diag_same_core_sweep(cpus, iterations, owned_mode);
    }
    // Diagnostics (cl-diag-3): close the run window and keep the SMT pairs so
    // diagReport() can describe a finished run without re-reading the CSV.
    {
        std::lock_guard<std::mutex> lock(g_diag_mutex);
        g_diag_ended_ms = steady_now_ns() / 1000000;
        g_diag_aborted = false;
        g_diag_thread_pairs = thread_pairs;
        g_diag_na_source = diag_na_source_code;
    }
    // P9-B: close the stage ledger.  otherMs is defined as the remainder, so
    // setup + pinWait + measure + recovery + slowPlateau + cooldown + other
    // equals elapsedMs by construction (the clamp only guards clock skew).
    const long long diag_elapsed_ms =
        g_diag_ended_ms > g_diag_started_ms
            ? g_diag_ended_ms - g_diag_started_ms
            : 0;
    const long long diag_staged_ms =
        g_diag_stage_setup_ms.load(std::memory_order_relaxed) +
        g_diag_stage_pin_wait_ms.load(std::memory_order_relaxed) +
        g_diag_stage_measure_ms.load(std::memory_order_relaxed) +
        g_diag_stage_recovery_ms.load(std::memory_order_relaxed) +
        g_diag_stage_slow_plateau_ms.load(std::memory_order_relaxed) +
        g_diag_stage_cooldown_ms.load(std::memory_order_relaxed);
    const long long diag_other_ms = std::max(0LL, diag_elapsed_ms - diag_staged_ms);
    g_diag_stage_other_ms.store(diag_other_ms, std::memory_order_relaxed);
    // P9-D: snapshot the process clock peak while the per-core monitors are
    // still populated; they are cleared at the next run entry.
    {
        long long diag_peak_mhz = 0;
        for (int cpu = 0; cpu < SharedState::kClockMaxCpu; ++cpu) {
            const long long core_peak = static_cast<long long>(
                g_shared.clock_core_peak_mhz[cpu].load(
                    std::memory_order_relaxed));
            diag_peak_mhz = std::max(diag_peak_mhz, core_peak);
        }
        g_diag_clock_peak_mhz.store(diag_peak_mhz, std::memory_order_relaxed);
    }
    diag_timeline("phase-pin-wait",
                  "ms=" + std::to_string(g_diag_stage_pin_wait_ms.load(
                             std::memory_order_relaxed)));
    diag_timeline("phase-slow-plateau",
                  "ms=" + std::to_string(g_diag_stage_slow_plateau_ms.load(
                             std::memory_order_relaxed)));
    diag_timeline("phase-cooldown",
                  "ms=" + std::to_string(g_diag_stage_cooldown_ms.load(
                             std::memory_order_relaxed)));
    diag_timeline("phase-other", "ms=" + std::to_string(diag_other_ms));
    diag_timeline("run-end", "na=" + std::to_string(na_cells));
    g_shared.state.store(kFinished, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// NAPI helpers
// ---------------------------------------------------------------------------

napi_value undefined_value(napi_env env) {
    napi_value result = nullptr;
    napi_get_undefined(env, &result);
    return result;
}

napi_value make_int(napi_env env, int value) {
    napi_value result = nullptr;
    napi_create_int32(env, value, &result);
    return result;
}

napi_value make_double(napi_env env, double value) {
    napi_value result = nullptr;
    napi_create_double(env, value, &result);
    return result;
}

napi_value make_bool(napi_env env, bool value) {
    napi_value result = nullptr;
    napi_get_boolean(env, value, &result);
    return result;
}

napi_value make_string(napi_env env, const std::string& value) {
    napi_value result = nullptr;
    napi_create_string_utf8(env, value.c_str(), value.size(), &result);
    return result;
}

bool read_int(napi_env env, napi_value value, int64_t* out) {
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, value, &type) != napi_ok) {
        return false;
    }
    if (type != napi_number) {
        return false;
    }
    return napi_get_value_int64(env, value, out) == napi_ok;
}

// ---------------------------------------------------------------------------
// NAPI entry points
// ---------------------------------------------------------------------------

std::string architecture_name() {
#if defined(__aarch64__)
    return "arm64-v8a";
#elif defined(__arm__)
    return "armeabi-v7a";
#elif defined(__x86_64__)
    return "x86_64";
#else
    return "unknown";
#endif
}

napi_value GetVersion(napi_env env, napi_callback_info) {
    // P9-A: the real bundle version once ArkTS has reported it; "1.0" only as
    // the legacy fallback for callers that never call benchDiagSetAppInfo().
    std::string version = "1.0";
    {
        std::lock_guard<std::mutex> lock(g_diag_mutex);
        if (g_diag_app_version_set) {
            version = g_diag_app_version;
        }
    }
    return make_string(env, version);
}

// sysconf() in the OHOS sysroot has no _SC_LEVEL1_DCACHE_LINESIZE, so the
// coherency line size comes from the cpufreq-adjacent cache topology in sysfs,
// which is also what the kernel itself uses.
long read_cache_line_size() {
    const int fd = open("/sys/devices/system/cpu/cpu0/cache/index0/"
                        "coherency_line_size",
                        O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return 128;
    }
    char buffer[32] = {};
    const ssize_t length = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (length <= 0) {
        return 128;
    }
    const long value = std::strtol(buffer, nullptr, 10);
    if (value < 32 || value > 4096) {
        return 128;
    }
    return value;
}

int mask_for_core(int physical) {
    for (const CoreBinding& binding : g_core_bindings) {
        if (binding.physical == physical) {
            return binding.mask;
        }
    }
    return -1;
}

// All masks known to reach a physical core, preferred first.  Under load some
// masks that worked during discovery are silently ignored by the vendor
// scheduler, so the worker retries every alias before reporting the pair N/A.
int mask_candidates_for_core(int physical, int* out, int capacity) {
    int count = 0;
    const auto add = [&](int mask) {
        if (count >= capacity) {
            return;
        }
        for (int index = 0; index < count; ++index) {
            if (out[index] == mask) {
                return;
            }
        }
        out[count++] = mask;
    };
    for (const CoreBinding& binding : g_core_bindings) {
        if (binding.physical != physical) {
            continue;
        }
        if (binding.mask >= 0) {
            add(binding.mask);
        }
        for (const int candidate : binding.masks) {
            add(candidate);
        }
        break;
    }
    // Discovery is stochastic: it may only have recorded the group mask for
    // the prime core.  The topology file is authoritative, so always offer the
    // single-thread aliases and the SMT group as fallbacks.
    int siblings[8] = {};
    const int sibling_count = read_smt_siblings(physical, siblings, 8);
    if (sibling_count >= 2) {
        add(-100 - siblings[0]);
    }
    add(physical);
    for (int index = 0; index < sibling_count; ++index) {
        add(siblings[index]);
    }
    return count;
}

// Affinity masks that can plausibly make a worker land on one exact logical
// thread.  The first candidate is the thread's own CPU number; the SMT group
// mask is accepted by kernels that ignore a single-thread mask, and the other
// aliases cover quietly rewritten masks.  Landing is still verified exactly.
int mask_candidates_for_thread(int thread, int* out, int capacity) {
    if (thread < 0 || thread >= CPU_SETSIZE || capacity <= 0) {
        return 0;
    }
    int count = 0;
    const auto add = [&](int mask) {
        if (mask < 0 || mask >= CPU_SETSIZE || count >= capacity) {
            if (mask > -100 || count >= capacity) {
                return;
            }
        }
        for (int index = 0; index < count; ++index) {
            if (out[index] == mask) {
                return;
            }
        }
        out[count++] = mask;
    };
    add(thread);
    int siblings[8] = {};
    const int physical = read_physical_core_key(thread);
    const int sibling_count = read_smt_siblings(physical, siblings, 8);
    if (sibling_count >= 2) {
        add(-100 - siblings[0]);
        for (int index = 0; index < sibling_count; ++index) {
            add(siblings[index]);
        }
    }
    int physical_masks[8] = {};
    const int physical_count = mask_candidates_for_core(physical, physical_masks, 8);
    for (int index = 0; index < physical_count; ++index) {
        add(physical_masks[index]);
    }
    return count;
}

// "physical:threads;..." for the probed core list, e.g.
// "0:0;1:1;2:2;3:3/4;5:5/6" -- 3/4 and 5/6 are SMT thread pairs.
std::string core_topology_string() {
    // Report the hardware topology, not just the cores that happened to be
    // pinnable during this launch.  The prime core is parked most of the time
    // and is often missing from the probe, but T7/T8 still exist as an SMT
    // pair and must be labelled as such in the matrix header.
    std::string out;
    std::vector<int> seen;
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    const int count = (online > 0 && online < 256) ? static_cast<int>(online) : 1;
    for (int cpu = 0; cpu < count; ++cpu) {
        const int physical = read_physical_core_key(cpu);
        if (std::find(seen.begin(), seen.end(), physical) != seen.end()) {
            continue;
        }
        seen.push_back(physical);
        if (!out.empty()) {
            out.push_back(';');
        }
        out += std::to_string(physical);
        out.push_back(':');
        out += physical_threads_string(physical);
    }
    return out;
}

// "logical cores|cache line|abi"
napi_value GetDeviceInfo(napi_env env, napi_callback_info) {
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    if (cores <= 0) {
        cores = 1;
    }
    const long line_size = read_cache_line_size();
    char buffer[128] = {};
    std::snprintf(buffer, sizeof(buffer), "%ld|%ld|%s", cores, line_size,
                  architecture_name().c_str());
    return make_string(env, buffer);
}

napi_value ProbeCores(napi_env env, napi_callback_info) {
    const std::vector<int> cpus = probe_pinnable_cores();
    napi_value array = nullptr;
    napi_create_array_with_length(env, cpus.size(), &array);
    for (std::size_t index = 0; index < cpus.size(); ++index) {
        napi_set_element(env, array, static_cast<uint32_t>(index),
                         make_int(env, cpus[index]));
    }
    return array;
}

napi_value ProbeThreads(napi_env env, napi_callback_info) {
    // Keep the physical bindings fresh: mask_candidates_for_thread uses them
    // as extra aliases when an exact thread mask is rewritten by the scheduler.
    if (g_core_bindings.empty()) {
        probe_pinnable_cores();
    }
    long count = sysconf(_SC_NPROCESSORS_ONLN);
    if (count <= 0) {
        count = 1;
    }
    if (count > CPU_SETSIZE) {
        count = CPU_SETSIZE;
    }
    // Report every online logical thread, not only the ones that happened to
    // pass discovery this launch.  The prime core is often parked and missing
    // from a single probe, yet becomes reachable through the patient retry
    // path once the matrix starts; filtering here would silently shrink a
    // 9-thread phone to a 7-thread matrix.  Truly unpinnable rows can only
    // show N/A, which is preferable to hiding the hardware.
    napi_value array = nullptr;
    napi_create_array_with_length(env, static_cast<size_t>(count), &array);
    for (long cpu = 0; cpu < count; ++cpu) {
        napi_set_element(env, array, static_cast<uint32_t>(cpu),
                         make_int(env, static_cast<int>(cpu)));
    }
    return array;
}

napi_value CoreTopology(napi_env env, napi_callback_info) {
    return make_string(env, core_topology_string());
}

napi_value Start(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value argv[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    if (argc < 4) {
        return make_int(env, 2);
    }
    bool is_array = false;
    if (napi_is_array(env, argv[0], &is_array) != napi_ok || !is_array) {
        return make_int(env, 2);
    }
    uint32_t core_count = 0;
    if (napi_get_array_length(env, argv[0], &core_count) != napi_ok ||
        core_count < 2 || core_count > 256) {
        return make_int(env, 2);
    }
    std::vector<int> cpus;
    cpus.reserve(core_count);
    for (uint32_t index = 0; index < core_count; ++index) {
        napi_value element = nullptr;
        int64_t cpu = 0;
        if (napi_get_element(env, argv[0], index, &element) != napi_ok ||
            !read_int(env, element, &cpu) || cpu < 0 || cpu >= CPU_SETSIZE) {
            return make_int(env, 2);
        }
        for (const int existing : cpus) {
            if (existing == static_cast<int>(cpu)) {
                return make_int(env, 2);
            }
        }
        cpus.push_back(static_cast<int>(cpu));
    }
    bool thread_mode = false;
    if (argc >= 5) {
        napi_get_value_bool(env, argv[4], &thread_mode);
    }
    int64_t iterations = 0;
    int64_t runs = 0;
    bool owned = false;
    if (!read_int(env, argv[1], &iterations) || iterations < 1 ||
        iterations > 100000000LL) {
        return make_int(env, 3);
    }
    if (!read_int(env, argv[2], &runs) || runs < 1 || runs > 1000) {
        return make_int(env, 4);
    }
    napi_get_value_bool(env, argv[3], &owned);

    const int previous = g_shared.state.load(std::memory_order_acquire);
    if (previous == kRunning) {
        return make_int(env, 1);
    }
    if (g_runner.joinable()) {
        g_runner.join();
    }

    g_shared.abort.store(false, std::memory_order_release);
    g_shared.done.store(0, std::memory_order_relaxed);
    g_shared.row.store(-1, std::memory_order_relaxed);
    g_shared.column.store(-1, std::memory_order_relaxed);
    g_shared.latency.store(0.0f, std::memory_order_relaxed);
    g_shared.thread_done.store(0, std::memory_order_relaxed);
    g_shared.thread_total.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_shared.mutex);
        g_shared.matrix.clear();
        g_shared.cpus.clear();
        g_shared.csv.clear();
        g_shared.thread_pairs.clear();
        g_shared.error.clear();
        g_shared.quality_note.clear();
        g_shared.n = 0;
    }
    g_shared.state.store(kRunning, std::memory_order_release);

    std::vector<int> core_list = cpus;
    std::vector<int> mask_list;
    mask_list.reserve(core_list.size());
    if (thread_mode) {
        // Refresh the alias table right before the run.  The prime core is
        // parked most of the time; a probe taken while the page was opening
        // can miss it even though it becomes reachable a second later.  A
        // fresh 0.1 s probe gives the retry path the masks it needs.
        probe_pinnable_cores();
        // A thread's own CPU number is only the first candidate; the worker
        // resolves group and alias masks itself and verifies the exact landing.
        mask_list.assign(core_list.begin(), core_list.end());
    } else {
        if (g_core_bindings.empty()) {
            probe_pinnable_cores();
        }
        for (const int core : core_list) {
            const int mask = mask_for_core(core);
            if (mask < 0) {
                break;
            }
            mask_list.push_back(mask);
        }
        if (mask_list.size() != core_list.size()) {
            // A stale probe (CPU hotplug, governor change): refresh once and retry.
            probe_pinnable_cores();
            mask_list.clear();
            for (const int core : core_list) {
                const int mask = mask_for_core(core);
                if (mask < 0) {
                    return make_int(env, 2);
                }
                mask_list.push_back(mask);
            }
        }
    }
    const std::uint64_t iters = static_cast<std::uint64_t>(iterations);
    const std::uint64_t round_count = static_cast<std::uint64_t>(runs);
    try {
        g_runner = std::thread([core_list, mask_list, iters, round_count, owned,
                                thread_mode] {
            run_matrix(core_list, mask_list, iters, round_count, owned, thread_mode);
        });
    } catch (...) {
        g_shared.state.store(kFailed, std::memory_order_release);
        return make_int(env, 6);
    }
    return make_int(env, 0);
}

napi_value Poll(napi_env env, napi_callback_info) {
    napi_value result = nullptr;
    napi_create_object(env, &result);

    const int state = g_shared.state.load(std::memory_order_acquire);
    const int done = g_shared.done.load(std::memory_order_acquire);
    const int total = g_shared.total.load(std::memory_order_relaxed);
    const int row = g_shared.row.load(std::memory_order_relaxed);
    const int column = g_shared.column.load(std::memory_order_relaxed);
    const float latency = g_shared.latency.load(std::memory_order_relaxed);
    const int thread_done = g_shared.thread_done.load(std::memory_order_acquire);
    const int thread_total = g_shared.thread_total.load(std::memory_order_relaxed);
    std::string error;
    // The error string only changes on failure; taking the mutex on every
    // 120 ms poll while a measurement is running is avoidable contention.
    if (state == kFailed) {
        std::lock_guard<std::mutex> lock(g_shared.mutex);
        error = g_shared.error;
    }

    napi_set_named_property(env, result, "state", make_int(env, state));
    napi_set_named_property(env, result, "done", make_int(env, done));
    napi_set_named_property(env, result, "total", make_int(env, total));
    napi_set_named_property(env, result, "row", make_int(env, row));
    napi_set_named_property(env, result, "column", make_int(env, column));
    napi_set_named_property(env, result, "latency", make_double(env, latency));
    napi_set_named_property(env, result, "threadDone", make_int(env, thread_done));
    napi_set_named_property(env, result, "threadTotal", make_int(env, thread_total));
    napi_set_named_property(env, result, "running", make_bool(env, state == kRunning));
    napi_set_named_property(env, result, "error", make_string(env, error));
    return result;
}

napi_value Matrix(napi_env env, napi_callback_info) {
    std::vector<float> copy;
    int n = 0;
    {
        std::lock_guard<std::mutex> lock(g_shared.mutex);
        copy = g_shared.matrix;
        n = g_shared.n;
    }
    if (n <= 0) {
        napi_value empty = nullptr;
        napi_create_array_with_length(env, 0, &empty);
        return empty;
    }
    napi_value array = nullptr;
    napi_create_array_with_length(env, copy.size(), &array);
    for (std::size_t index = 0; index < copy.size(); ++index) {
        napi_set_element(env, array, static_cast<uint32_t>(index),
                         make_double(env, static_cast<double>(copy[index])));
    }
    return array;
}

napi_value ThreadPairs(napi_env env, napi_callback_info) {
    std::string pairs;
    {
        std::lock_guard<std::mutex> lock(g_shared.mutex);
        pairs = g_shared.thread_pairs;
    }
    return make_string(env, pairs);
}

napi_value Csv(napi_env env, napi_callback_info) {
    std::string csv;
    {
        std::lock_guard<std::mutex> lock(g_shared.mutex);
        csv = g_shared.csv;
    }
    return make_string(env, csv);
}

napi_value Abort(napi_env env, napi_callback_info) {
    g_shared.abort.store(true, std::memory_order_release);
    return undefined_value(env);
}

// True when text[index] starts a well-formed UTF-8 sequence; length receives
// the number of bytes it spans (1-4).
bool utf8_sequence_at(const std::string& text, std::size_t index,
                      std::size_t* length) {
    const unsigned char lead = static_cast<unsigned char>(text[index]);
    std::size_t need = 0;
    unsigned int codepoint = 0;
    if (lead >= 0xC2 && lead <= 0xDF) {
        need = 1;
        codepoint = lead & 0x1F;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        need = 2;
        codepoint = lead & 0x0F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        need = 3;
        codepoint = lead & 0x07;
    } else {
        return false;
    }
    if (index + need >= text.size()) {
        return false;
    }
    for (std::size_t step = 1; step <= need; ++step) {
        const unsigned char byte =
            static_cast<unsigned char>(text[index + step]);
        if ((byte & 0xC0) != 0x80) {
            return false;
        }
        codepoint = (codepoint << 6) | (byte & 0x3F);
    }
    // Reject overlong encodings, UTF-16 surrogates and out-of-range values:
    // those are invalid UTF-8 even though the continuation bytes are well
    // formed.
    if ((need == 2 && codepoint < 0x800) ||
        (need == 3 && codepoint < 0x10000) ||
        (codepoint >= 0xD800 && codepoint <= 0xDFFF) ||
        codepoint > 0x10FFFF) {
        return false;
    }
    *length = need + 1;
    return true;
}

// JSON escaping for the one free-text field below.  The note is built from
// fixed Chinese phrases plus numbers, but the escape keeps the payload valid
// JSON even if a future note gains a quote or a control character.
// A byte >= 0x80 used to be copied as-is, which turns the whole quality string
// into invalid JSON the moment it carries a stray non-UTF-8 byte (JSON.parse
// then rejects it, P2-6).  Valid UTF-8 sequences are passed through unchanged;
// anything else becomes U+FFFD.
std::string json_escape(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (std::size_t index = 0; index < text.size(); ++index) {
        const char raw = text[index];
        switch (raw) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default: {
                const unsigned char byte = static_cast<unsigned char>(raw);
                if (byte < 0x20) {
                    char escape[8] = {};
                    std::snprintf(escape, sizeof(escape), "\\u%04x",
                                  static_cast<unsigned>(byte));
                    out += escape;
                } else if (byte < 0x80) {
                    out.push_back(raw);
                } else {
                    std::size_t length = 0;
                    if (utf8_sequence_at(text, index, &length)) {
                        out.append(text, index, length);
                        index += length - 1;
                    } else {
                        out += "\\uFFFD";
                    }
                }
                break;
            }
        }
    }
    return out;
}

// Run result-quality telemetry (P1-7), as a JSON string so ArkTS can read it
// without a new native struct.  UI wiring is a separate task; the fields are
// exactly the counters the native side now maintains.
napi_value BenchQuality(napi_env env, napi_callback_info) {
    const int na_cells = g_shared.na_cells.load(std::memory_order_relaxed);
    const int single_side_na =
        g_shared.single_side_na.load(std::memory_order_relaxed);
    const int both_side_na =
        g_shared.both_side_na.load(std::memory_order_relaxed);
    const int thin_cells = g_shared.thin_cells.load(std::memory_order_relaxed);
    const int pin_failed_cells =
        g_shared.pin_failed_cells.load(std::memory_order_relaxed);
    const int budget_skips =
        g_shared.budget_skips.load(std::memory_order_relaxed);
    const int clock_dips = g_shared.clock_dips.load(std::memory_order_relaxed);
    const int discarded_rounds =
        g_shared.discarded_rounds.load(std::memory_order_relaxed);
    const int violations = g_shared.violations.load(std::memory_order_relaxed);
    const int quality_flags =
        g_shared.quality_flags.load(std::memory_order_relaxed);
    // P7-E7: same fix as the note builder above — max over per-core peaks.
    float peak_mhz = 0.0f;
    for (int peak_i = 0; peak_i < SharedState::kClockMaxCpu; ++peak_i) {
        peak_mhz = std::max(peak_mhz,
            static_cast<float>(
                g_shared.clock_core_peak_mhz[peak_i].load(
                    std::memory_order_relaxed)));
    }
    const float kept_mean_mhz =
        g_shared.clock_kept_mean_mhz.load(std::memory_order_relaxed);
    std::string note;
    {
        std::lock_guard<std::mutex> lock(g_shared.mutex);
        note = g_shared.quality_note;
    }
    char numbers[384] = {};
    std::snprintf(numbers, sizeof(numbers),
                  "{\"na_cells\":%d,\"single_side_na\":%d,\"both_side_na\":%d,"
                  "\"thin_cells\":%d,\"pin_failed_cells\":%d,\"budget_skips\":%d,"
                  "\"clock_dips\":%d,\"discarded_rounds\":%d,\"violations\":%d,"
                  "\"quality_flags\":%d,\"clock_peak_mhz\":%.2f,"
                  "\"clock_kept_mean_mhz\":%.2f,\"quality_note\":\"",
                  na_cells, single_side_na, both_side_na, thin_cells,
                  pin_failed_cells, budget_skips, clock_dips, discarded_rounds,
                  violations, quality_flags, static_cast<double>(peak_mhz),
                  static_cast<double>(kept_mean_mhz));
    std::string json = numbers;
    json += json_escape(note);
    json += "\"}";
    return make_string(env, json);
}

// ---------------------------------------------------------------------------
// diagReport() / diagEnable() - schema cl-diag-3
// ---------------------------------------------------------------------------
// Everything below reads sysfs / proc and the device-info NDK, and every read
// is written so a missing file (or a device without the NDK library) degrades
// to JSON null instead of failing the call: the report is the artefact a bug
// report attaches, so it must always come out as valid JSON.
std::string diag_read_text(const char* path) {
    std::string text;
    const int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return text;
    }
    char buffer[512];
    for (;;) {
        const ssize_t got = read(fd, buffer, sizeof(buffer));
        if (got <= 0) {
            break;
        }
        text.append(buffer, static_cast<std::size_t>(got));
        // /proc/self/status carries Cpus_allowed_list near its end, so the cap
        // has to be well above a typical sysfs one-liner.
        if (text.size() >= 16384) {
            break;
        }
    }
    close(fd);
    while (!text.empty()) {
        const char last = text.back();
        if (last == '\n' || last == '\r' || last == ' ' || last == '\t') {
            text.pop_back();
        } else {
            break;
        }
    }
    return text;
}

bool diag_read_int(const char* path, long long* out) {
    const std::string text = diag_read_text(path);
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    const long long value = std::strtoll(text.c_str(), &end, 10);
    if (end == text.c_str()) {
        return false;
    }
    *out = value;
    return true;
}

// HarmonyOS exposes device identity through libdeviceinfo_ndk.z.so.  It is
// resolved with dlsym rather than linked, so a build or a device without it
// simply reports null for those fields.
//
// The prototypes in deviceinfo.h are NOT uniform and that is what crashed the
// report on the device: the identity strings return "const char *", but the
// API-version family returns int (OH_GetSdkApiVersion, OH_GetFirstApiVersion,
// OH_GetDistributionOSApiVersion, OH_GetSdkMinorApiVersion,
// OH_GetSdkPatchApiVersion).  Calling one of those through the char* typedef
// handed back the small integer 26 as a pointer; std::string then called
// strlen() on address 0x1a and the process died with SIGSEGV(SEGV_MAPERR).
// The accessors below are split by declared return type, and every string
// pointer is validated before it is dereferenced, so a mis-declared symbol
// degrades to "unavailable" instead of killing the process.
constexpr std::uintptr_t kDiagMinUserAddress = 0x10000;
constexpr std::size_t kDiagMaxStringBytes = 512;

void* diag_deviceinfo_handle() {
    static void* handle = dlopen("libdeviceinfo_ndk.z.so", RTLD_NOW);
    return handle;
}

// const char* OH_GetXxx(void) - every identity symbol has this shape.
const char* diag_deviceinfo_text(const char* symbol) {
    void* handle = diag_deviceinfo_handle();
    if (handle == nullptr) {
        return nullptr;
    }
    using DiagTextGetter = const char* (*)();
    const auto getter = reinterpret_cast<DiagTextGetter>(dlsym(handle, symbol));
    if (getter == nullptr) {
        return nullptr;
    }
    const char* value = getter();
    if (value == nullptr) {
        return nullptr;
    }
    // An int-returning getter reached through this typedef yields a few dozen
    // as an "address".  Nothing below the minimum user address is a mapped
    // string, so refuse it instead of dereferencing it.
    if (reinterpret_cast<std::uintptr_t>(value) < kDiagMinUserAddress) {
        return nullptr;
    }
    return value;
}

// int OH_GetXxx(void) - the API-version family.  Returns false when the symbol
// is missing or the platform predates it.
bool diag_deviceinfo_int(const char* symbol, long long* out) {
    void* handle = diag_deviceinfo_handle();
    if (handle == nullptr) {
        return false;
    }
    using DiagIntGetter = int (*)();
    const auto getter = reinterpret_cast<DiagIntGetter>(dlsym(handle, symbol));
    if (getter == nullptr) {
        return false;
    }
    *out = static_cast<long long>(getter());
    return true;
}

// Bounded, validated string fetch: strnlen() instead of strlen() so a getter
// that points into a buffer without a terminator cannot run off the end of the
// mapping, and non-printable bytes are replaced so the escaped JSON stays valid.
std::string diag_deviceinfo(const char* symbol) {
    const char* value = diag_deviceinfo_text(symbol);
    if (value == nullptr) {
        return std::string();
    }
    const std::size_t length = ::strnlen(value, kDiagMaxStringBytes);
    std::string text;
    text.reserve(length);
    for (std::size_t index = 0; index < length; ++index) {
        const unsigned char byte = static_cast<unsigned char>(value[index]);
        if (byte < 0x20 || byte == 0x7f) {
            text.push_back(' ');
        } else {
            text.push_back(static_cast<char>(byte));
        }
    }
    return text;
}

// "apiLevel" is a JSON string in the report, so the int is formatted here
// instead of being fetched through the char* path.
std::string diag_api_level() {
    long long value = 0;
    if (!diag_deviceinfo_int("OH_GetSdkApiVersion", &value) || value < 0) {
        return std::string();
    }
    return std::to_string(value);
}

// "0-3,5" style CPU lists, as used by isolated / possible / present / online.
bool diag_list_has_cpu(const std::string& list, int cpu) {
    std::size_t start = 0;
    while (start < list.size()) {
        std::size_t end = list.find(',', start);
        if (end == std::string::npos) {
            end = list.size();
        }
        const std::string token = list.substr(start, end - start);
        const std::size_t dash = token.find('-');
        if (dash == std::string::npos) {
            if (std::atoi(token.c_str()) == cpu) {
                return true;
            }
        } else {
            const int first = std::atoi(token.substr(0, dash).c_str());
            const int last = std::atoi(token.substr(dash + 1).c_str());
            if (cpu >= first && cpu <= last) {
                return true;
            }
        }
        start = end + 1;
    }
    return false;
}

std::string diag_json_string_or_null(const std::string& value) {
    if (value.empty()) {
        return "null";
    }
    return "\"" + json_escape(value) + "\"";
}

std::string diag_json_float(float value) {
    if (!std::isfinite(value)) {
        return "null";
    }
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "%.4f", static_cast<double>(value));
    return std::string(buffer);
}

// task-270: one FINAL latency value as a JSON number.  Quantised, then printed
// with the export formatter, so a report can only contain 50 / 50.25 / 50.5 /
// 50.75 for the matrix, cells[].finalNs and threadPairs[].ns.  Raw samples keep
// using diag_json_float() above (4 decimals, original fraction).
std::string diag_json_ns(float value) {
    if (!std::isfinite(value)) {
        return "null";
    }
    return format_ns_final(value);
}

std::string diag_json_number(double value) {
    if (!std::isfinite(value)) {
        return "null";
    }
    char buffer[40] = {};
    std::snprintf(buffer, sizeof(buffer), "%.6g", value);
    return std::string(buffer);
}

std::string diag_json_int_or_null(bool present, long long value) {
    return present ? std::to_string(value) : std::string("null");
}

std::string diag_cpu_freq_path(int cpu, const char* leaf) {
    char path[128] = {};
    std::snprintf(path, sizeof(path),
                  "/sys/devices/system/cpu/cpu%d/cpufreq/%s", cpu, leaf);
    return std::string(path);
}

std::string diag_cpu_topology_path(int cpu, const char* leaf) {
    char path[160] = {};
    std::snprintf(path, sizeof(path),
                  "/sys/devices/system/cpu/cpu%d/topology/%s", cpu, leaf);
    return std::string(path);
}

// One core entry.  Fields a kernel does not expose stay null; the report is
// still valid JSON and still tells the reader which CPU it describes.
std::string diag_core_json(int cpu, const std::string& isolated) {
    const std::string online_text = diag_read_text(
        ("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/online").c_str());
    const bool online = online_text.empty() || online_text != "0";
    long long core_id = -1;
    const bool has_core_id = diag_read_int(
        diag_cpu_topology_path(cpu, "core_id").c_str(), &core_id);
    long long package_id = -1;
    const bool has_package_id = diag_read_int(
        diag_cpu_topology_path(cpu, "physical_package_id").c_str(), &package_id);
    const std::string thread_siblings =
        diag_read_text(diag_cpu_topology_path(cpu, "thread_siblings_list").c_str());
    const std::string core_siblings =
        diag_read_text(diag_cpu_topology_path(cpu, "core_siblings_list").c_str());
    long long max_freq = 0;
    bool has_max_freq = diag_read_int(
        diag_cpu_freq_path(cpu, "cpuinfo_max_freq").c_str(), &max_freq);
    if (!has_max_freq) {
        has_max_freq = diag_read_int(
            diag_cpu_freq_path(cpu, "scaling_max_freq").c_str(), &max_freq);
    }
    long long cur_freq = 0;
    const bool has_cur_freq = diag_read_int(
        diag_cpu_freq_path(cpu, "scaling_cur_freq").c_str(), &cur_freq);
    long long capacity = 0;
    const bool has_capacity = diag_read_int(
        ("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/cpu_capacity")
            .c_str(),
        &capacity);
    const bool is_isolated = diag_list_has_cpu(isolated, cpu);
    std::string entry = "{\"cpu\":";
    entry += std::to_string(cpu);
    entry += ",\"online\":";
    entry += online ? "true" : "false";
    entry += ",\"coreId\":";
    entry += diag_json_int_or_null(has_core_id, core_id);
    entry += ",\"packageId\":";
    entry += diag_json_int_or_null(has_package_id, package_id);
    entry += ",\"threadSiblings\":";
    entry += diag_json_string_or_null(thread_siblings);
    entry += ",\"coreSiblings\":";
    entry += diag_json_string_or_null(core_siblings);
    entry += ",\"maxFreqKhz\":";
    entry += diag_json_int_or_null(has_max_freq, max_freq);
    entry += ",\"curFreqKhz\":";
    entry += diag_json_int_or_null(has_cur_freq, cur_freq);
    entry += ",\"capacity\":";
    entry += diag_json_int_or_null(has_capacity, capacity);
    entry += ",\"isolated\":";
    entry += is_isolated ? "true" : "false";
    entry += ",\"parked\":";
    entry += (online && !is_isolated) ? "false" : "true";
    entry += "}";
    return entry;
}

std::string diag_thermal_json() {
    std::string array = "[";
    bool first = true;
    DIR* directory = opendir("/sys/class/thermal");
    if (directory != nullptr) {
        struct dirent* entry = nullptr;
        while ((entry = readdir(directory)) != nullptr) {
            if (std::strncmp(entry->d_name, "thermal_zone", 12) != 0) {
                continue;
            }
            const std::string base = std::string("/sys/class/thermal/") +
                                     entry->d_name;
            const std::string type = diag_read_text((base + "/type").c_str());
            long long temp = 0;
            if (!diag_read_int((base + "/temp").c_str(), &temp)) {
                continue;
            }
            if (!first) {
                array += ",";
            }
            first = false;
            array += "{\"zone\":";
            array += diag_json_string_or_null(entry->d_name);
            array += ",\"type\":";
            array += diag_json_string_or_null(type);
            array += ",\"tempC\":";
            array += diag_json_number(static_cast<double>(temp) / 1000.0);
            array += "}";
        }
        closedir(directory);
    }
    array += "]";
    return array;
}

std::string diag_power_json() {
    const std::string base = "/sys/class/power_supply/battery/";
    long long temp = 0;
    const bool has_temp = diag_read_int((base + "temp").c_str(), &temp);
    const std::string status = diag_read_text((base + "status").c_str());
    long long capacity = 0;
    const bool has_capacity = diag_read_int((base + "capacity").c_str(), &capacity);
    std::string json = "{";
    if (has_temp) {
        json += "\"batteryTempC\":" +
                diag_json_number(static_cast<double>(temp) / 10.0);
    } else {
        json += "\"batteryTempC\":null";
    }
    json += ",\"charging\":";
    if (status.empty()) {
        json += "null";
    } else {
        json += (status == "Charging" || status == "Full") ? "true" : "false";
    }
    json += ",\"capacityPct\":";
    json += diag_json_int_or_null(has_capacity, capacity);
    json += "}";
    return json;
}

int diag_count_processes() {
    DIR* directory = opendir("/proc");
    if (directory == nullptr) {
        return -1;
    }
    int count = 0;
    struct dirent* entry = nullptr;
    while ((entry = readdir(directory)) != nullptr) {
        const char* name = entry->d_name;
        if (name[0] == '\0') {
            continue;
        }
        bool numeric = true;
        for (const char* cursor = name; *cursor != '\0'; ++cursor) {
            if (*cursor < '0' || *cursor > '9') {
                numeric = false;
                break;
            }
        }
        if (numeric) {
            ++count;
        }
    }
    closedir(directory);
    return count;
}

std::string diag_core_freqs_json() {
    std::string array = "[";
    const int cpu_total = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF));
    for (int cpu = 0; cpu < cpu_total && cpu < 256; ++cpu) {
        long long khz = 0;
        const bool ok = diag_read_int(
            diag_cpu_freq_path(cpu, "scaling_cur_freq").c_str(), &khz);
        if (ok && cpu >= 0 && cpu < 256) {
            std::lock_guard<std::mutex> lock(g_diag_freq_mutex);
            if (g_diag_freq_max_khz[cpu] < khz) {
                g_diag_freq_max_khz[cpu] = khz;
            }
            if (g_diag_freq_min_khz[cpu] == 0 || g_diag_freq_min_khz[cpu] > khz) {
                g_diag_freq_min_khz[cpu] = khz;
            }
        }
        if (cpu != 0) {
            array += ",";
        }
        array += ok ? std::to_string(khz) : std::string("null");
    }
    array += "]";
    return array;
}

// P10-E: 读 /proc/meminfo 的某个 kB 字段；读不到返回 -1（JSON 里写 null，不写 0 假值）。
long long diag_meminfo_kb(const char* key) {
    const std::string text = diag_read_text("/proc/meminfo");
    const std::string needle(key);
    const std::size_t at = text.find(needle);
    if (at == std::string::npos) {
        return -1;
    }
    const char* cursor = text.c_str() + at + needle.size();
    while (*cursor == ' ' || *cursor == '\t') {
        ++cursor;
    }
    const long long value = std::strtoll(cursor, nullptr, 10);
    return value > 0 ? value : -1;
}

// P10-E: 采样瞬间的 CPU / 电池峰值温度：只升不降，供 analysis 判定热降频。
void diag_track_thermal_peaks() {
    DIR* directory = opendir("/sys/class/thermal");
    if (directory != nullptr) {
        struct dirent* entry = nullptr;
        while ((entry = readdir(directory)) != nullptr) {
            if (std::strncmp(entry->d_name, "thermal_zone", 12) != 0) {
                continue;
            }
            const std::string path =
                std::string("/sys/class/thermal/") + entry->d_name + "/temp";
            long long milli = 0;
            if (!diag_read_int(path.c_str(), &milli)) {
                continue;
            }
            const double celsius = static_cast<double>(milli) / 1000.0;
            double previous = g_diag_peak_thermal_c.load(std::memory_order_relaxed);
            while (celsius > previous &&
                   !g_diag_peak_thermal_c.compare_exchange_weak(previous, celsius)) {
            }
        }
        closedir(directory);
    }
    long long batt = 0;
    if (diag_read_int("/sys/class/power_supply/battery/temp", &batt)) {
        const double celsius = static_cast<double>(batt) / 10.0;
        double previous = g_diag_peak_batt_c.load(std::memory_order_relaxed);
        while (celsius > previous &&
               !g_diag_peak_batt_c.compare_exchange_weak(previous, celsius)) {
        }
    }
}

// P10-E: 进程 CPU 占用 top5（开机以来 tick 占比，用于判断谁在干扰，不追求瞬时精度）。
std::string diag_top_processes_json() {
    struct ProcRow {
        int pid;
        long long ticks;
        std::string name;
    };
    std::vector<ProcRow> rows;
    long long total_ticks = 0;
    {
        const std::string stat = diag_read_text("/proc/stat");
        if (!stat.empty() && stat.compare(0, 4, "cpu ") == 0) {
            const std::size_t end = stat.find('\n');
            const std::string first =
                end == std::string::npos ? stat : stat.substr(0, end);
            const char* cursor = first.c_str() + 4;
            char* stop = nullptr;
            while (*cursor != '\0') {
                const long long value = std::strtoll(cursor, &stop, 10);
                if (stop == cursor) {
                    break;
                }
                total_ticks += value;
                cursor = stop;
            }
        }
    }
    DIR* directory = opendir("/proc");
    if (directory != nullptr) {
        struct dirent* entry = nullptr;
        while ((entry = readdir(directory)) != nullptr) {
            const char* name = entry->d_name;
            if (name[0] < '1' || name[0] > '9') {
                continue;
            }
            bool numeric = true;
            for (const char* ch = name; *ch != '\0'; ++ch) {
                if (*ch < '0' || *ch > '9') {
                    numeric = false;
                    break;
                }
            }
            if (!numeric) {
                continue;
            }
            const std::string base = std::string("/proc/") + name;
            const std::string stat = diag_read_text((base + "/stat").c_str());
            if (stat.empty()) {
                continue;
            }
            const std::size_t close_at = stat.rfind(')');
            const std::size_t open_at = stat.find('(');
            if (close_at == std::string::npos || open_at == std::string::npos ||
                open_at > close_at) {
                continue;
            }
            ProcRow row;
            row.pid = std::atoi(name);
            row.name = stat.substr(open_at + 1, close_at - open_at - 1);
            // ')' 之后：state 是第 3 个字段；utime / stime 是第 14 / 15 个。
            const char* cursor = stat.c_str() + close_at + 1;
            int field = 2;
            long long utime = 0;
            long long stime = 0;
            char* stop = nullptr;
            while (*cursor != '\0' && field < 15) {
                while (*cursor == ' ') {
                    ++cursor;
                }
                if (field == 13) {
                    utime = std::strtoll(cursor, &stop, 10);
                } else if (field == 14) {
                    stime = std::strtoll(cursor, &stop, 10);
                } else {
                    (void)std::strtoll(cursor, &stop, 10);
                }
                if (stop == cursor) {
                    break;
                }
                cursor = stop;
                ++field;
            }
            row.ticks = utime + stime;
            rows.push_back(row);
        }
        closedir(directory);
    }
    std::sort(rows.begin(), rows.end(),
              [](const ProcRow& a, const ProcRow& b) { return a.ticks > b.ticks; });
    std::string json = "[";
    const std::size_t keep = rows.size() < 5 ? rows.size() : 5;
    for (std::size_t index = 0; index < keep; ++index) {
        if (index != 0) {
            json += ",";
        }
        json += "{\"pid\":";
        json += std::to_string(rows[index].pid);
        json += ",\"name\":";
        json += diag_json_string_or_null(rows[index].name);
        json += ",\"ticks\":";
        json += std::to_string(rows[index].ticks);
        json += ",\"cpuSharePct\":";
        json += total_ticks > 0
                    ? diag_json_number(100.0 * static_cast<double>(rows[index].ticks) /
                                       static_cast<double>(total_ticks))
                    : std::string("null");
        json += "}";
    }
    json += "]";
    return json;
}

// P10-E: 缓存层次（cpu0 的 index*）：解释延迟量级与共享关系。
std::string diag_cache_json() {
    std::string array = "[";
    bool first = true;
    for (int index = 0; index < 8; ++index) {
        const std::string base = "/sys/devices/system/cpu/cpu0/cache/index" +
                                 std::to_string(index) + "/";
        long long level = 0;
        if (!diag_read_int((base + "level").c_str(), &level)) {
            continue;
        }
        long long line = 0;
        const bool has_line =
            diag_read_int((base + "coherency_line_size").c_str(), &line);
        long long ways = 0;
        const bool has_ways =
            diag_read_int((base + "ways_of_associativity").c_str(), &ways);
        if (!first) {
            array += ",";
        }
        first = false;
        array += "{\"level\":";
        array += std::to_string(level);
        array += ",\"type\":";
        array += diag_json_string_or_null(diag_read_text((base + "type").c_str()));
        array += ",\"sizeText\":";
        array += diag_json_string_or_null(diag_read_text((base + "size").c_str()));
        array += ",\"coherencyLineSize\":";
        array += diag_json_int_or_null(has_line, line);
        array += ",\"waysOfAssociativity\":";
        array += diag_json_int_or_null(has_ways, ways);
        array += ",\"sharedCpuList\":";
        array += diag_json_string_or_null(
            diag_read_text((base + "shared_cpu_list").c_str()));
        array += "}";
    }
    array += "]";
    return array;
}

// P10-E: 导出时的额外静态信息：缓存层次 / 内核 / 构建身份 / 页大小。
std::string diag_extra_json() {
    std::string json = "{\"cache\":";
    json += diag_cache_json();
    json += ",\"kernelVersion\":";
    json += diag_json_string_or_null(diag_read_text("/proc/version"));
    json += ",\"pageSizeBytes\":";
    json += std::to_string(static_cast<long long>(sysconf(_SC_PAGESIZE)));
    json += ",\"buildType\":";
#ifdef NDEBUG
    json += "\"release\"";
#else
    json += "\"debug\"";
#endif
    json += ",\"compiler\":";
    json += diag_json_string_or_null(std::string("clang ") + __VERSION__);
    json += ",\"pointerBits\":";
    json += std::to_string(static_cast<long long>(sizeof(void*) * 8));
    json += ",\"buildDate\":";
    json += diag_json_string_or_null(std::string(__DATE__) + " " + __TIME__);
    json += "}";
    return json;
}
std::string diag_collect_env_json(const char* phase) {
    std::string json = "{\"phase\":";
    json += diag_json_string_or_null(phase);
    json += ",\"tMs\":";
    {
        std::lock_guard<std::mutex> lock(g_diag_mutex);
        json += std::to_string(
            g_diag_started_ms > 0 ? steady_now_ns() / 1000000 - g_diag_started_ms
                                  : 0);
    }
    const std::string load_text = diag_read_text("/proc/loadavg");
    json += ",\"loadavg\":";
    json += diag_json_string_or_null(load_text);
    double loads[3] = {NAN, NAN, NAN};
    long long running = -1;
    long long threads_total = -1;
    {
        std::string token;
        int token_index = 0;
        for (std::size_t at = 0; at <= load_text.size(); ++at) {
            const char ch = at < load_text.size() ? load_text[at] : ' ';
            if (ch == ' ' || ch == '\n' || ch == '\t') {
                if (!token.empty()) {
                    if (token_index < 3) {
                        loads[token_index] = std::strtod(token.c_str(), nullptr);
                    } else if (token_index == 3) {
                        const std::size_t slash = token.find('/');
                        if (slash != std::string::npos) {
                            running = std::strtoll(
                                token.substr(0, slash).c_str(), nullptr, 10);
                            threads_total = std::strtoll(
                                token.substr(slash + 1).c_str(), nullptr, 10);
                        }
                    }
                    ++token_index;
                    token.clear();
                }
            } else {
                token.push_back(ch);
            }
        }
    }
    json += ",\"load1\":";
    json += std::isnan(loads[0]) ? std::string("null") : diag_json_number(loads[0]);
    json += ",\"load5\":";
    json += std::isnan(loads[1]) ? std::string("null") : diag_json_number(loads[1]);
    json += ",\"load15\":";
    json += std::isnan(loads[2]) ? std::string("null") : diag_json_number(loads[2]);
    json += ",\"tasksRunning\":";
    json += running >= 0 ? std::to_string(running) : std::string("null");
    json += ",\"tasksTotal\":";
    json += threads_total >= 0 ? std::to_string(threads_total)
                               : std::string("null");
    const int process_count = diag_count_processes();
    json += ",\"processes\":";
    json += process_count >= 0 ? std::to_string(process_count)
                              : std::string("null");
    json += ",\"memAvailableKb\":";
    {
        const std::string meminfo = diag_read_text("/proc/meminfo");
        const std::string key = "MemAvailable:";
        const std::size_t at = meminfo.find(key);
        long long available_kb = -1;
        if (at != std::string::npos) {
            const char* cursor = meminfo.c_str() + at + key.size();
            while (*cursor == ' ' || *cursor == '\t') {
                ++cursor;
            }
            available_kb = std::strtoll(cursor, nullptr, 10);
        }
        json += available_kb >= 0 ? std::to_string(available_kb)
                                  : std::string("null");
    }
    const std::string freqs_json = diag_core_freqs_json();
    json += ",\"coresFreqKhz\":";
    json += freqs_json;
    json += ",\"pressureCpu\":";
    json += diag_json_string_or_null(diag_read_text("/proc/pressure/cpu"));
    json += ",\"pageSizeBytes\":";
    json += std::to_string(static_cast<long long>(sysconf(_SC_PAGESIZE)));
    json += ",\"memTotalKb\":";
    json += diag_json_int_or_null(diag_meminfo_kb("MemTotal:") > 0,
                                  diag_meminfo_kb("MemTotal:"));
    json += ",\"memFreeKb\":";
    json += diag_json_int_or_null(diag_meminfo_kb("MemFree:") > 0,
                                  diag_meminfo_kb("MemFree:"));
    json += ",\"topProcesses\":";
    json += diag_top_processes_json();
    const std::string kernel_text = diag_read_text("/proc/version");
    json += ",\"kernelVersion\":";
    json += diag_json_string_or_null(kernel_text);
    diag_track_thermal_peaks();
    const std::string thermal_json = diag_thermal_json();
    const std::string power_json = diag_power_json();
    json += ",\"thermal\":";
    json += thermal_json;
    json += ",\"power\":";
    json += power_json;
    json += ",\"errors\":[";
    {
        std::string error_items;
        bool first_error = true;
        const auto add_error = [&json, &first_error, &error_items](
                                   const char* item, const char* path,
                                   const char* error) {
            if (!first_error) {
                json += ",";
            }
            if (!error_items.empty()) {
                error_items += ", ";
            }
            error_items += item;
            first_error = false;
            json += "{\"item\":";
            json += diag_json_string_or_null(item);
            json += ",\"path\":";
            json += diag_json_string_or_null(path);
            json += ",\"error\":";
            json += diag_json_string_or_null(error);
            json += "}";
        };
        if (load_text.empty()) {
            add_error("loadavg", "/proc/loadavg", "read-failed");
        }
        if (process_count <= 1) {
            add_error("processes", "/proc", "listing-denied-or-self-only");
        }
        if (freqs_json.find_first_not_of("[],null") == std::string::npos) {
            add_error("coresFreqKhz",
                      "/sys/devices/system/cpu/cpu*/cpufreq/scaling_cur_freq",
                      "read-failed");
        }
        if (thermal_json == "[]" || thermal_json == "{}") {
            add_error("thermal", "/sys/class/thermal/thermal_zone*",
                      "read-failed");
        }
        if (power_json.find("\"capacityPct\":null") != std::string::npos) {
            add_error("power", "/sys/class/power_supply/battery", "read-failed");
        }
        if (kernel_text.empty()) {
            add_error("kernelVersion", "/proc/version", "read-failed");
        }
        std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
        g_diag_env_error_items = error_items;
    }
    json += "]}";
    return json;
}

void diag_env_sampler_stop() {
    g_diag_env_stop.store(true, std::memory_order_relaxed);
    if (g_diag_env_thread.joinable()) {
        g_diag_env_thread.join();
    }
}

void diag_env_sampler_start() {
    diag_env_sampler_stop();
    if (!g_diag_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    {
        DiagEnvSampleRecord first;
        first.phase = "before";
        first.json = diag_collect_env_json("before");
        std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
        g_diag_env_samples.push_back(first);
    }
    g_diag_env_stop.store(false, std::memory_order_relaxed);
    g_diag_env_thread = std::thread([]() {
        for (int tick = 0; tick < 48; ++tick) {
            for (int slice = 0; slice < 50; ++slice) {
                if (g_diag_env_stop.load(std::memory_order_relaxed)) {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (g_diag_env_stop.load(std::memory_order_relaxed)) {
                return;
            }
            DiagEnvSampleRecord sample;
            sample.phase = "during";
            {
                std::lock_guard<std::mutex> lock(g_diag_mutex);
                sample.t_ms =
                    g_diag_started_ms > 0
                        ? steady_now_ns() / 1000000 - g_diag_started_ms
                        : 0;
            }
            sample.json = diag_collect_env_json("during");
            std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
            g_diag_env_samples.push_back(sample);
        }
    });
}

std::string diag_affinity_selfcheck_json(const std::vector<int>& cpus) {
    cpu_set_t original;
    CPU_ZERO(&original);
    const bool have_original = sched_getaffinity(0, sizeof(original), &original) == 0;
    bool all_ok = have_original;
    std::string json = "{\"allOk\":";
    std::string entries;
    bool first_entry = true;
    for (std::size_t index = 0; index < cpus.size(); ++index) {
        const int cpu = cpus[index];
        cpu_set_t target;
        CPU_ZERO(&target);
        CPU_SET(cpu, &target);
        errno = 0;
        const int set_rc = sched_setaffinity(0, sizeof(target), &target);
        const int set_errno = set_rc == 0 ? 0 : errno;
        bool read_ok = false;
        int read_errno = 0;
        int landed_count = 0;
        int landed_cpu = -1;
        if (set_rc == 0) {
            cpu_set_t back;
            CPU_ZERO(&back);
            errno = 0;
            read_ok = sched_getaffinity(0, sizeof(back), &back) == 0;
            if (!read_ok) {
                read_errno = errno;
            } else {
                for (int candidate = 0; candidate < CPU_SETSIZE; ++candidate) {
                    if (CPU_ISSET(candidate, &back)) {
                        ++landed_count;
                        if (landed_cpu < 0) {
                            landed_cpu = candidate;
                        }
                    }
                }
            }
        }
        const bool entry_ok =
            set_rc == 0 && read_ok && landed_count == 1 && landed_cpu == cpu;
        if (!entry_ok) {
            all_ok = false;
        }
        {
            std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
            DiagAffEntry aff;
            aff.cpu = cpu;
            aff.ok = entry_ok;
            aff.set_ok = set_rc == 0;
            aff.read_ok = read_ok;
            aff.set_errno = set_errno;
            aff.read_errno = read_errno;
            aff.landed_count = landed_count;
            aff.landed_cpu = landed_cpu;
            g_diag_aff_entries.push_back(aff);
        }
        std::string entry = "{\"cpu\":";
        entry += std::to_string(cpu);
        entry += ",\"setOk\":";
        entry += set_rc == 0 ? "true" : "false";
        entry += ",\"setErrno\":";
        entry += std::to_string(set_errno);
        entry += ",\"readOk\":";
        entry += read_ok ? "true" : "false";
        entry += ",\"readErrno\":";
        entry += std::to_string(read_errno);
        entry += ",\"landedCount\":";
        entry += std::to_string(landed_count);
        entry += ",\"landedCpu\":";
        entry += landed_cpu >= 0 ? std::to_string(landed_cpu)
                                 : std::string("null");
        entry += ",\"ok\":";
        entry += entry_ok ? "true" : "false";
        entry += "}";
        if (!first_entry) {
            entries += ",";
        }
        first_entry = false;
        entries += entry;
        if (have_original) {
            sched_setaffinity(0, sizeof(original), &original);
        }
    }
    if (have_original) {
        sched_setaffinity(0, sizeof(original), &original);
    }
    json += all_ok ? "true" : "false";
    json += ",\"cpus\":[";
    json += entries;
    json += "]}";
    return json;
}

napi_value DiagEnable(napi_env env, napi_callback_info info) {
    std::size_t argc = 1;
    napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    bool enabled = false;
    if (argc >= 1 && argv[0] != nullptr) {
        napi_get_value_bool(env, argv[0], &enabled);
    }
    g_diag_enabled.store(enabled, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_diag_mutex);
        g_diag_cells.clear();
        g_diag_timeline.clear();
    }
    if (enabled) {
        // task-191: every diagnostic round starts from a clean slate.
        diag_reset_extras();
        diag_timeline("diag-enable", "");
    } else {
        // Never leave the 5 s sampler running after diag is turned off.
        diag_env_sampler_stop();
    }
    return undefined_value(env);
}

// P9-D: a 0 MHz clock field means "not sampled"; export null, not 0.
std::string diag_json_positive_or_null(float value) {
    return value > 0.0f ? diag_json_float(value) : std::string("null");
}

// P9-E: one cell as JSON.  Extracted from DiagReport so the export can
// serialise the cells before the quality note is written and say exactly how
// many of them the 1.8 MB size cap dropped.
std::string diag_cell_json(const DiagCell& cell) {
    std::string json;
    // P10-C: one source of truth for the cell counters.  These are summed from
    // the two direction records, never from a second per-pass accumulator.
    const int dir_pin_attempts =
        cell.dirs[0].pin_attempts + cell.dirs[1].pin_attempts;
    const int dir_pin_failures =
        cell.dirs[0].pin_failures + cell.dirs[1].pin_failures;
    const int dir_landings_collided =
        cell.dirs[0].landings_collided + cell.dirs[1].landings_collided;
    json += "{\"row\":";
    json += std::to_string(cell.row);
    json += ",\"column\":";
    json += std::to_string(cell.column);
    json += ",\"cpuA\":";
    json += std::to_string(cell.cpu_a);
    json += ",\"cpuB\":";
    json += std::to_string(cell.cpu_b);
    json += ",\"samePhysical\":";
    json += cell.same_physical ? "true" : "false";
    json += ",\"primePair\":";
    json += cell.prime_pair ? "true" : "false";
    json += ",\"crossCluster\":";
    json += cell.cross_cluster ? "true" : "false";
    json += ",\"finalNs\":";
    json += diag_json_ns(cell.final_ns);
    json += ",\"naReason\":";
    json += diag_json_string_or_null(cell.na_reason);
    // P8-A: per-pass bookkeeping, so an accepted pass that a later
    // failed retry could not erase is still visible as evidence.
    json += ",\"acceptedPasses\":";
    json += std::to_string(cell.accepted_passes);
    json += ",\"failedPasses\":";
    json += std::to_string(cell.failed_passes);
    json += ",\"pinAttemptsTotal\":";
    json += std::to_string(dir_pin_attempts);
    json += ",\"pinFailuresTotal\":";
    json += std::to_string(dir_pin_failures);
    json += ",\"landingsCollided\":";
    json += std::to_string(dir_landings_collided);
    json += ",\"dirs\":[";
    for (int dir_index = 0; dir_index < 2; ++dir_index) {
        if (dir_index != 0) {
            json += ",";
        }
        const DiagDir& dir = cell.dirs[dir_index];
        json += "{\"reverse\":";
        json += dir.reverse ? "true" : "false";
        json += ",\"ns\":";
        json += diag_json_float(dir.ns);
        json += ",\"naReason\":";
        json += diag_json_string_or_null(dir.na_reason);
        // P10-B: the pin errno and the kernel's affinity readback for this
        // direction.  errno null = never attempted; allowed "[-1]" = readback
        // failed, never omitted.
        json += ",\"errno\":";
        json += dir.pin_errno_valid ? std::to_string(dir.pin_errno)
                                    : std::string("null");
        json += ",\"wallMs\":";
        json += std::to_string(dir.wall_ms);
        json += ",\"keptRounds\":";
        json += std::to_string(dir.kept_rounds);
        json += ",\"discardedRounds\":";
        json += std::to_string(dir.discarded_rounds);
        json += ",\"iterationsUsed\":";
        json += std::to_string(dir.iterations_used);
        json += ",\"quantumNs\":";
        json += diag_json_float(dir.quantum_ns);
        json += ",\"levels\":";
        json += std::to_string(dir.levels);
        json += ",\"pinAttempts\":";
        json += std::to_string(dir.pin_attempts);
        json += ",\"pinFailures\":";
        json += std::to_string(dir.pin_failures);
        json += ",\"landedA\":";
        json += std::to_string(dir.landed_a);
        json += ",\"landedB\":";
        json += std::to_string(dir.landed_b);
        json += ",\"mhzBefore\":";
        json += std::to_string(static_cast<long long>(dir.mhz_before));
        json += ",\"mhzDuring\":";
        json += std::to_string(static_cast<long long>(dir.mhz_during));
        json += ",\"mhzAfter\":";
        json += std::to_string(static_cast<long long>(dir.mhz_after));
        json += ",\"retryWasteMs\":";
        json += std::to_string(dir.retry_waste_ms);
        json += ",\"coarseSteps\":";
        json += std::to_string(dir.coarse_steps);
        json += ",\"confidence\":";
        json += diag_json_string_or_null(dir.confidence);
        // P8-D: pin evidence.  reqMask* is the affinity code the
        // direction actually asked for, allowed* the mask the kernel
        // read back, targetCore* the physical core it expected,
        // windowWaitMs how much of the direction wall went into the
        // retry window, pairCalls how many run_pair() calls the
        // direction really made.
        json += ",\"reqMaskA\":";
        json += std::to_string(dir.req_mask_a);
        json += ",\"reqMaskB\":";
        json += std::to_string(dir.req_mask_b);
        json += ",\"allowedA\":";
        json += diag_json_string_or_null(dir.allowed_a);
        json += ",\"allowedB\":";
        json += diag_json_string_or_null(dir.allowed_b);
        json += ",\"targetCoreA\":";
        json += std::to_string(dir.target_core_a);
        json += ",\"targetCoreB\":";
        json += std::to_string(dir.target_core_b);
        json += ",\"windowWaitMs\":";
        json += std::to_string(dir.window_wait_ms);
        json += ",\"pairCalls\":";
        json += std::to_string(dir.pair_calls);
        json += ",\"landingsCollided\":";
        json += std::to_string(dir.landings_collided);
        // P9-D: per-direction clock evidence.  The old slotMhz* keys are kept
        // for compatibility; slotMinMhz/slotMaxMhz are the same values under
        // the names the audit asked for.  A value of 0 means "not sampled"
        // and is exported as null.
        json += ",\"clock\":{\"slotMhzMin\":";
        json += diag_json_positive_or_null(dir.clock.slot_min_mhz);
        json += ",\"slotMhzMed\":";
        json += diag_json_positive_or_null(dir.clock.slot_med_mhz);
        json += ",\"slotMhzMax\":";
        json += diag_json_positive_or_null(dir.clock.slot_max_mhz);
        json += ",\"slotMinMhz\":";
        json += diag_json_positive_or_null(dir.clock.slot_min_mhz);
        json += ",\"slotMaxMhz\":";
        json += diag_json_positive_or_null(dir.clock.slot_max_mhz);
        json += ",\"refPeakMhz\":";
        json += diag_json_positive_or_null(dir.clock.ref_peak_mhz);
        json += ",\"dropsStrict\":";
        json += std::to_string(dir.clock.drops_strict);
        json += ",\"dropsRelaxed\":";
        json += std::to_string(dir.clock.drops_relaxed);
        json += ",\"softAccepts\":";
        json += std::to_string(dir.clock.soft_accepts);
        json += "}}";
    }
    json += "]}";
    return json;
}

// The whole snapshot as one JSON string.  Built by hand (no JSON library is
// linked in this module) with every string escaped; the size is capped at
// 1.8 MB by dropping trailing cells, and cellsTruncated/cellsKept/cellsDropped
// record exactly how many survived.
// P10-E: 自动结论。用户只发一个 JSON 过来，报告自己必须指出问题在哪。
std::string diag_analysis_json(long long na_cells, long long cells_total,
                               int matrix_n, bool ran, long long elapsed_ms,
                               unsigned quality_flags) {
    struct Finding {
        std::string severity;
        std::string code;
        std::string title;
        std::string detail;
        std::string cpus;
        std::string action;
    };
    std::vector<Finding> findings;
    const auto add = [&findings](const char* severity, const char* code,
                                 const std::string& title, const std::string& detail,
                                 const std::string& cpus, const std::string& action) {
        Finding item;
        item.severity = severity;
        item.code = code;
        item.title = title;
        item.detail = detail;
        item.cpus = cpus;
        item.action = action;
        findings.push_back(item);
    };

    // 1) 绑定自检：内核拒绝掩码或把线程重定向到别的核。
    std::string aff_fail_cpus;
    int aff_fail_count = 0;
    int aff_checked = 0;
    {
        std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
        for (const DiagAffEntry& entry : g_diag_aff_entries) {
            ++aff_checked;
            if (entry.ok) {
                continue;
            }
            ++aff_fail_count;
            if (!aff_fail_cpus.empty()) {
                aff_fail_cpus += ",";
            }
            aff_fail_cpus += std::to_string(entry.cpu);
        }
    }
    if (aff_fail_count > 0) {
        add("error", "PIN_MASK_REJECTED", "部分 CPU 拒绝绑定掩码或落点不符",
            "逐核自检 " + std::to_string(aff_checked) + " 个 CPU，其中 " +
                std::to_string(aff_fail_count) +
                " 个失败（errno 见 affinitySelfCheck；内核可能 park 了整簇或改写了掩码）",
            "[" + aff_fail_cpus + "]",
            "这些核参与的方向会 N/A；换未 park 的核重跑，或把该簇从矩阵里排除");
    }

    // 1b) 同核对照：本机能不能用双线程法测对角线。
    {
        std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
        if (!g_diag_same_core.empty()) {
            int ok_count = 0;
            int no_smt = 0;
            int other = 0;
            std::string failed_cpus;
            for (const DiagSameCoreRecord& rec : g_diag_same_core) {
                if (rec.ok) {
                    ++ok_count;
                    continue;
                }
                if (rec.reason == "no-smt-sibling") {
                    ++no_smt;
                } else {
                    ++other;
                }
                if (!failed_cpus.empty()) {
                    failed_cpus += ",";
                }
                failed_cpus += std::to_string(rec.cpu);
            }
            if (ok_count == 0 && no_smt > 0 && other == 0) {
                add("info", "SAME_CORE_UNAVAILABLE",
                    "本机无法测量同核（对角线）延迟",
                    "所有物理核都没有 SMT 兄弟线程（no-smt-sibling），双线程同核法不可用；"
                    "跨核矩阵数值不受影响，诊断关闭时的行为与数值也不受影响。",
                    "[" + failed_cpus + "]",
                    "需要同核对照时请在有 SMT 的设备上重跑；本机只参考跨核数值");
            } else if (ok_count == 0) {
                add("warn", "SAME_CORE_FAILED", "同核对照测量全部失败",
                    "同核扫描没有拿到有效数值（no-smt-sibling=" +
                        std::to_string(no_smt) + "，其它=" +
                        std::to_string(other) + "）",
                    "[" + failed_cpus + "]",
                    "看 sameCore[].reason；若为 pin 失败，参考绑核自检那一条");
            }
        }
    }

    // 1c) 环境采集覆盖率：哪些项被系统拒绝。
    {
        std::string env_errors;
        {
            std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
            env_errors = g_diag_env_error_items;
        }
        if (!env_errors.empty()) {
            add("warn", "ENV_COLLECTION_PARTIAL",
                "部分环境采集项被系统拒绝",
                "以下字段为 null，具体 path 见 envSamples[].errors：" + env_errors +
                    "。这些项不影响线程延迟矩阵与结论，但会减少定位热/负载问题的手段。",
                "[]",
                "模拟器或受限沙箱常见；在真机上重跑通常能读到负载、频率与温度");
        }
    }

    // 2) 热降频：温度峰值 + 每核频率跌落。
    const double peak_thermal =
        g_diag_peak_thermal_c.load(std::memory_order_relaxed);
    const double peak_batt = g_diag_peak_batt_c.load(std::memory_order_relaxed);
    if (peak_thermal >= 85.0 || peak_batt >= 45.0) {
        add("error", "THERMAL_THROTTLE", "测试期间温度过高，存在明显降频",
            "峰值 " + std::to_string(peak_thermal) + "C（SOC）/ " +
                std::to_string(peak_batt) + "C（电池），已超过安全阈值",
            "[]", "冷却到室温后重跑；对照 envSamples 里的 thermal 看温度何时冲高");
    } else if (peak_thermal >= 75.0 || peak_batt >= 42.0) {
        add("warn", "THERMAL_THROTTLE", "测试期间温度偏高",
            "峰值 " + std::to_string(peak_thermal) + "C（SOC）/ " +
                std::to_string(peak_batt) + "C（电池）",
            "[]", "若数值比历史偏低，先冷却再跑一次确认");
    }
    int dropped_cores = 0;
    std::string dropped_list;
    long long lowest_freq = -1;
    long long highest_freq = -1;
    {
        std::lock_guard<std::mutex> lock(g_diag_freq_mutex);
        for (int cpu = 0; cpu < 256; ++cpu) {
            const long long low = g_diag_freq_min_khz[cpu];
            const long long high = g_diag_freq_max_khz[cpu];
            if (low <= 0 || high <= 0) {
                continue;
            }
            if (lowest_freq < 0 || low < lowest_freq) {
                lowest_freq = low;
            }
            if (high > highest_freq) {
                highest_freq = high;
            }
            if (low * 100 < high * 70) {
                ++dropped_cores;
                if (!dropped_list.empty()) {
                    dropped_list += ",";
                }
                dropped_list += std::to_string(cpu);
            }
        }
    }
    if (dropped_cores > 0) {
        add("warn", "CLOCK_THROTTLE", "有核心在测试期间明显跌频",
            std::to_string(dropped_cores) + " 个核的最低频率低于自身峰值的 70%（" +
                std::to_string(lowest_freq) + "~" + std::to_string(highest_freq) +
                " kHz）",
            "[" + dropped_list + "]",
            "同一台机器两次耗时不一时优先看这一条；冷却后重跑对比");
    }

    // 3) 采样漂移：重复测量的离散度。
    int drift_dirs = 0;
    int repeated_dirs = 0;
    int skipped_dirs = 0;
    double worst_cv = 0.0;
    std::string drift_text;
    {
        std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
        for (const DiagRepeatRecord& record : g_diag_repeats) {
            if (!record.skip.empty()) {
                ++skipped_dirs;
                continue;
            }
            if (record.repeats < 3) {
                continue;
            }
            ++repeated_dirs;
            const double mean = record.mean_ns;
            if (!(mean > 0.0) || !std::isfinite(record.stddev_ns)) {
                continue;
            }
            const double cv = record.stddev_ns / mean;
            if (cv > worst_cv) {
                worst_cv = cv;
            }
            if (cv > 0.35 && drift_dirs < 6) {
                ++drift_dirs;
                if (!drift_text.empty()) {
                    drift_text += ",";
                }
                drift_text += "(" + std::to_string(record.row) + "," +
                              std::to_string(record.column) +
                              (record.reverse ? ",rev)" : ",fwd)");
            }
        }
    }
    if (drift_dirs > 0) {
        add("warn", "SAMPLE_DRIFT", "部分方向重复测量离散度过大",
            std::to_string(drift_dirs) + " 个方向变异系数 > 35%（最大 " +
                std::to_string(worst_cv) + "，已重复 " +
                std::to_string(repeated_dirs) + " 个方向）",
            "[" + drift_text + "]",
            "先看同组内的相对差异；这种方向多半被噪声或线程迁移污染");
    }
    if (skipped_dirs > 0) {
        add("info", "REPEAT_SKIPPED", "部分方向的重复测量被跳过",
            std::to_string(skipped_dirs) +
                " 个方向因 60 s 预算或绑核失败没有完成 3 遍",
            "[]", "需要更稳的统计时，缩小矩阵规模后重跑诊断轮");
    }

    // 4) 时间归因：七段之和必须等于 elapsedMs。
    long long stage_sum = 0;
    bool any_stage = false;
    const std::atomic<long long>* stage_atoms[7] = {
        &g_diag_stage_setup_ms,   &g_diag_stage_pin_wait_ms,
        &g_diag_stage_measure_ms, &g_diag_stage_recovery_ms,
        &g_diag_stage_slow_plateau_ms, &g_diag_stage_cooldown_ms,
        &g_diag_stage_other_ms};
    for (const std::atomic<long long>* atom : stage_atoms) {
        const long long value = atom->load(std::memory_order_relaxed);
        if (value > 0) {
            any_stage = true;
        }
        stage_sum += value;
    }
    if (ran && elapsed_ms > 0) {
        const long long slack = elapsed_ms / 50 > 5 ? elapsed_ms / 50 : 5;
        const long long gap = stage_sum - elapsed_ms;
        const long long absolute_gap = gap < 0 ? -gap : gap;
        if (any_stage && absolute_gap > slack) {
            add("warn", "TIME_UNACCOUNTED", "阶段耗时之和与总耗时不一致",
                "sum(stages)=" + std::to_string(stage_sum) + " ms，elapsedMs=" +
                    std::to_string(elapsed_ms) + " ms，差 " +
                    std::to_string(absolute_gap) + " ms",
                "[]", "otherMs 偏大说明有时间花在未命名阶段，需要扩展 timeline");
        }
    }

    // 5) 可用格子比例。
    double na_ratio = 0.0;
    if (cells_total > 0) {
        na_ratio = static_cast<double>(na_cells) / static_cast<double>(cells_total);
    }
    if (cells_total > 0 && na_cells >= cells_total) {
        add("error", "NOTHING_MEASURED", "整轮没有任何可用格子",
            "全部 " + std::to_string(cells_total) + " 格都不可用",
            "[]", "先解决绑核失败（PIN_MASK_REJECTED）再看数值");
    } else if (na_ratio > 0.34) {
        add("warn", "NA_RATIO_HIGH", "不可用格子比例偏高",
            std::to_string(na_cells) + "/" + std::to_string(cells_total) + " 格不可用",
            "[]", "只比较可用格子；N/A 集中在哪个核见 matrix 与 affinitySelfCheck");
    }

    // 6) 本轮质量位。
    if ((quality_flags & kQualityBudget) != 0) {
        add("warn", "RUN_TRUNCATED", "墙钟预算截断了本轮",
            "本轮未跑完全部格子（quality.flagsDict 里的 Budget）",
            "[]", "缩小矩阵或减少 iterations 后重跑");
    }
    if ((quality_flags & kQualityDiscard) != 0) {
        add("warn", "ROUNDS_DISCARDED", "被丢弃的轮次过多",
            "quality.flagsDict 里出现 Discard", "[]",
            "系统干扰或调度抖动；静置设备后重跑");
    }
    if ((quality_flags & kQualityViolation) != 0) {
        add("warn", "PLACEMENT_VIOLATION", "放置监视触发过",
            "有采样没有落在请求的 CPU 上", "[]",
            "看 run 段的 landings 直方图，确认是否被迁移到小核");
    }
    if ((quality_flags & kQualityClockDip) != 0) {
        add("info", "CLOCK_NOT_BOOSTED", "本轮在未升频的时钟上运行",
            "quality.flagsDict 里出现 ClockDip", "[]",
            "数值偏高属预期；插电静置后重跑");
    }
    if (g_diag_repeat_used_ms.load(std::memory_order_relaxed) >=
        g_diag_repeat_budget_ms.load(std::memory_order_relaxed)) {
        add("info", "REPEAT_BUDGET_SPENT", "重复测量用满预算",
            "repeatability 只覆盖前 " +
                std::to_string(g_diag_repeat_used_ms.load(std::memory_order_relaxed)) +
                " ms 的方向",
            "[]", "需要全矩阵重复统计时缩小矩阵规模");
    }

    // 汇总 verdict / dataQuality。
    int errors = 0;
    int warns = 0;
    std::string codes;
    for (const Finding& finding : findings) {
        if (finding.severity == "error") {
            ++errors;
        } else if (finding.severity == "warn") {
            ++warns;
        }
        if (!codes.empty()) {
            codes += ",";
        }
        codes += finding.code;
    }
    std::string verdict;
    if (!ran) {
        verdict = "本轮没有完整跑完（ran=false），报告只有设备与环境信息，不能据此判断延迟。";
    } else if (errors > 0) {
        verdict = "本轮有 " + std::to_string(errors) + " 个阻断问题、" +
                  std::to_string(warns) + " 个可疑点（" + codes +
                  "）；先解决阻断项，再看矩阵数值。";
    } else if (warns > 0) {
        verdict = "本轮采集完整，但有 " + std::to_string(warns) + " 个可疑点（" +
                  codes + "）；数值可用，需结合 findings 解释。";
    } else {
        verdict = "本轮采集完整，未发现绑核、漂移、热降频或时间归因异常，数值可直接对比。";
    }
    const char* level = errors > 0 ? "bad" : (warns > 0 ? "warn" : "good");

    std::string json = "{\"findings\":[";
    for (std::size_t index = 0; index < findings.size(); ++index) {
        if (index != 0) {
            json += ",";
        }
        const Finding& finding = findings[index];
        json += "{\"severity\":";
        json += diag_json_string_or_null(finding.severity);
        json += ",\"code\":";
        json += diag_json_string_or_null(finding.code);
        json += ",\"title\":";
        json += diag_json_string_or_null(finding.title);
        json += ",\"detail\":";
        json += diag_json_string_or_null(finding.detail);
        json += ",\"cpus\":";
        json += finding.cpus.empty() ? std::string("[]") : finding.cpus;
        json += ",\"action\":";
        json += diag_json_string_or_null(finding.action);
        json += "}";
    }
    json += "],\"verdict\":";
    json += diag_json_string_or_null(verdict);
    json += ",\"dataQuality\":{\"level\":";
    json += diag_json_string_or_null(std::string(level));
    json += ",\"issues\":[";
    for (std::size_t index = 0; index < findings.size(); ++index) {
        if (index != 0) {
            json += ",";
        }
        json += diag_json_string_or_null(findings[index].code);
    }
    json += "],\"matrixNullCells\":";
    json += std::to_string(na_cells);
    json += ",\"diagonalCells\":";
    json += std::to_string(matrix_n);
    json += ",\"comparedCells\":";
    json += std::to_string(cells_total);
    json += ",\"matrixNullRatio\":";
    json += diag_json_number(na_ratio);
    json += "},\"analysisVersion\":1}";
    return json;
}
napi_value DiagReport(napi_env env, napi_callback_info) {
    std::string json;
    try {
        const int na_cells = g_shared.na_cells.load(std::memory_order_relaxed);
        const int single_side_na =
            g_shared.single_side_na.load(std::memory_order_relaxed);
        const int both_side_na =
            g_shared.both_side_na.load(std::memory_order_relaxed);
        const int thin_cells = g_shared.thin_cells.load(std::memory_order_relaxed);
        const int pin_failed_cells =
            g_shared.pin_failed_cells.load(std::memory_order_relaxed);
        const int budget_skips =
            g_shared.budget_skips.load(std::memory_order_relaxed);
        const int clock_dips = g_shared.clock_dips.load(std::memory_order_relaxed);
        const int discarded_rounds =
            g_shared.discarded_rounds.load(std::memory_order_relaxed);
        const int violations = g_shared.violations.load(std::memory_order_relaxed);
        const int quality_flags =
            g_shared.quality_flags.load(std::memory_order_relaxed);
        const float kept_mean_mhz =
            g_shared.clock_kept_mean_mhz.load(std::memory_order_relaxed);
        std::string note;
        std::vector<float> matrix;
        int matrix_n = 0;
        std::string csv;
        {
            std::lock_guard<std::mutex> lock(g_shared.mutex);
            note = g_shared.quality_note;
            matrix = g_shared.matrix;
            matrix_n = g_shared.n;
            csv = g_shared.csv;
        }
        std::vector<DiagCell> cells;
        std::vector<DiagTimelineEntry> timeline;
        std::vector<ThreadPairResult> thread_pairs;
        std::string mode;
        int run_n = 0;
        long long run_iterations = 0;
        long long run_runs = 0;
        long long started_ms = 0;
        long long ended_ms = 0;
        bool run_aborted = false;
        bool ran = false;
        int na_count_source = 0;
        {
            std::lock_guard<std::mutex> lock(g_diag_mutex);
            if (g_diag_enabled.load(std::memory_order_relaxed)) {
                cells = g_diag_cells;
                timeline = g_diag_timeline;
            }
            thread_pairs = g_diag_thread_pairs;
            mode = g_diag_mode;
            run_n = g_diag_n;
            run_iterations = g_diag_iterations;
            run_runs = g_diag_runs;
            started_ms = g_diag_started_ms;
            ended_ms = g_diag_ended_ms;
            run_aborted = g_diag_aborted;
            ran = g_diag_ran;
            na_count_source = g_diag_na_source;
        }
        // P9-D: the exported peak is the run-end snapshot plus every
        // direction's own reference/slot peak, so clockPeakMhz can never say
        // 0 while a dirs[].clock.refPeakMhz in the same report says 1966.
        // Unknown stays null.
        float peak_mhz = 0.0f;
        {
            const long long stored_peak =
                g_diag_clock_peak_mhz.load(std::memory_order_relaxed);
            if (stored_peak > 0) {
                peak_mhz = static_cast<float>(stored_peak);
            }
            for (const DiagCell& cell : cells) {
                for (const DiagDir& dir : cell.dirs) {
                    peak_mhz = std::max(peak_mhz, dir.clock.ref_peak_mhz);
                    peak_mhz = std::max(peak_mhz, dir.clock.slot_max_mhz);
                }
            }
        }
        // Quality accounting (P6-B).  Every number the quality note prints
        // must be recomputable from this JSON, so the direction-level sums
        // are written next to the cell-level counters instead of leaving a
        // reader to wonder why they differ: one failed direction is counted
        // once, and one cell is counted once even when both directions
        // failed.  retryWasteMs is likewise split into the part the
        // directions accounted for and the part spent outside them (the
        // recovery sweep, discovery and gating).
        int pin_failures_dirs = 0;
        // P10-C: direction-level sums for the self-consistent counters.
        int pin_attempts_dirs = 0;
        int landings_collided_dirs = 0;
        // P7-E6: per-direction discarded-round sum, so the run-level
        // counter (which also counts warmup/coarse ladders) can be audited.
        int discarded_rounds_dirs = 0;
        // P7-E8: number of direction records that only passed via the
        // tier-3 very-low fallback (cluster-internal pinning).
        int very_low_dirs = 0;
        long long retry_waste_dirs_ms = 0;
        for (const DiagCell& cell : cells) {
            for (int dir_index = 0; dir_index < 2; ++dir_index) {
                pin_failures_dirs += cell.dirs[dir_index].pin_failures;
                pin_attempts_dirs += cell.dirs[dir_index].pin_attempts;
                landings_collided_dirs += cell.dirs[dir_index].landings_collided;
                discarded_rounds_dirs +=
                    cell.dirs[dir_index].discarded_rounds;
                if (cell.dirs[dir_index].confidence == "very-low") {
                    ++very_low_dirs;
                }
                retry_waste_dirs_ms += cell.dirs[dir_index].retry_waste_ms;
            }
        }
        // P9-E: serialise the per-cell detail first, so the quality note can
        // name how many cells the ~1.8 MB cap dropped and the JSON can export
        // cellsKept/cellsDropped instead of a bare boolean.
        std::string cells_json;
        bool cells_truncated = false;
        std::size_t cells_kept = 0;
        {
            const std::size_t cell_budget = 1800000;
            const std::size_t prefix_reserve = 32768;
            for (std::size_t index = 0; index < cells.size(); ++index) {
                const std::string one = diag_cell_json(cells[index]);
                if (cells_json.size() + one.size() + prefix_reserve >
                    cell_budget) {
                    cells_truncated = true;
                    break;
                }
                if (index != 0) {
                    cells_json += ",";
                }
                cells_json += one;
                ++cells_kept;
            }
        }
        const std::size_t cells_dropped = cells.size() - cells_kept;
        if (cells_truncated) {
            note += " 逐格明细已截断 " +
                    std::to_string(static_cast<long long>(cells_dropped)) +
                    " 格（cellsKept=" +
                    std::to_string(static_cast<long long>(cells_kept)) +
                    "，完整矩阵见 matrix）";
        }
        const long long now_ms = steady_now_ns() / 1000000;
        json.reserve(32768);
        json += "{\"schema\":\"cl-diag-3\",\"generatedAtMs\":";
        json += std::to_string(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        json += ",\"app\":{\"version\":";
        {
            std::lock_guard<std::mutex> lock(g_diag_mutex);
            // P9-A: the bundle's real version, or null when ArkTS has not
            // reported it yet.  Never the old hard-coded "1.0".
            json += g_diag_app_version_set
                        ? diag_json_string_or_null(g_diag_app_version)
                        : std::string("null");
            json += ",\"versionCode\":";
            json += g_diag_app_version_code_set
                        ? std::to_string(g_diag_app_version_code)
                        : std::string("null");
        }
        json += ",\"deviceInfo\":";
        {
            const int cores = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
            long long line = 0;
            diag_read_int("/sys/devices/system/cpu/cpu0/cache/index0/"
                          "coherency_line_size",
                          &line);
            char info[96] = {};
            std::snprintf(info, sizeof(info), "%d|%lld|%s", cores, line,
                          architecture_name().c_str());
            json += diag_json_string_or_null(info);
        }
        json += "},\"device\":{\"model\":";
        json += diag_json_string_or_null(diag_deviceinfo("OH_GetProductModel"));
        json += ",\"brand\":";
        json += diag_json_string_or_null(diag_deviceinfo("OH_GetBrand"));
        json += ",\"soc\":";
        json += diag_json_string_or_null(
            diag_read_text("/proc/device-tree/compatible"));
        json += ",\"osVersion\":";
        json += diag_json_string_or_null(diag_deviceinfo("OH_GetOSFullName"));
        json += ",\"apiLevel\":";
        json += diag_json_string_or_null(diag_api_level());
        json += ",\"abi\":";
        json += diag_json_string_or_null(diag_deviceinfo("OH_GetAbiList"));
        json += ",\"fingerprint\":";
        json += diag_json_string_or_null(
            diag_deviceinfo("OH_GetDistributionOSVersion"));
        json += "},\"cpu\":{\"nproc\":";
        json += std::to_string(static_cast<long long>(sysconf(_SC_NPROCESSORS_ONLN)));
        json += ",\"possible\":";
        json += diag_json_string_or_null(
            diag_read_text("/sys/devices/system/cpu/possible"));
        json += ",\"present\":";
        json += diag_json_string_or_null(
            diag_read_text("/sys/devices/system/cpu/present"));
        json += ",\"online\":";
        json += diag_json_string_or_null(
            diag_read_text("/sys/devices/system/cpu/online"));
        json += ",\"allowedMask\":";
        {
            std::string allowed;
            std::size_t at = 0;
            const std::string status =
                diag_read_text("/proc/self/status");
            const std::string key = "Cpus_allowed_list:";
            at = status.find(key);
            if (at != std::string::npos) {
                at += key.size();
                while (at < status.size() &&
                       (status[at] == ' ' || status[at] == '\t')) {
                    ++at;
                }
                const std::size_t end = status.find('\n', at);
                allowed = status.substr(at, end == std::string::npos
                                               ? std::string::npos
                                               : end - at);
            }
            json += diag_json_string_or_null(allowed);
        }
        json += ",\"cpusetEffective\":";
        {
            std::string effective =
                diag_read_text("/sys/fs/cgroup/cpuset.cpus.effective");
            if (effective.empty()) {
                effective =
                    diag_read_text("/dev/cpuset/foreground/cpus");
            }
            json += diag_json_string_or_null(effective);
        }
        json += ",\"cores\":[";
        {
            const std::string isolated =
                diag_read_text("/sys/devices/system/cpu/isolated");
            const int cpu_total = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF));
            for (int cpu = 0; cpu < cpu_total && cpu < 256; ++cpu) {
                if (cpu != 0) {
                    json += ",";
                }
                json += diag_core_json(cpu, isolated);
            }
        }
        json += "]},\"thermal\":";
        json += diag_thermal_json();
        json += ",\"power\":";
        json += diag_power_json();
        json += ",\"run\":{\"mode\":";
        json += diag_json_string_or_null(mode);
        json += ",\"n\":";
        json += std::to_string(static_cast<long long>(run_n));
        json += ",\"iterations\":";
        json += std::to_string(run_iterations);
        json += ",\"runs\":";
        json += std::to_string(run_runs);
        json += ",\"startedAtMs\":";
        json += started_ms > 0 ? std::to_string(started_ms) : std::string("null");
        json += ",\"endedAtMs\":";
        json += ended_ms > 0 ? std::to_string(ended_ms) : std::string("null");
        json += ",\"elapsedMs\":";
        json += (started_ms > 0 && ended_ms >= started_ms)
                    ? std::to_string(ended_ms - started_ms)
                    : std::string("null");
        // P9-B: stage breakdown of the run window.  The seven fields are
        // disjoint and sum to elapsedMs; each is null when no run completed.
        {
            const bool stage_window_ok =
                ran && started_ms > 0 && ended_ms >= started_ms;
            const auto stage_value = [stage_window_ok](const std::atomic<long long>& value) {
                return stage_window_ok
                           ? std::to_string(value.load(std::memory_order_relaxed))
                           : std::string("null");
            };
            json += ",\"stages\":{\"setupMs\":";
            json += stage_value(g_diag_stage_setup_ms);
            json += ",\"pinWaitMs\":";
            json += stage_value(g_diag_stage_pin_wait_ms);
            json += ",\"measureMs\":";
            json += stage_value(g_diag_stage_measure_ms);
            json += ",\"recoveryMs\":";
            json += stage_value(g_diag_stage_recovery_ms);
            json += ",\"slowPlateauMs\":";
            json += stage_value(g_diag_stage_slow_plateau_ms);
            json += ",\"cooldownMs\":";
            json += stage_value(g_diag_stage_cooldown_ms);
            json += ",\"otherMs\":";
            json += stage_value(g_diag_stage_other_ms);
            json += "}";
        }
        // P9-C: matrix[w][v] carries the direction (w,v) sample; the
        // aggregate quality numbers are derived from the same cell records.
        json += ",\"valueSource\":\"direction\"";
        json += ",\"retryWasteMs\":";
        json += std::to_string(retry_waste_ms());
        json += ",\"retryWasteDirsMs\":";
        json += std::to_string(retry_waste_dirs_ms);
        json += ",\"retryWasteOtherMs\":";
        json += std::to_string(retry_waste_ms() > retry_waste_dirs_ms
                                   ? retry_waste_ms() - retry_waste_dirs_ms
                                   : 0LL);
        json += ",\"retryWasteLimitMs\":";
        json += std::to_string(static_cast<long long>(
            g_retry_waste_limit_ms.load(std::memory_order_relaxed)));
        json += ",\"aborted\":";
        json += run_aborted ? "true" : "false";
        json += ",\"ran\":";
        json += ran ? "true" : "false";
        json += ",\"quality\":{\"flags\":";
        json += std::to_string(static_cast<long long>(quality_flags));
        // P9-C: the set bits expanded by name and meaning, so an external
        // reader never has to open cl_bench.cpp for the bit table.
        {
            const struct FlagText {
                int bit;
                const char* name;
                const char* text;
            } flag_texts[] = {
                {kQualityNaRatio, "NaRatio", "N/A 比例过高"},
                {kQualitySingleSided, "SingleSided", "某格只有单方向可用"},
                {kQualityClockDip, "ClockDip", "轮次在未升频的时钟上运行"},
                {kQualitySlowCell, "SlowCell", "某格始终处于慢平台"},
                {kQualityDiscard, "Discard", "被丢弃轮次过多"},
                {kQualityViolation, "Violation", "放置监视触发"},
                {kQualityBudget, "Budget", "墙钟预算截断本轮"},
                {kQualityThin, "Thin", "已绑核但可用轮次不足"},
                {kQualityRecovery, "Recovery", "恢复扫描异常跳过"},
            };
            json += ",\"flagsDict\":[";
            bool first_flag_text = true;
            for (const FlagText& entry : flag_texts) {
                if ((quality_flags & entry.bit) == 0) {
                    continue;
                }
                if (!first_flag_text) {
                    json += ",";
                }
                first_flag_text = false;
                json += "{\"bit\":";
                json += std::to_string(static_cast<long long>(entry.bit));
                json += ",\"name\":";
                json += diag_json_string_or_null(entry.name);
                json += ",\"text\":";
                json += diag_json_string_or_null(entry.text);
                json += "}";
            }
            json += "]";
        }
        json += ",\"note\":";
        json += diag_json_string_or_null(note);
        json += ",\"naCells\":";
        json += std::to_string(static_cast<long long>(na_cells));
        json += ",\"singleSideNa\":";
        json += std::to_string(static_cast<long long>(single_side_na));
        json += ",\"bothSideNa\":";
        json += std::to_string(static_cast<long long>(both_side_na));
        json += ",\"budgetSkips\":";
        json += std::to_string(static_cast<long long>(budget_skips));
        json += ",\"clockDips\":";
        json += std::to_string(static_cast<long long>(clock_dips));
        json += ",\"clockSoftAccepts\":";
        json += std::to_string(static_cast<long long>(
            g_shared.clock_soft_accepts.load(std::memory_order_relaxed)));
        json += ",\"thinCells\":";
        json += std::to_string(static_cast<long long>(thin_cells));
        json += ",\"pinFailedCells\":";
        json += std::to_string(static_cast<long long>(pin_failed_cells));
        json += ",\"discardedRounds\":";
        json += std::to_string(static_cast<long long>(discarded_rounds));
        json += ",\"discardedRoundsDirs\":";
        json += std::to_string(discarded_rounds_dirs);
        // P9-C: rounds discarded outside any direction record (warmup / coarse
        // ladders), so discardedRounds == dirs sum + outside sum.
        json += ",\"discardedRoundsOutsideDirs\":";
        json += std::to_string(
            discarded_rounds > discarded_rounds_dirs
                ? static_cast<long long>(discarded_rounds) -
                      discarded_rounds_dirs
                : 0LL);
        json += ",\"countSource\":";
        json += na_count_source == 1 ? "\"cells\"" : "\"matrix\"";
        json += ",\"violations\":";
        json += std::to_string(static_cast<long long>(violations));
        json += ",\"clockKeptMeanMhz\":";
        json += diag_json_float(kept_mean_mhz);
        json += ",\"clockPeakMhz\":";
        json += peak_mhz > 0.0f ? diag_json_float(peak_mhz)
                              : std::string("null");
        json += ",\"pinSoftAccepts\":";
        json += std::to_string(static_cast<long long>(
            g_pin_soft_accepts.load(std::memory_order_relaxed)));
        json += ",\"recoveryFailedCells\":";
        json += std::to_string(static_cast<long long>(
            g_shared.recovery_failed_cells.load(std::memory_order_relaxed)));
        json += ",\"relaxedCells\":";
        json += std::to_string(static_cast<long long>(
            g_shared.relaxed_cells.load(std::memory_order_relaxed)));
        json += ",\"pinLandingMismatchCells\":";
        json += std::to_string(static_cast<long long>(
            g_shared.pin_landing_mismatch_cells.load(
                std::memory_order_relaxed)));
        json += ",\"pinMaskRejectedCells\":";
        json += std::to_string(static_cast<long long>(
            g_shared.pin_mask_rejected_cells.load(
                std::memory_order_relaxed)));
        json += ",\"pinConflictCells\":";
        json += std::to_string(static_cast<long long>(final_conflict_cells()));
        // P10-C: smtSplitAttempts has one source - the direction records.
        // The old global g_smt_collisions also counted repair-loop retries and
        // therefore double-booked against dirs[].landingsCollided.
        json += ",\"smtSplitAttempts\":";
        json += std::to_string(landings_collided_dirs);
        json += ",\"pinAttemptsDirs\":";
        json += std::to_string(pin_attempts_dirs);
        json += ",\"landingsCollidedDirs\":";
        json += std::to_string(landings_collided_dirs);
        json += ",\"pinFailuresDirs\":";
        json += std::to_string(pin_failures_dirs);
        json += ",\"counters\":{\"pinAttemptsTotal\":\"dirsSum\","
                "\"pinFailuresTotal\":\"dirsSum\","
                "\"landingsCollided\":\"dirsSum\","
                "\"smtSplitAttempts\":\"dirsSum\"}";
        json += ",\"veryLowDirs\":";
        json += std::to_string(very_low_dirs);
        json += "},\"cells\":[";
        json += cells_json;
        json += "],\"cellsTruncated\":";
        json += cells_truncated ? "true" : "false";
        json += ",\"cellsKept\":";
        json += std::to_string(static_cast<long long>(cells_kept));
        json += ",\"cellsDropped\":";
        json += std::to_string(static_cast<long long>(cells_dropped));
        json += ",\"threadPairs\":[";
        for (std::size_t index = 0; index < thread_pairs.size(); ++index) {
            if (index != 0) {
                json += ",";
            }
            json += "{\"first\":";
            json += std::to_string(thread_pairs[index].first);
            json += ",\"second\":";
            json += std::to_string(thread_pairs[index].second);
            json += ",\"ns\":";
            json += diag_json_ns(thread_pairs[index].latency_ns);
            json += "}";
        }
        json += "],\"timeline\":[";
        for (std::size_t index = 0; index < timeline.size(); ++index) {
            if (index != 0) {
                json += ",";
            }
            json += "{\"tMs\":";
            json += std::to_string(timeline[index].t_ms);
            json += ",\"event\":";
            json += diag_json_string_or_null(timeline[index].event);
            json += ",\"detail\":";
            json += diag_json_string_or_null(timeline[index].detail);
            json += "}";
        }
        json += "]";
        // task-191: repeatability / same-core control / environment samples /
        // affinity self-check, emitted inside the run object.  Every collection
        // is empty when the round ran with diagEnable(false).
        {
            std::lock_guard<std::mutex> lock(g_diag_extra_mutex);
            const auto json_or_null = [](float value) {
                return std::isnan(value) ? std::string("null")
                                         : diag_json_float(value);
            };
            json += ",\"repeatability\":[";
            for (std::size_t index = 0; index < g_diag_repeats.size(); ++index) {
                if (index != 0) {
                    json += ",";
                }
                const DiagRepeatRecord& record = g_diag_repeats[index];
                json += "{\"row\":" + std::to_string(record.row);
                json += ",\"column\":" + std::to_string(record.column);
                json += ",\"processorA\":" + std::to_string(record.processor_a);
                json += ",\"processorB\":" + std::to_string(record.processor_b);
                json += ",\"reverse\":";
                json += record.reverse ? "true" : "false";
                json += ",\"repeats\":" + std::to_string(record.repeats);
                json += ",\"rounds\":" + std::to_string(record.rounds);
                json += ",\"valueNs\":" + json_or_null(record.value_ns);
                json += ",\"meanNs\":" + json_or_null(record.mean_ns);
                json += ",\"medianNs\":" + json_or_null(record.median_ns);
                json += ",\"minNs\":" + json_or_null(record.min_ns);
                json += ",\"maxNs\":" + json_or_null(record.max_ns);
                json += ",\"stddevNs\":" + json_or_null(record.stddev_ns);
                json += ",\"elapsedMs\":" + std::to_string(record.elapsed_ms);
                json += ",\"skip\":";
                json += diag_json_string_or_null(record.skip);
                json += ",\"values\":[";
                for (std::size_t value_index = 0;
                     value_index < record.repeat_values.size(); ++value_index) {
                    if (value_index != 0) {
                        json += ",";
                    }
                    json += diag_json_float(record.repeat_values[value_index]);
                }
                json += "]}";
            }
            json += "],\"sameCore\":[";
            for (std::size_t index = 0; index < g_diag_same_core.size(); ++index) {
                if (index != 0) {
                    json += ",";
                }
                const DiagSameCoreRecord& record = g_diag_same_core[index];
                json += "{\"physicalCore\":" + std::to_string(record.physical);
                json += ",\"cpu\":" + std::to_string(record.cpu);
                json += ",\"peer\":";
                json += record.peer >= 0 ? std::to_string(record.peer)
                                         : std::string("null");
                json += ",\"ns\":" + json_or_null(record.ns);
                json += ",\"ok\":";
                json += record.ok ? "true" : "false";
                json += ",\"reason\":";
                json += diag_json_string_or_null(record.reason);
                json += "}";
            }
            json += "],\"envSamples\":[";
            for (std::size_t index = 0; index < g_diag_env_samples.size(); ++index) {
                if (index != 0) {
                    json += ",";
                }
                const DiagEnvSampleRecord& record = g_diag_env_samples[index];
                json += record.json.empty()
                            ? std::string("null")
                            : record.json;
            }
            json += "],\"affinitySelfCheck\":";
            json += g_diag_affinity_check.empty() ? std::string("null")
                                                 : g_diag_affinity_check;
            json += ",\"repeatBudgetMs\":";
            json += std::to_string(
                g_diag_repeat_budget_ms.load(std::memory_order_relaxed));
            json += ",\"repeatUsedMs\":";
            json += std::to_string(
                g_diag_repeat_used_ms.load(std::memory_order_relaxed));
            json += ",\"diagExtrasVersion\":1";
        }
        json += "},\"analysis\":";
        {
            long long na_cells = 0;
            for (int row_index = 0; row_index < matrix_n; ++row_index) {
                for (int column_index = 0; column_index < matrix_n;
                     ++column_index) {
                    if (row_index == column_index) {
                        continue;  // 对角线是同核延迟，另有 sameCore 段，不计入缺失
                    }
                    const std::size_t cell_index =
                        static_cast<std::size_t>(row_index) * matrix_n +
                        column_index;
                    const double value =
                        cell_index < matrix.size() ? matrix[cell_index] : NAN;
                    if (!(value > 0.0) || !std::isfinite(value)) {
                        ++na_cells;
                    }
                }
            }
            const long long elapsed_for_analysis =
                (started_ms > 0 && ended_ms >= started_ms) ? ended_ms - started_ms : -1;
            const long long compared_cells =
                static_cast<long long>(matrix_n) *
                (matrix_n > 1 ? matrix_n - 1 : 0);
            json += diag_analysis_json(na_cells, compared_cells, matrix_n, ran,
                                       elapsed_for_analysis, quality_flags);
        }
        json += ",\"extra\":";
        json += diag_extra_json();
        json += ",\"matrix\":[";
        for (int row = 0; row < matrix_n; ++row) {
            if (row != 0) {
                json += ",";
            }
            json += "[";
            for (int column = 0; column < matrix_n; ++column) {
                if (column != 0) {
                    json += ",";
                }
                const std::size_t cell_index =
                    static_cast<std::size_t>(row) * matrix_n + column;
                json += cell_index < matrix.size()
                            ? diag_json_ns(matrix[cell_index])
                            : std::string("null");
            }
            json += "]";
        }
        json += "],\"csv\":";
        json += diag_json_string_or_null(csv);
        json += "}";
    } catch (...) {
        json = "{\"schema\":\"cl-diag-3\",\"error\":\"internal\"}";
    }
    return make_string(env, json);
}

// P9-A: ArkTS reports the real bundle identity before exporting a report.
// Either argument may be omitted; an omitted one stays null in the report.
napi_value BenchDiagSetAppInfo(napi_env env, napi_callback_info info) {
    std::size_t argc = 2;
    napi_value argv[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    std::string version;
    bool version_ok = false;
    long long version_code = 0;
    bool version_code_ok = false;
    if (argc >= 1 && argv[0] != nullptr) {
        napi_valuetype type = napi_undefined;
        if (napi_typeof(env, argv[0], &type) == napi_ok && type == napi_string) {
            std::size_t length = 0;
            if (napi_get_value_string_utf8(env, argv[0], nullptr, 0, &length) ==
                napi_ok) {
                std::string buffer(length + 1, '\0');
                if (napi_get_value_string_utf8(env, argv[0], buffer.data(),
                                               buffer.size(), &length) ==
                    napi_ok) {
                    buffer.resize(length);
                    version = buffer;
                    version_ok = true;
                }
            }
        }
    }
    if (argc >= 2 && argv[1] != nullptr) {
        int64_t code = 0;
        if (read_int(env, argv[1], &code)) {
            version_code = static_cast<long long>(code);
            version_code_ok = true;
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_diag_mutex);
        if (version_ok) {
            g_diag_app_version = version;
            g_diag_app_version_set = true;
        }
        if (version_code_ok) {
            g_diag_app_version_code = version_code;
            g_diag_app_version_code_set = true;
        }
    }
    return undefined_value(env);
}

napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {
        {"version", nullptr, GetVersion, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"deviceInfo", nullptr, GetDeviceInfo, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"start", nullptr, Start, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"poll", nullptr, Poll, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"matrix", nullptr, Matrix, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"csv", nullptr, Csv, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"threadPairs", nullptr, ThreadPairs, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"abort", nullptr, Abort, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"probeCores", nullptr, ProbeCores, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"probeThreads", nullptr, ProbeThreads, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"coreTopology", nullptr, CoreTopology, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"benchQuality", nullptr, BenchQuality, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"diagEnable", nullptr, DiagEnable, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"diagReport", nullptr, DiagReport, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"benchDiagSetAppInfo", nullptr, BenchDiagSetAppInfo, nullptr, nullptr, nullptr, napi_default, nullptr},
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);
    OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag, "libclbench loaded");
    return exports;
}

}  // namespace

static napi_module clbenchModule = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "clbench",
    .nm_priv = nullptr,
    .reserved = {0},
};

extern "C" __attribute__((constructor)) void RegisterClBenchModule(void) {
    napi_module_register(&clbenchModule);
}
